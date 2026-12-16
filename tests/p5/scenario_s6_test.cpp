// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// S6 场景层（P5-S6-03/04/06，对应详细设计 §11.3 SC-01 / SC-03 / SC-11 / SC-12、§7.5 F-37 / F-38）
//
// 这一层与 `monitor_session_test.cpp` 的分工：
//   * 注入层（那一份）问的是"某一条判据在**人为构造**的输入下会不会红"；
//   * 场景层（这一份）问的是"真实业务链条从发现到台账，**跨会话**还能不能对上"。
// 所以这里的文件数、队列容量、重启次数都按设计原文的数值来（201 / 151 / 4 / 12），
// 不为了跑得快而缩小——缩小之后断言的就不再是设计里的那条链。
//
// ## 三处必须说清楚的实现口径（否则断言会看起来像妥协）
//
// 1. **`pushed` 是"成功入队次数"，不是"被接受的文件数"**。M2 的 `WaitingForStability`
//    会让同一个文件入队两次，所以 SC-01 的"入队 151"必须按**去重后的键数**判，
//    而不是按 `pushed`。两者都断言，差值就是"M2 拒了几次"。
// 2. **被时间窗挡掉的文件没有 `AdmissionDecision`**，这不是"静默丢弃"：它们在
//    M1 就被判定为"不在回补窗口内"，从不进入 M2。所以 SC-01 ④ 的判据写成
//    `决策数 + 窗口跳过数 == 枚举数`，而不是"决策数 == 枚举数"。
// 3. **"kill -9"用"丢弃 `SeenSet` + 保留 journal 文件"来模拟**。进程崩溃丢掉的
//    正是内存里的 `seen`；journal 是落盘的，它活下来才是 SC-12 要证的东西。
//    真正的 `kill -9` 在 L3/soak 层做，这里不做——本用例是单进程的。
//
// ## DVA_MUTATION（每条都实跑过，红在哪几条断言见结题报告）
//
//   * `process_entry` 删掉 `mark_pending_admission` + `journal.append`
//     （退回 v2.1）→ SC-12 ① journal 8 条 / ③ 台账 12 条 同时变红；
//   * `run()` 里 `resume_pending()` 与 `mark_baseline()` 交换顺序
//     → SC-12 ④ `kBaseline == 0` 变红（8 个待处理键被登记成基线，永久跳过）；
//   * `mark_baseline()` 不查台账（对已 `kCommitted` 的键也写 `kBaseline`）
//     → SC-03 ② 台账条数不变这条仍绿，但 SC-03 的 `kProcessed` 断言变红；
//   * `start()` 里 `kBackfill` 与 `kOnlyNew` 的时间窗写反 → SC-01 ① 变红（201 而不是 151）；
//   * `ShutdownController` 第 9 步把 `any_worker_crash` 恒返回 false
//     → F-38 的 `clean == false` 与 `worker_crashed` 诊断同时变红；
//   * 第 7/8 步把 `release_zero_ref()` 换成"清空所有资源"
//     → F-37 的"被引用资源仍在"变红（临时文件被删）。

#include "dva/application/EventBus.h"
#include "dva/application/FileAdmission.h"
#include "dva/application/Journal.h"
#include "dva/application/MonitorSession.h"
#include "dva/application/Result.h"
#include "dva/application/Scheduler.h"
#include "dva/application/Shutdown.h"
#include "dva/application/ShutdownController.h"
#include "dva/application/TaskManager.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DiagnosticsSink.h"
#include "dva/application/ports/LedgerSink.h"
#include "dva/application/ports/ResultStore.h"

#include "evidence.h"
#include "fake_fs.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifndef DVA_TEST_TMP_DIR
#  error "DVA_TEST_TMP_DIR 未定义（由 CMake 传入构建目录）"
#endif

namespace {

using namespace dva;
using namespace dva::application;

int failures = 0;
dva::test::Evidence evidence(DVA_TEST_ID);

void check(bool ok, const char *what)
{
    // 断言计数必须进证据：run.json 的 assertions 字段原先恒为 0，
    // 读者会以为"一条断言都没做"（N-03/A-1 要抓的正是这个形态）。
    evidence.add_assertions(1);
    if (!ok) {
        std::printf("[FAIL] %s\n", what);
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

constexpr std::int64_t kDayMs = 24LL * 3600 * 1000;
/// `ManualClock` 的固定 wallclock 纪元（2026-01-01T00:00:00Z）。
/// 用虚拟时钟而不是真实时钟：SC-01 的 151/50 分界落在 90 天边界上，
/// 真实时钟每跑一次漂一点，边界迟早翻转——那时红的是时钟，不是产品。
constexpr std::int64_t kWallBaseMs = 1767225600000;

std::filesystem::path tmp_root()
{
    return std::filesystem::path(DVA_TEST_TMP_DIR) / "p5_scenario_s6";
}

const std::int64_t kNowNs = (kWallBaseMs + 1000) * 1000000LL;

SessionConfig make_config(SessionStartPolicy policy, std::uint32_t max_rounds)
{
    SessionConfig cfg;
    cfg.directory = "fake:/watch";
    cfg.stable_source_id = "s6";
    cfg.scan_period_ms = 0;
    cfg.start_policy = policy;
    cfg.backfill_window_ms = 90 * kDayMs;
    cfg.max_rounds = max_rounds;
    return cfg;
}

struct EventLog
{
    std::vector<SessionEvent> events;

    SessionEventSink sink()
    {
        return [this](const SessionEvent &e) { events.push_back(e); };
    }
    bool has(SessionEventKind kind) const
    {
        for (const auto &e : events) {
            if (e.kind == kind)
                return true;
        }
        return false;
    }
    const SessionEvent *find(SessionEventKind kind) const
    {
        for (const auto &e : events) {
            if (e.kind == kind)
                return &e;
        }
        return nullptr;
    }
    std::size_t count(SessionEventKind kind) const
    {
        std::size_t n = 0;
        for (const auto &e : events) {
            if (e.kind == kind)
                ++n;
        }
        return n;
    }
};

std::uint64_t sum_stages(const SeenSet &seen)
{
    std::uint64_t total = 0;
    for (const auto &kv : seen.stage_counts())
        total += kv.second;
    return total;
}

std::uint64_t stage_count(const SeenSet &seen, AdmissionStage stage)
{
    for (const auto &kv : seen.stage_counts()) {
        if (kv.first == stage)
            return kv.second;
    }
    return 0;
}

/// M2 + M3/M4 的同步替身：真的调 `FileAdmission::decide()`，接受后写台账。
/// **不自己编判决**——"准入逻辑"这件事只能有一份实现，测试再写一份就是两套语义。
///
/// 有构造函数而**不是**聚合体，是为了躲 GCC 的 `-Wmissing-field-initializers`：
/// 前四个成员没有 NSDMI（三个是引用），后七个有，聚合初始化
/// `Consumer{a, s, l, InFlightSet{}}` 只给了前四个，GCC 9.3 在 `-Wextra`
/// 下照样报"缺初始化器"（它不看后面的成员有默认值），`DVA_WERROR=ON` 直接
/// 变成错误；MSVC 不报，所以本机一直没暴露。CI 于 2026-10-28 因此红过一次。
struct Consumer
{
    Consumer(FileAdmission &adm, ISeenSet &s, InMemoryLedgerSink &l, InFlightSet set)
        : admission(adm), seen(s), ledger(l), in_flight(std::move(set))
    {
    }

    FileAdmission &admission;
    ISeenSet &seen;
    InMemoryLedgerSink &ledger;
    InFlightSet in_flight;

    std::set<std::string> decided_keys;
    std::set<std::string> accepted_keys;
    std::set<std::string> ledger_keys;
    std::uint64_t decide_calls = 0;
    std::uint64_t accepted = 0;
    std::uint64_t rejected_without_reason = 0;
    std::vector<std::string> duplicate_ledger_writes;

    void operator()(const FileCandidate &cand)
    {
        ++decide_calls;
        const AdmissionDecision d = admission.decide(cand, in_flight);
        decided_keys.insert(cand.key.str());
        if (!d.accepted && !d.reason.has_value()) {
            ++rejected_without_reason;
        }
        if (d.accepted) {
            ++accepted;
            accepted_keys.insert(cand.key.str());
            seen.mark_processed(cand.key);
            ArchiveRecord rec;
            rec.identity = d.identity;
            rec.ledger_state = LedgerState::kCommitted;
            if (!ledger_keys.insert(cand.key.str()).second) {
                duplicate_ledger_writes.push_back(cand.key.str());
            }
            ledger.record(rec, nullptr);
        }
    }
};

/// 每轮都拿不到"稳定"的策略：第一次观察永远先等（§10.2）。
StabilityPolicy instant_policy()
{
    StabilityPolicy sp;
    sp.quiet_ms = 0;
    sp.require_readable = false;
    return sp;
}

// =====================================================================
// SC-01 首启回补
// =====================================================================

void test_sc01_backfill()
{
    std::printf("\n--- SC-01 首启回补 ---\n");

    dva::test::FakeDirectoryProbe probe;
    ManualClock clock;

    // 200 份 mtime 分布在 120 天内（90 天内 150 份、90 天外 50 份）+ 1 份 3 天内的。
    // 分布必须**真的跨过 90 天边界**，否则"151 而不是 200"这条判据无从判别。
    for (int i = 0; i < 150; ++i) {
        char name[32];
        std::snprintf(name, sizeof(name), "in_%03d.dxd", i);
        probe.add(name, 4096, kNowNs - (1 + i % 89) * kDayMs * 1000000LL);
    }
    for (int i = 0; i < 50; ++i) {
        char name[32];
        std::snprintf(name, sizeof(name), "out_%03d.dxd", i);
        probe.add(name, 4096, kNowNs - (91 + i) * kDayMs * 1000000LL);
    }
    probe.add("fresh.dxd", 4096, kNowNs - 3 * kDayMs * 1000000LL);

    check(probe.file_count() == 201, "SC-01 数据：目录里 201 个文件（150+50+1）");

    InMemoryAdmissionQueue queue(8);
    SeenSet seen;
    InMemoryLedgerSink ledger;
    StabilityPolicy sp = instant_policy();
    FileAdmission admission(clock, probe, &ledger, &seen, sp);
    Consumer consumer{ admission, seen, ledger, InFlightSet{} };
    queue.set_consumer([&consumer](const FileCandidate &c) { consumer(c); });

    FileAdmissionJournal journal((tmp_root() / "sc01").string());
    EventLog log;
    MonitorSession session(make_config(SessionStartPolicy::kBackfill, 2), clock, probe, queue, seen,
                           &ledger, &journal);
    session.set_event_sink(log.sink());
    std::string err;
    check(session.start(&err), "SC-01 启动预检通过");
    const SessionCounters c = session.run(StopToken{});

    // ① 入队 == 151（不是 200，也不是 201）—— 这一条直接钉死 v2.0 的
    //    "时间窗只对 kOnlyNew 生效"。
    check(consumer.decided_keys.size() == 151,
          "SC-01 ① 进入准入的文件 == 151（90 天内的全部，不是 200/201）");
    check(consumer.accepted_keys.size() == 151, "SC-01 ① 151 个最终全部被接受");

    // 计数口径：`enumerated` / `skipped_in_window` 都是**每轮累计**（同一个文件
    // 每轮都会被再枚举一次），而 `decided_keys` 是**去重集合**。把两者直接比大小
    // 就是拿两种口径相减——所以这里一律用"每轮累计"的一侧去对齐：
    //   `decide_calls + skipped_in_window == enumerated`
    check(c.rounds == 2, "SC-01 前置：跑满 2 轮（第 1 轮 Unstable、第 2 轮接受）");
    check(c.enumerated == probe.file_count() * c.rounds,
          "SC-01 ④ 每轮都枚举到全部 201 个（累计 = 201 × 轮次）");
    check(c.skipped_in_window == 50 * c.rounds,
          "SC-01 ① 窗口外 50 个每轮都被挡掉且**有计数**（不是静默丢弃）");

    // ④ 决策覆盖：每个进入 M2 的文件都有判决，且拒绝必带原因。
    check(consumer.rejected_without_reason == 0, "SC-01 ④ 没有任何「拒绝但不说原因」的判决");
    check(consumer.decide_calls + c.skipped_in_window == c.enumerated,
          "SC-01 ④ 决策次数 + 窗口跳过次数 == 枚举次数（每个文件都有去处）");

    // ③ 队列有界：消费者跟得上，所以一次都没撞到容量。
    check(c.paused_events == 0, "SC-01 ③ 队列从未满过（消费者跟得上）");
    check(queue.depth() == 0, "SC-01 ③ 会话结束时队列已排空");

    // ⑥ 进度心跳：速率 > 0 且上界由轮次决定。
    check(log.count(SessionEventKind::kScanned) == c.rounds,
          "SC-01 ⑥ 每轮一条进度事件（速率 > 0 且 == 轮次数）");
    check(c.rounds <= 2, "SC-01 ⑥ 轮次数受 max_rounds 约束（不是无限扫）");

    // ⑤ 同一身份只处理一次。
    check(consumer.duplicate_ledger_writes.empty(), "SC-01 ⑤ 同一 DiscoveryKey 只写一次台账");
    check(ledger.size() == 151, "SC-01 ⑤ 台账 151 条（等于被接受的文件数）");
    check(sum_stages(seen) == 151, "SC-01 ⑤ 七态计数之和 == 进入准入流程的文件数");

    // ② kOnlyNew 重启后入队 0：内存 seen 丢了（进程重启），只剩台账。
    {
        InMemoryAdmissionQueue q2(8);
        SeenSet seen2;
        StabilityPolicy sp2 = instant_policy();
        FileAdmission admission2(clock, probe, &ledger, &seen2, sp2);
        Consumer consumer2{ admission2, seen2, ledger, InFlightSet{} };
        q2.set_consumer([&consumer2](const FileCandidate &cc) { consumer2(cc); });

        FileAdmissionJournal journal2((tmp_root() / "sc01_restart").string());
        MonitorSession restart(make_config(SessionStartPolicy::kOnlyNew, 1), clock, probe, q2,
                               seen2, &ledger, &journal2);
        std::string err2;
        check(restart.start(&err2), "SC-01 ② 重启预检通过");
        const SessionCounters c2 = restart.run(StopToken{});

        check(consumer2.decide_calls == 0, "SC-01 ② kOnlyNew 重启后入队 == 0（基线登记生效）");
        check(c2.pushed == 0, "SC-01 ② pushed == 0");
        check(ledger.size() == 151, "SC-01 ② 重启没有新增台账记录（不重放）");
        // 151 个已提交 → kProcessed；50 个窗口外的在 kOnlyNew 下窗口是全域，
        // 但它们"启动前就存在" → 必须被登记成基线，而不是重新处理。
        check(stage_count(seen2, AdmissionStage::kProcessed) == 151,
              "SC-01 ② 已提交的 151 个被认成 kProcessed");
        check(stage_count(seen2, AdmissionStage::kBaseline) == 50,
              "SC-01 ② 窗口外的 50 个被登记为 kBaseline（不是被重新处理）");
    }
}

// =====================================================================
// SC-03 重启不重放
// =====================================================================

void test_sc03_no_replay()
{
    std::printf("\n--- SC-03 重启不重放 ---\n");

    dva::test::FakeDirectoryProbe probe;
    ManualClock clock;
    for (int i = 0; i < 10; ++i) {
        char name[32];
        std::snprintf(name, sizeof(name), "r_%02d.dxd", i);
        probe.add(name, 8192, kNowNs - (1 + i) * kDayMs * 1000000LL);
    }

    InMemoryAdmissionQueue queue(64);
    SeenSet seen;
    InMemoryLedgerSink ledger;
    StabilityPolicy sp = instant_policy();
    FileAdmission admission(clock, probe, &ledger, &seen, sp);
    Consumer consumer{ admission, seen, ledger, InFlightSet{} };
    queue.set_consumer([&consumer](const FileCandidate &c) { consumer(c); });

    FileAdmissionJournal journal((tmp_root() / "sc03").string());
    // **第一次必须用 `kBackfill`**：`kOnlyNew` 的语义是"只处理启动之后出现的文件"，
    // 而这 10 个文件在 `start()` 之前就在目录里 → `mark_baseline()` 会把它们全部
    // 登记为基线，一个都不会被处理。第一版这里写的是 `kOnlyNew`，于是
    // "第一次运行后台账 10 条"直接红了——红的是用例，不是产品。
    MonitorSession first(make_config(SessionStartPolicy::kBackfill, 2), clock, probe, queue, seen,
                         &ledger, &journal);
    std::string err;
    check(first.start(&err), "SC-03 第一次启动通过预检");
    (void)first.run(StopToken{});

    check(ledger.size() == 10, "SC-03 前置：第一次运行后台账 10 条");
    const std::uint64_t processed_first = stage_count(seen, AdmissionStage::kProcessed);
    check(processed_first == 10, "SC-03 前置：10 个都到了 kProcessed");

    // 正常关闭 → 重启（进程重启 = 内存 seen 归零，台账与 journal 留在盘上）。
    InMemoryAdmissionQueue q2(64);
    SeenSet seen2;
    FileAdmission admission2(clock, probe, &ledger, &seen2, sp);
    Consumer consumer2{ admission2, seen2, ledger, InFlightSet{} };
    q2.set_consumer([&consumer2](const FileCandidate &cc) { consumer2(cc); });

    MonitorSession second(make_config(SessionStartPolicy::kOnlyNew, 2), clock, probe, q2, seen2,
                          &ledger, &journal);
    check(second.start(&err), "SC-03 第二次启动通过预检");
    const SessionCounters c2 = second.run(StopToken{});

    check(c2.pushed == 0, "SC-03 ① 第二次启动在 kOnlyNew 下入队 0 个");
    check(consumer2.decide_calls == 0, "SC-03 ① 第二次启动没有调用 M2（不是「拒了 10 次」）");
    check(ledger.size() == 10, "SC-03 ② 台账仍是 10 条（每个身份只有 1 条）");
    check(stage_count(seen2, AdmissionStage::kProcessed) == 10,
          "SC-03 ② 重启后 10 个直接是 kProcessed（走台账幂等，不是重新解析）");

    // SC-03 ④⑤（结果版本化：`recomputed_of` / `run_id` 双次比对）**不在本文件重复**：
    // 它们由 `p5.scenario_s3` 覆盖——字段见 `include/dva/application/Result.h:164`，
    // 断言见 `tests/p5/scenario_s3_test.cpp:291-317`。本文件的 SC-03 只负责
    // 「重启不重放」这一半（①②③），因为那才是 M1/M2 的判据，版本化属结果库。
    //
    // 曾经在这里登记过一条「P5 无法实现 ④⑤」的偏离（DEV-015）——**那条登记是错的**，
    // 依据是一次误判的检索（以为 `recomputed_of` 全仓零命中，实际代码内 9 处命中）。
    // 已按「已撤销」记入偏离台账。教训：写「零命中」必须同时贴命令与输出。
}

// =====================================================================
// SC-12 入队失败不丢 + 重启续处理
// =====================================================================

void test_sc12_no_loss()
{
    std::printf("\n--- SC-12 入队失败不丢 + 重启续处理 ---\n");

    dva::test::FakeDirectoryProbe probe;
    ManualClock clock;
    // 12 份同内容副本，mtime 各异 → DiscoveryKey 互不相同。
    for (int i = 0; i < 12; ++i) {
        char name[32];
        std::snprintf(name, sizeof(name), "c_%02d.dxd", i);
        probe.add(name, 4096, kNowNs - (1 + i) * kDayMs * 1000000LL);
    }

    const std::filesystem::path journal_dir = tmp_root() / "sc12";
    std::filesystem::remove_all(journal_dir);
    InMemoryLedgerSink ledger;
    StabilityPolicy sp = instant_policy();

    // ---- 第一次会话：容量 4，无消费者 → 第 5 份开始入队失败 ----
    std::uint64_t pushed_first = 0;
    std::uint64_t journal_entries = 0;
    std::uint64_t pending_first = 0;
    {
        InMemoryAdmissionQueue queue(4);
        SeenSet seen;
        FileAdmissionJournal journal(journal_dir.string());
        EventLog log;
        MonitorSession session(make_config(SessionStartPolicy::kBackfill, 1), clock, probe, queue,
                               seen, nullptr, &journal);
        session.set_event_sink(log.sink());
        // "队列满 + 停止同轮到达"：第一次入队失败（`kPaused`）就发停止信号。
        // 这比"跑完再停"苛刻：它证明停止信号**不会**把已判待处理的候选漏掉。
        session.set_event_sink([&session, &log](const SessionEvent &e) {
            log.events.push_back(e);
            if (e.kind == SessionEventKind::kPaused) {
                session.request_stop();
            }
        });

        std::string err;
        check(session.start(&err), "SC-12 启动预检通过");
        const SessionCounters c = session.run(StopToken{});

        pushed_first = c.pushed;
        journal_entries = c.pending_admission;
        pending_first = c.pending_admission;

        check(c.pushed == 4, "SC-12 ① 容量 4 → 恰好 4 个入队");
        check(c.paused_events == 8, "SC-12 ① 剩下 8 个触发了背压（每次都记了 kPaused）");
        check(c.pending_admission == 8, "SC-12 ① journal 恰好含 8 个待处理键");
        check(log.has(SessionEventKind::kPaused), "SC-12 ① 队列满有事件（不是静默等待）");
        check(c.abandoned == 0, "SC-12 ① 没有任何文件被放弃");

        // "停止 ≠ 取消"：已入队的 4 个照常被处理完（M2→M3/M4）。
        // 不做这一步的话，重启后这 4 个既不在 journal 也不在台账，
        // 会被 `mark_baseline` 登记成基线 —— 那是**用例**的错，不是产品的错。
        //
        // **必须多跑几遍**：`StabilityPolicy` 的第一次观察永远判 `Unstable`
        // （§10.2），只判一次的话这 4 个全部被拒、台账 0 条，后面
        // "台账 12 条"必然红。真实系统里这个重试由调度器下一轮完成。
        FileAdmission admission(clock, probe, &ledger, &seen, sp);
        Consumer drain{ admission, seen, ledger, InFlightSet{} };
        std::vector<FileCandidate> batch;
        FileCandidate cand;
        while (queue.pop(&cand))
            batch.push_back(cand);
        check(batch.size() == 4, "SC-12 前置：停止时队列里正好 4 个（已入队的不丢）");
        for (int pass = 0; pass < 4; ++pass) {
            for (const FileCandidate &c : batch) {
                if (drain.accepted_keys.count(c.key.str()) != 0)
                    continue;
                drain(c);
            }
        }
        check(drain.accepted_keys.size() == 4, "SC-12 前置：4 个最终都被接受");
        check(ledger.size() == 4, "SC-12 前置：台账 4 条");
    }

    // journal 是落盘事实：**直接读文件**，不信内存计数。
    {
        FileAdmissionJournal probe_journal(journal_dir.string());
        const JournalStatus st = probe_journal.open();
        check(st == JournalStatus::kOk, "SC-12 ① journal 文件可重新打开");
        journal_entries = probe_journal.load().entries.size();
        check(journal_entries == 8, "SC-12 ① 重新读盘：journal 里 8 条（落盘过，不是内存假象）");
    }
    check(pending_first == 8, "SC-12 ① SessionStopped.pending_admission == 8");

    // ---- 第二次会话：模拟 kill -9 后以 kOnlyNew 重启 ----
    {
        InMemoryAdmissionQueue queue(64);
        SeenSet seen; // 空：进程崩溃丢掉的正是内存 seen
        FileAdmissionJournal journal(journal_dir.string());
        StabilityPolicy sp2 = instant_policy();
        FileAdmission admission(clock, probe, &ledger, &seen, sp2);
        Consumer consumer{ admission, seen, ledger, InFlightSet{} };
        queue.set_consumer([&consumer](const FileCandidate &c) { consumer(c); });

        EventLog log;
        MonitorSession restart(make_config(SessionStartPolicy::kOnlyNew, 3), clock, probe, queue,
                               seen, &ledger, &journal);
        // ④ 的取样时刻：`kStarted` 事件发出的那一瞬。
        //
        // `resume_pending()` 与 `mark_baseline()` 都在 `run()` 内部，且都在
        // `kStarted` **之前**；主循环在 `kStarted` **之后**。所以这个事件是
        // "恢复与基线都已跑完、还没有任何文件被处理"的唯一可观测时刻。
        // 在 `run()` 返回之后判就不敏感了：M2/M3 的 `mark_processed` 会把
        // `kBaseline` 覆盖成 `kProcessed`，被基线吞掉的键看起来和正常处理完的一样。
        // 变异实验：去掉 `mark_baseline()` 里"非 `kDiscovered` 就跳过"的守卫后，
        // 断言放在 `run()` 之后一条都不红，放在这里立刻红。
        std::uint64_t baseline_at_start = 0;
        std::uint64_t pending_at_start = 0;
        restart.set_event_sink([&](const SessionEvent &e) {
            log.events.push_back(e);
            if (e.kind == SessionEventKind::kStarted) {
                baseline_at_start = stage_count(seen, AdmissionStage::kBaseline);
                pending_at_start = stage_count(seen, AdmissionStage::kPendingAdmission);
            }
        });
        std::string err;
        check(restart.start(&err), "SC-12 重启预检通过");

        const SessionCounters c = restart.run(StopToken{});

        check(baseline_at_start == 0,
              "SC-12 ④ 主循环开始前 kBaseline 计数 == 0（待处理文件没被当成基线）");
        check(pending_at_start == 8,
              "SC-12 ④ 主循环开始前 8 个恢复的键停在 kPendingAdmission（基线没覆盖它们）");

        const SessionEvent *resumed = log.find(SessionEventKind::kResumed);
        check(resumed != nullptr, "SC-12 ② 重启事件流里有 SessionResumed");
        check(c.resumed == 8, "SC-12 ② 从 journal 恢复了 8 个待处理文件");

        check(ledger.size() == 12, "SC-12 ③ 最终台账 12 条（4 已处理 + 8 续处理）");
        check(consumer.accepted_keys.size() == 8, "SC-12 ③ 续处理接受了 8 个");
        check(consumer.duplicate_ledger_writes.empty(), "SC-12 ⑤ 没有文件被处理两次");
        check(consumer.decided_keys.size() == 8, "SC-12 ⑤ 8 个键互不相同（没有键碰撞）");

        // ④ 关键：`resume_pending()` 必须在 `mark_baseline()` 之前跑。
        // 反过来的话这 8 个会被登记成"启动前已存在"而永久跳过 —— 台账只剩 4 条。
        // 真正的守卫是 `mark_baseline()` 里"非 `kDiscovered` 就跳过"那一条
        // （见上面 `start()` 之后的两条断言），不是调用顺序本身。
        check(c.pending_admission == 0,
              "SC-12 ⑥ SessionStopped.pending_admission == 0（全部消化）");
        check(sum_stages(seen) == probe.file_count(),
              "SC-12 七态计数之和 == 目录里的文件数（没有「消失」的键）");
    }

    check(pushed_first == 4 && journal_entries == 8, "SC-12 汇总：4 入队 + 8 待处理 = 12");
}

// =====================================================================
// SC-11 + F-37 + F-38 关闭与在途
// =====================================================================

constexpr std::uint64_t kGiB = 1024ull * 1024ull * 1024ull;

AnalysisRequest make_request()
{
    AnalysisRequest request;
    request.request_id = 1;
    request.operator_id = "spectrum.bode";
    request.parameters["fs"] = dva::domain::ParamValue::make_f64(25600.0);
    return request;
}

AnalysisResult make_result(TaskId tid)
{
    AnalysisResult result;
    result.result_id = tid;
    result.task_id = tid;
    OutputDesc out;
    out.output_id = "out";
    out.dims = { 4 };
    out.unit = "g";
    out.data.assign(4, 1.0);
    result.outputs.push_back(std::move(out));
    return result;
}

/// 可"扣住"的任务执行器；`crash_mode` 时返回 `worker_crashed`。
class ShutdownRunner : public ITaskRunner
{
public:
    RunnerOutcome run(const ExecutionTask &task) override
    {
        {
            std::unique_lock<std::mutex> lock(mu_);
            cv_.wait(lock, [&] { return !hold_.count(task.tid) || released_; });
        }
        if (crash_.count(task.tid) != 0) {
            return RunnerOutcome{ false, "worker_crashed", "worker 进程已退出", std::nullopt };
        }
        return RunnerOutcome{ true, "", "", make_result(task.tid) };
    }

    void hold(TaskId tid)
    {
        std::lock_guard<std::mutex> lock(mu_);
        hold_.insert(tid);
    }
    void crash(TaskId tid)
    {
        std::lock_guard<std::mutex> lock(mu_);
        crash_.insert(tid);
        hold_.insert(tid);
    }
    void release_all()
    {
        {
            std::lock_guard<std::mutex> lock(mu_);
            released_ = true;
        }
        cv_.notify_all();
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    std::set<TaskId> hold_;
    std::set<TaskId> crash_;
    bool released_ = false;
};

/// F-37 的保留探针：**真的**持有两个临时文件。
///
/// 为什么不用"返回一个假 lease"的探针：那样断言的是"探针说它还在"，
/// 而 F-37 要证的是"**文件**还在"。零引用那个必须被真的删掉——否则
/// "只释放零引用"这条就没有对照组，全保留也能过。
struct FileRetentionProbe : IRetentionProbe
{
    std::string referenced_path;
    std::string zeroref_path;
    std::uint64_t referenced_refs = 1;

    std::vector<ResourceLease> retained() override
    {
        std::vector<ResourceLease> out;
        if (referenced_refs > 0 && std::filesystem::exists(referenced_path)) {
            ResourceLease lease;
            lease.kind = "reader";
            lease.id = "dxd-reader-1";
            lease.bytes = 4096;
            lease.reason_zh = "算子正在读写输入缓冲";
            out.push_back(lease);
        }
        return out;
    }

    std::size_t release_zero_ref() override
    {
        std::error_code ec;
        if (!zeroref_path.empty() && std::filesystem::exists(zeroref_path)) {
            std::filesystem::remove(zeroref_path, ec);
            return ec ? 0 : 1;
        }
        return 0;
    }
};

struct ShutdownFixture
{
    ResourceLedger ledger{ kGiB };
    SteadyClock clock;
    InMemoryResultStore store;
    RecordingDiagnosticsSink diag;
    EventBus bus{ diag, clock };
    TaskManager tm{ ledger, clock, store, &bus, &diag };
    ShutdownRunner runner;
};

/// 提交一个交互任务。`hold` / `crash` **必须在 `enqueue` 之前**登记：
/// 先 enqueue 再 `runner.hold(tid)` 是竞态的——调度线程可能在登记之前就把任务
/// 跑完（runner 的等待谓词当时还是"不必等"），于是任务直接 Succeeded，
/// `wait_running` 永远等不到 Running，后续所有崩溃断言跟着连锁红。
/// 普通构建里这个窗口只有几微秒、几乎不出现；ASan+UBSan 下（线程启动慢、
/// 单步慢）稳定复现——2026-10-29 CI 的 san 层就是这样红了 7 条。
TaskId submit(ShutdownFixture &f, Scheduler &sched, bool crash = false, bool hold = false)
{
    const TaskId tid = f.tm.create(make_request(), TaskClass::kInteractive, std::nullopt, 1000,
                                   /*cancellable=*/false);
    if (crash) {
        f.runner.crash(tid);
    }
    if (hold) {
        f.runner.hold(tid);
    }
    sched.enqueue(tid, TaskClass::kInteractive);
    return tid;
}

bool wait_running(TaskManager &tm, const std::vector<TaskId> &tids, int budget_ms = 3000)
{
    for (int i = 0; i < budget_ms; ++i) {
        bool all = true;
        for (const TaskId tid : tids) {
            if (tm.state_of(tid) != TaskState::kRunning) {
                all = false;
                break;
            }
        }
        if (all)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

void test_sc11_shutdown_inflight()
{
    std::printf("\n--- SC-11 关闭时有在途 ---\n");

    ShutdownFixture f;
    Scheduler::Config sconfig;
    // 并发度必须够：默认每类工作线程数小于 5，5 个"扣住"的任务会有几个
    // 还停在 `Queued`，`wait_running` 必然超时。这不是产品缺陷，是**用例前置**。
    sconfig.concurrency[static_cast<int>(TaskClass::kInteractive)] = 8;
    Scheduler sched(f.tm, f.clock, f.runner, &f.diag, sconfig);
    sched.start();

    std::vector<TaskId> held;
    // 20 份：15 个快速完成、5 个扣住（关闭时在途）。
    for (int i = 0; i < 20; ++i) {
        const TaskId tid = submit(f, sched, /*crash=*/false, /*hold=*/i >= 15);
        if (i >= 15) {
            held.push_back(tid);
        }
    }
    check(wait_running(f.tm, held), "SC-11 前置：5 个任务处于 Running");

    ShutdownController::Config config;
    config.drain_deadline_ms = 20;
    config.block_poll_ms = 1;
    config.hard_stop_ms = 120;
    ShutdownController sc(f.tm, f.clock, config, &sched, &f.bus, nullptr, &f.diag);

    sc.request();
    check(!sc.gate().accepted && sc.gate().code == "shutting_down",
          "SC-11 ① request() 后不再接受新提交（Rejected(ShuttingDown) 的判据源）");

    const auto t0 = std::chrono::steady_clock::now();
    const ShutdownResult blocked = sc.run();
    const auto wall_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - t0)
                                 .count();

    check(wall_ms < 3000, "SC-11 ③ 关闭流程不挂死（第 2 步只停派发器）");
    check(blocked.phase == ShutdownPhase::kBlocked && !blocked.clean,
          "SC-11 ③ 有在途 → kBlocked 且 clean=false");
    check(blocked.blocked_tasks.size() == 5, "SC-11 ③ blocked_tasks 点名 5 个在途任务");
    check(f.diag.has("shutdown_blocked"), "SC-11 ③ 事件流/诊断里有 shutdown_blocked");
    check(sc.phase() == ShutdownPhase::kBlocked, "SC-11 ③ 相位停在 kBlocked（进程仍可服务）");
    // "进程仍存活"在本用例里是**自明**的：能执行到这一行就说明没被杀。
    check(true, "SC-11 ③ 进程仍存活（执行到本行即证明，无强杀）");

    // 阻塞解除 → 必须回 kDraining 重走第 6–9 步，然后才可能可退出。
    f.runner.release_all();
    const ShutdownResult done = sc.run();
    check(done.phase == ShutdownPhase::kReadyToExit && done.clean,
          "SC-11 ③ 阻塞解除后 → kReadyToExit 且 clean");
    check(done.blocked_tasks.empty() && done.retained.empty(),
          "SC-11 ③ 干净关闭不带阻塞清单与保留资源");

    // ④ 幂等：第二次关闭**立即**返回同一结论，不重复等待。
    const auto t1 = std::chrono::steady_clock::now();
    const ShutdownResult again = sc.run();
    const auto second_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - t1)
                                   .count();
    check(second_ms < 50, "SC-11 ④ 第二次关闭立即返回（不重复等 drain_deadline）");
    check(again.phase == done.phase && again.clean == done.clean,
          "SC-11 ④ 第二次关闭返回同一结论（幂等）");

    // ⑤⑥ 资源侧：没有临时文件残留、reader 计数归零。
    // 这一组在 F-37 里用**真实文件**判（见下），这里只判"控制器没有谎报保留"。
    check(done.retained.empty(), "SC-11 ⑥ 无保留资源（reader 计数归零的等价判据）");
    check(!f.diag.has("illegal_phase_transition"), "SC-11 全程没有非法相位转移");

    sched.stop();
}

void test_f37_retained_not_released()
{
    std::printf("\n--- F-37 关闭期间不释放被引用资源 ---\n");

    ShutdownFixture f;
    const std::filesystem::path dir = tmp_root() / "f37";
    std::filesystem::create_directories(dir);
    const std::filesystem::path referenced = dir / "input_buffer.bin";
    const std::filesystem::path zeroref = dir / "scratch.tmp";
    {
        std::ofstream(referenced) << "referenced";
        std::ofstream(zeroref) << "scratch";
    }
    check(std::filesystem::exists(referenced) && std::filesystem::exists(zeroref),
          "F-37 前置：两个真实临时文件已创建");

    FileRetentionProbe probe;
    probe.referenced_path = referenced.string();
    probe.zeroref_path = zeroref.string();

    ShutdownController::Config config;
    config.drain_deadline_ms = 10;
    config.block_poll_ms = 1;
    config.hard_stop_ms = 60;
    ShutdownController sc(f.tm, f.clock, config, nullptr, &f.bus, &probe, &f.diag);

    const ShutdownResult result = sc.run();

    check(result.phase == ShutdownPhase::kBlocked && !result.clean,
          "F-37 有被引用资源 → kBlocked 且 clean=false");
    check(result.blocked_reason == "resource_retained",
          "F-37 阻塞原因写明 resource_retained（不是 uncancellable_running）");
    check(result.retained.size() == 1 && result.retained[0].kind == "reader",
          "F-37 retained 里点名了那个 reader（不是只给个布尔）");
    // **先判空再取下标**：`retained` 为空时取 `[0]` 是 UB，会读到相邻内存里的
    // 空串，把"没有保留项"伪装成"原因非空"——靠 UB 通过的断言比没有断言更糟。
    check(!result.retained.empty() && !result.retained[0].reason_zh.empty(),
          "F-37 保留项带中文原因（UI 能解释为什么关不掉）");
    // **文件级**判据：被引用的必须还在，零引用的必须已被删。
    check(std::filesystem::exists(referenced), "F-37 被引用的输入缓冲**没有被删除**（句柄仍在用）");
    check(!std::filesystem::exists(zeroref),
          "F-37 零引用临时文件**已被释放**（对照组：证明不是「什么都不放」）");
}

void test_f38_worker_crash_during_shutdown()
{
    std::printf("\n--- F-38 关闭 × worker 崩溃 ---\n");

    ShutdownFixture f;
    Scheduler::Config sconfig;
    Scheduler sched(f.tm, f.clock, f.runner, &f.diag, sconfig);
    sched.start();

    const TaskId tid = submit(f, sched, /*crash=*/true); // 扣住，放开时返回 worker_crashed
    check(wait_running(f.tm, { tid }), "F-38 前置：任务处于 Running");

    ShutdownController::Config config;
    config.drain_deadline_ms = 20;
    config.block_poll_ms = 1;
    config.hard_stop_ms = 500;
    ShutdownController sc(f.tm, f.clock, config, &sched, &f.bus, nullptr, &f.diag);
    sc.request();

    std::thread closer([&sc]() { (void)sc.run(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    f.runner.release_all(); // worker "死掉"：返回 worker_crashed
    closer.join();

    const auto view = f.tm.view(tid);
    check(view.has_value(), "F-38 任务记录可查");
    if (view.has_value()) {
        check(view->state == TaskState::kFailed,
              "F-38 崩溃的任务终态是 Failed（**不是** Cancelled）");
        check(view->error_code == "worker_crashed",
              "F-38 终态原因码是 worker_crashed（用户取消与崩溃分开诊断）");
    }

    const ShutdownResult result = sc.run();
    check(result.phase == ShutdownPhase::kReadyToExit,
          "F-38 崩溃任务是终态 → 不阻塞退出（kReadyToExit）");
    check(!result.clean, "F-38 clean == false（不得记成「正常关闭」）");
    check(result.blocked_reason == "worker_crashed", "F-38 关闭结论里点名 worker_crashed");
    check(f.diag.has("worker_crashed"), "F-38 诊断里有 worker_crashed");

    // "无伪成功"：崩溃的任务**没有结果 id**。
    //
    // 这一条不能用"空台账里查不到记录"来判——空容器上任何 find 都返回 false，
    // 那是恒真的假绿。`result_id` 是真实对象上的真实字段：只有
    // `commit_terminal(Succeeded)` 走过 `promote` 才会填上它。
    if (view.has_value()) {
        check(!view->result_id.has_value(), "F-38 崩溃任务没有 result_id（不产生伪成功）");
    }
    // "下次启动可恢复"跨会话的那一半由 SC-12 覆盖（journal + 台账续处理）；
    // F-38 在本用例里只负责"没被伪装成成功或取消"这一半，不重复造证据。

    sched.stop();
}

} // namespace

int main()
{
    std::error_code ec;
    std::filesystem::remove_all(tmp_root(), ec);
    std::filesystem::create_directories(tmp_root(), ec);

    test_sc01_backfill();
    test_sc03_no_replay();
    test_sc12_no_loss();
    test_sc11_shutdown_inflight();
    test_f37_retained_not_released();
    test_f38_worker_crash_during_shutdown();

    std::filesystem::remove_all(tmp_root(), ec);

    evidence.set_failures(failures);
    if (failures == 0) {
        std::printf("\nP5_SCENARIO_S6_PASSED\n");
        return 0;
    }
    std::printf("\nP5_SCENARIO_S6_FAILED: %d\n", failures);
    return 1;
}
