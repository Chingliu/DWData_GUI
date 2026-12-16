// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 监控会话注入层（P5-S6-01/02，对应 §10.1、§10.1.1、F-01、F-39、F-40、F-41、F-51）
//
// ## 这一层要证明的四件事（每件都对应一处**已修的具体缺陷**，不是泛泛的健壮性）
//
// 1. **F-40 入队不丢**：队列满 + 同一轮到达停止信号时，该候选必须停在
//    `kPendingAdmission` 且 journal 里有记录。v2.1 的 `mark_seen → try_push`
//    会把它变成"既不在队列也不在待处理集"——重启后 `mark_baseline` 再把它
//    登记成"启动前已存在"，永久跳过。这是 R1 的唯一真实丢失窗口。
// 2. **F-41 重试有上界**：`try_admit` 永远失败时必须在上限处 `admission_starved`
//    + `kAbandoned`（可见），不能无限重试也不能静默丢弃；
//    journal 只读时必须 `SessionStartFailed{journal_unavailable}`，
//    **不得**降级成"能跑但会丢"。
// 3. **F-51 重准入可达**：M2 的第一次观察**必然**返回 `WaitingForStability`，
//    若拒绝后不回写可重试态，会话处理 0 个文件（AUDIT-B1）。
// 4. **F-39 旧 mtime 也接入**：复制进目录的文件常保留旧 mtime，
//    "新文件"必须按 `seen` 判定，不能按 `mtime > session_start`。
//
// DVA_MUTATION（每条都实跑过，改回旧写法后红在哪几条断言见结项报告）：
//   * `process_entry` 里删掉 `mark_pending_admission` + `journal.append`
//     （退回 v2.1 的 `mark_seen → try_push`）→ F-40 三条 + SC-12 的 journal 断言变红；
//   * `run()` 里把 `kOnlyNew` 的窗口改成 `[session_start, MAX]` → F-39 变红；
//   * `process_entry` 里 `stage != kDiscovered` 一律跳过（退回 v2.2）→ F-51 变红；
//   * `retry_pending` 里删掉 `attempts >= max` 分支 → F-41 ① 变红；
//   * `start()` 里把 journal 失败降级成"继续跑" → F-41 ② 变红；
//   * `run()` 里删掉 `degraded`/`recovered` 事件 → F-01 变红。

#include "dva/application/FileAdmission.h"
#include "dva/application/Journal.h"
#include "dva/application/MonitorSession.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/LedgerSink.h"

#include "evidence.h"
#include "fake_fs.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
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

std::filesystem::path tmp_root()
{
    return std::filesystem::path(DVA_TEST_TMP_DIR) / "p5_monitor_session";
}

/// 会话窗口的"现在"：`ManualClock` 的 wallclock 起点 + 偏移。
/// 用 `ManualClock` 而不是真实时钟：201 个文件的 mtime 要精确落在 90 天边界上，
/// 真实时钟每跑一次就漂一点，边界断言迟早翻转。
constexpr std::int64_t kWallBaseMs = 1767225600000; // ManualClock 的固定纪元

SessionConfig make_config(SessionStartPolicy policy, std::uint32_t max_rounds = 1)
{
    SessionConfig cfg;
    cfg.directory = "fake:/watch";
    cfg.stable_source_id = "test";
    cfg.scan_period_ms = 0; // 测试模式本来就不等真实时间；写 0 让意图显式
    cfg.start_policy = policy;
    cfg.backfill_window_ms = 90 * kDayMs;
    cfg.max_rounds = max_rounds;
    return cfg;
}

/// 一个"什么都记下来"的事件收集器。**不只记 kind**：F-41 要断言
/// `code == "admission_starved"`，只记 kind 的话它和普通 `SessionError` 分不开。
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
    bool has_code(const std::string &code) const
    {
        for (const auto &e : events) {
            if (e.code == code)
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

/// 同步消费者：模拟"M2 就在队列另一头，`try_push` 返回前已经判完"。
///
/// 为什么需要它：真实系统里 M2 是异步的（M1 push 之后 M2 才判），
/// 而本用例是单线程。用同步消费者把"两轮之间"压成"一次调用之内"，
/// 代价是 **`try_push` 返回时 seen 里已经是 M2 的判决**——所以
/// `MonitorSession` 只在 stage 仍为 `kPendingAdmission` 时才写 `kEnqueued`
/// （见 `process_entry` 的注释）。这条约束本身是生产代码的正确性要求，
/// 不是测试补丁：异步模式下它等价于"没有别人写过就我来写"。
struct SyncAdmission
{
    // 构造函数而不是聚合体：前四个成员没有 NSDMI（三个是引用），后面的有，
    // 聚合初始化只给前四个时 GCC 9.3 在 `-Wextra` 下报
    // `-Wmissing-field-initializers`（`DVA_WERROR=ON` 下是错误），MSVC 不报。
    SyncAdmission(FileAdmission &adm, ISeenSet &s, InMemoryLedgerSink &l, InFlightSet set)
        : admission(adm), seen(s), ledger(l), in_flight(std::move(set))
    {
    }

    FileAdmission &admission;
    ISeenSet &seen;
    InMemoryLedgerSink &ledger;
    InFlightSet in_flight;

    std::vector<AdmissionStage> stage_after;
    std::vector<AdmissionRejectReason> reasons;
    std::uint64_t decide_calls = 0;
    std::uint64_t accepted = 0;

    void operator()(const FileCandidate &cand)
    {
        ++decide_calls;
        const AdmissionDecision d = admission.decide(cand, in_flight);
        if (d.accepted) {
            ++accepted;
            // M3/M4 的职责：解析完 + 台账落库。这里同步做掉，
            // 于是下一轮该文件是 `kProcessed` 而不是 `kEnqueued`。
            seen.mark_processed(cand.key);
            ArchiveRecord rec;
            rec.identity = d.identity;
            rec.ledger_state = LedgerState::kCommitted;
            ledger.record(rec, nullptr);
        } else if (d.reason.has_value()) {
            reasons.push_back(*d.reason);
        }
        stage_after.push_back(seen.stage_of(cand.key));
    }
};

} // namespace

int main()
{
    std::error_code ec;
    std::filesystem::remove_all(tmp_root(), ec);
    std::filesystem::create_directories(tmp_root(), ec);

    // =====================================================================
    // A. 时间窗对**所有**策略都生效（kBackfill 的边界）
    // =====================================================================
    {
        dva::test::FakeDirectoryProbe probe;
        ManualClock clock;
        const std::int64_t now_ns = (kWallBaseMs + 1000) * 1000000LL;
        probe.add("in_recent.dxd", 4096, now_ns - 1 * kDayMs * 1000000LL);
        probe.add("in_edge.dxd", 4096, now_ns - 89 * kDayMs * 1000000LL);
        probe.add("out_old.dxd", 4096, now_ns - 200 * kDayMs * 1000000LL);

        InMemoryAdmissionQueue queue(256);
        SeenSet seen;
        FileAdmissionJournal journal((tmp_root() / "A").string());
        MonitorSession session(make_config(SessionStartPolicy::kBackfill), clock, probe, queue,
                               seen, nullptr, &journal);
        EventLog log;
        session.set_event_sink(log.sink());
        std::string err;
        check(session.start(&err), "A 启动预检通过");
        const SessionCounters c = session.run(StopToken{});

        check(c.pushed == 2, "A kBackfill：窗口内 2 个入队");
        check(c.skipped_in_window == 1, "A kBackfill：窗口外 1 个被跳过");
        check(queue.depth() == 2, "A 队列里正好 2 个候选");
        // 不变式的准确形式：**进入准入流程的**文件才有态。被时间窗挡掉的
        // 文件从来不是候选，它们没有 stage 是正确的，不是"消失"。
        check(sum_stages(seen) == 2,
              "A 七态计数之和 == 进入准入流程的 2 个（窗口外那个没有态，是正确行为）");
        check(session.state() == SessionState::kStopped, "A 会话停在 kStopped");
        check(log.has(SessionEventKind::kStarted) && log.has(SessionEventKind::kStopped),
              "A 事件流有 started/stopped");
        const SessionEvent *started = log.find(SessionEventKind::kStarted);
        check(started != nullptr && started->window_end_unix_ns > started->window_start_unix_ns,
              "A SessionStarted 带出时间窗（UI 要显示回补范围）");
    }

    // =====================================================================
    // B. F-39：复制进来但保留旧 mtime 的文件必须被接入
    // =====================================================================
    //
    // 判据是 `seen` 里没有出现过，**不是** `mtime > session_start`。
    // 旧系统用 `CreationTime`（网络共享常为 0），v2.0 用 `mtime`，两者都会
    // 静默漏掉 `cp -p` 进来的文件——而"漏掉"与"还没到"在界面上长得一样。
    {
        dva::test::FakeDirectoryProbe probe;
        ManualClock clock;
        const std::int64_t now_ns = (kWallBaseMs + 1000) * 1000000LL;
        probe.add("preexisting.dxd", 4096, now_ns - 400 * kDayMs * 1000000LL);
        // ★ "复制进来"必须发生在**基线登记之后**：`kOnlyNew` 的基线登记会把
        //   启动前已存在的文件全部标成 `kBaseline`，这是正确行为（SC-01 ② 要的
        //   就是它）。所以 F-39 的场景必须是"启动后拷进来的"，用第 2 次枚举
        //   模拟——第 1 次是 `mark_baseline()`，第 2 次是第 1 轮扫描。
        std::uint64_t lists = 0;
        probe.on_list = [&probe, &lists, now_ns]() {
            ++lists;
            if (lists == 2) {
                // 旧 mtime：比会话启动时刻早 200 天。
                probe.add("copied_with_old_mtime.dxd", 8192, now_ns - 200 * kDayMs * 1000000LL);
            }
        };

        InMemoryAdmissionQueue queue(256);
        SeenSet seen;
        MonitorSession session(make_config(SessionStartPolicy::kOnlyNew), clock, probe, queue, seen,
                               nullptr, nullptr);
        std::string err;
        check(session.start(&err), "B 启动预检通过");
        const SessionCounters c = session.run(StopToken{});
        check(c.pushed == 1, "F-39 启动后拷入、保留旧 mtime 的文件被接入");
        check(c.skipped_in_window == 0, "F-39 kOnlyNew 不做时间窗过滤");
        const DiscoveryKey copied = make_discovery_key(
                "test", canonicalize_path("fake:/watch/copied_with_old_mtime.dxd"), 8192,
                now_ns - 200 * kDayMs * 1000000LL);
        check(seen.stage_of(copied) == AdmissionStage::kEnqueued,
              "F-39 该文件是 kEnqueued（不是 kBaseline）");
        check(seen.stage_of(copied) != AdmissionStage::kBaseline,
              "F-39 关键：旧 mtime 不被当成「启动前已存在」");
    }

    // =====================================================================
    // C. F-40：队列满 + 同一轮 stop → 停在 kPendingAdmission 且 journal 有记录
    // =====================================================================
    {
        dva::test::FakeDirectoryProbe probe;
        ManualClock clock;
        const std::int64_t now_ns = (kWallBaseMs + 1000) * 1000000LL;
        probe.add("a.dxd", 4096, now_ns - 1 * kDayMs * 1000000LL);
        probe.add("b.dxd", 4096, now_ns - 2 * kDayMs * 1000000LL);
        probe.add("c.dxd", 4096, now_ns - 3 * kDayMs * 1000000LL);

        InMemoryAdmissionQueue queue(2); // 容量 2，第 3 个必然失败
        SeenSet seen;
        FileAdmissionJournal journal((tmp_root() / "C").string());
        MonitorSession session(make_config(SessionStartPolicy::kBackfill), clock, probe, queue,
                               seen, nullptr, &journal);
        EventLog log;
        session.set_event_sink(log.sink());
        std::string err;
        check(session.start(&err), "C 启动预检通过");
        const SessionCounters c = session.run(StopToken{});

        check(c.pushed == 2, "F-40 容量 2 时正好入队 2 个");
        check(queue.rejected_full() >= 1, "F-40 确实发生过队列满（不是没触发）");
        const JournalLoadResult journaled = journal.load();
        check(journaled.status == JournalStatus::kOk, "F-40 journal 可读");
        check(journaled.entries.size() == 1, "F-40 journal 里恰好 1 条待入队记录");

        // 枚举按 mtime **升序**，所以先入队的是最老的 c、b，被挤出来的是最新的 a。
        // 这个顺序本身不重要，但断言必须与它一致——否则断言的是"某个文件"，
        // 而不是"第 3 个"。
        const DiscoveryKey third =
                make_discovery_key("test", canonicalize_path("fake:/watch/a.dxd"), 4096,
                                   now_ns - 1 * kDayMs * 1000000LL);
        check(seen.stage_of(third) == AdmissionStage::kPendingAdmission,
              "F-40 被挤出队列的那个停在 kPendingAdmission（不是被吞掉）");
        check(sum_stages(seen) == probe.file_count(),
              "F-40 七态计数之和 == 目录里的文件数（3 个都有态）");
        check(log.has_code("queue_full"), "F-40 队列满有可见事件");
        check(c.pending_admission == 1, "F-40 SessionStopped.pending_admission == 1");
        check(c.abandoned == 0, "F-40 队列满不等于放弃");
    }

    // =====================================================================
    // D. F-40 续：崩溃（journal 已落盘、try_push 从未成功）→ 重启恢复
    // =====================================================================
    {
        dva::test::FakeDirectoryProbe probe;
        ManualClock clock;
        const std::int64_t now_ns = (kWallBaseMs + 1000) * 1000000LL;
        probe.add("a.dxd", 4096, now_ns - 1 * kDayMs * 1000000LL);
        probe.add("b.dxd", 4096, now_ns - 2 * kDayMs * 1000000LL);

        const std::string journal_dir = (tmp_root() / "D").string();
        DiscoveryKey second;
        {
            InMemoryAdmissionQueue queue(1); // 只有 1 个能进
            SeenSet seen;
            FileAdmissionJournal journal(journal_dir);
            MonitorSession session(make_config(SessionStartPolicy::kBackfill), clock, probe, queue,
                                   seen, nullptr, &journal);
            std::string err;
            check(session.start(&err), "D 第一次会话启动");
            const SessionCounters c = session.run(StopToken{});
            check(c.pushed == 1 && c.pending_admission == 1, "F-40 第一次会话：1 入队 / 1 待入队");
            second = make_discovery_key("test", canonicalize_path("fake:/watch/a.dxd"), 4096,
                                        now_ns - 1 * kDayMs * 1000000LL);
            check(seen.stage_of(second) == AdmissionStage::kPendingAdmission,
                  "F-40 崩溃前该键停在 kPendingAdmission");
        }

        // ---- 重启：**全新的 SeenSet**（进程重启），同一个 journal 文件 ----
        {
            InMemoryAdmissionQueue queue(8);
            SeenSet seen2;
            FileAdmissionJournal journal(journal_dir);
            MonitorSession session(make_config(SessionStartPolicy::kOnlyNew), clock, probe, queue,
                                   seen2, nullptr, &journal);
            EventLog log;
            session.set_event_sink(log.sink());
            std::string err;
            check(session.start(&err), "F-40 重启会话启动");
            const SessionCounters c = session.run(StopToken{});

            check(c.resumed == 1, "F-40 重启从 journal 恢复 1 条（SessionResumed）");
            check(log.has(SessionEventKind::kResumed), "F-40 事件流有 session_resumed");
            check(seen2.stage_of(second) == AdmissionStage::kEnqueued,
                  "F-40 恢复的键最终进入队列（不是被基线吞掉）");
            check(seen2.stage_of(second) != AdmissionStage::kBaseline,
                  "F-40 关键：resume 先于 mark_baseline，恢复的键没被登记成基线");
            check(c.pending_admission == 0, "F-40 恢复后 journal 清空");
        }
    }

    // =====================================================================
    // E. F-41 ①：入队持续失败超过上限 → admission_starved + kAbandoned（可见）
    // =====================================================================
    {
        dva::test::FakeDirectoryProbe probe;
        ManualClock clock;
        probe.add("stuck.dxd", 4096, (kWallBaseMs + 1000) * 1000000LL - 1 * kDayMs * 1000000LL);

        InMemoryAdmissionQueue queue(0); // 永远塞不进去
        SeenSet seen;
        FileAdmissionJournal journal((tmp_root() / "E").string());
        SessionConfig cfg = make_config(SessionStartPolicy::kBackfill, 3);
        cfg.max_admission_retries = 2;
        MonitorSession session(cfg, clock, probe, queue, seen, nullptr, &journal);
        EventLog log;
        session.set_event_sink(log.sink());
        std::string err;
        check(session.start(&err), "E 启动预检通过");
        const SessionCounters c = session.run(StopToken{});

        check(c.abandoned == 1, "F-41 ① 超限后显式放弃（kAbandoned）");
        check(log.has_code("admission_starved"), "F-41 ① 有 admission_starved 诊断");
        const DiscoveryKey key =
                make_discovery_key("test", canonicalize_path("fake:/watch/stuck.dxd"), 4096,
                                   (kWallBaseMs + 1000) * 1000000LL - 1 * kDayMs * 1000000LL);
        check(seen.stage_of(key) == AdmissionStage::kAbandoned, "F-41 ① seen 里是 kAbandoned");
        check(session.deferred_attempts(key) >= 2, "F-41 ① 重试次数有上界且被记录");
        check(seen.admission_attempts(key) == 0,
              "F-41 ① 队列满不计入 M2 的拒绝次数（两个计数不混）");
        check(journal.load().entries.empty(), "F-41 ① 放弃后 journal 不留残条");
        check(c.rounds <= 3, "F-41 ① 不死循环（轮数有界）");
    }

    // =====================================================================
    // F. F-41 ②：journal 不可用 → SessionStartFailed{journal_unavailable}
    // =====================================================================
    //
    // 触发手段：把 journal 的目录指向一个**普通文件**。`create_directories`
    // 必然失败（"不是目录"），于是 `open()` 返回 `kUnavailable`。
    // 不用"把目录设成只读"：Windows 上目录的只读位不阻止创建文件，
    // 那条路造不出真实失败，用例会**假绿**。
    {
        const std::string blocker = (tmp_root() / "blocker.bin").string();
        {
            std::ofstream f(blocker, std::ios::binary | std::ios::trunc);
            f << "not a directory";
        }
        dva::test::FakeDirectoryProbe probe;
        ManualClock clock;
        probe.add("a.dxd", 4096, (kWallBaseMs + 1000) * 1000000LL);

        InMemoryAdmissionQueue queue(8);
        SeenSet seen;
        FileAdmissionJournal journal(blocker); // 目录位置是个文件
        MonitorSession session(make_config(SessionStartPolicy::kOnlyNew), clock, probe, queue, seen,
                               nullptr, &journal);
        EventLog log;
        session.set_event_sink(log.sink());
        std::string err;
        const bool started = session.start(&err);
        check(!started, "F-41 ② journal 不可用 → 启动失败");
        check(err == "journal_unavailable", "F-41 ② 失败码是 journal_unavailable");
        check(session.state() == SessionState::kFailed, "F-41 ② 会话停在 kFailed");
        check(log.has(SessionEventKind::kStartFailed), "F-41 ② 有 SessionStartFailed 事件");
        const SessionCounters c = session.run(StopToken{});
        check(c.pushed == 0, "F-41 ② 失败后不得降级成「能跑但会丢」");
    }

    // =====================================================================
    // G. F-51：M2 拒绝后必须能重新准入（阻断级）
    // =====================================================================
    {
        dva::test::FakeDirectoryProbe probe;
        ManualClock clock;
        probe.add("retry_me.dxd", 4096, (kWallBaseMs + 1000) * 1000000LL - 1 * kDayMs * 1000000LL);

        InMemoryAdmissionQueue queue(256);
        SeenSet seen;
        InMemoryLedgerSink ledger;
        StabilityPolicy sp;
        sp.quiet_ms = 0; // 稳定窗口 0：第二次观察即可通过（第一次**永远**先等）
        FileAdmission admission(clock, probe, &ledger, &seen, sp);
        SyncAdmission consumer{ admission, seen, ledger, InFlightSet{} };
        queue.set_consumer([&consumer](const FileCandidate &c) { consumer(c); });

        FileAdmissionJournal journal((tmp_root() / "G").string());
        MonitorSession session(make_config(SessionStartPolicy::kBackfill, 2), clock, probe, queue,
                               seen, nullptr, &journal);
        std::string err;
        check(session.start(&err), "G 启动预检通过");
        const SessionCounters c = session.run(StopToken{});

        check(consumer.decide_calls >= 2, "F-51 ② 该文件第 2 轮重新进入 M2");
        check(!consumer.stage_after.empty() && consumer.stage_after[0] == AdmissionStage::kRejected,
              "F-51 ① 首轮拒绝后 seen 是 kRejected（不是 kEnqueued）");
        check(consumer.accepted == 1, "F-51 ④ 会话最终处理了 1 个文件（v2.2 在此为 0）");
        const DiscoveryKey key =
                make_discovery_key("test", canonicalize_path("fake:/watch/retry_me.dxd"), 4096,
                                   (kWallBaseMs + 1000) * 1000000LL - 1 * kDayMs * 1000000LL);
        check(seen.stage_of(key) == AdmissionStage::kProcessed, "F-51 终态是 kProcessed");
        check(sum_stages(seen) == probe.file_count(),
              "F-51 ⑤ 七态计数之和 == 目录里的文件数（多轮枚举不重复计）");
        // `pushed` 记的是**成功入队次数**，不是"被接受的文件数"：第 1 次入队
        // 后 M2 判 Unstable，第 2 次入队后 M2 接受 → 2 次。
        // 若把两者混成一个计数，"M2 拒了多少"就再也看不出来。
        check(c.pushed == 2, "F-51 入队 2 次（第 1 次被 M2 拒、第 2 次接受）");
        check(c.paused_events == 0, "F-51 队列没满过（这条路径不涉及背压）");
    }

    // =====================================================================
    // H. F-01：监控目录被移走再放回
    // =====================================================================
    {
        dva::test::FakeDirectoryProbe probe;
        ManualClock clock;
        const std::int64_t now_ns = (kWallBaseMs + 1000) * 1000000LL;
        probe.add("a.dxd", 4096, now_ns - 1 * kDayMs * 1000000LL);
        probe.add("b.dxd", 4096, now_ns - 2 * kDayMs * 1000000LL);
        // 第 1 次枚举时目录"不在"（被移走），第 2 次起恢复。
        std::uint64_t lists = 0;
        probe.on_list = [&probe, &lists]() {
            ++lists;
            probe.set_present(lists != 1);
        };

        InMemoryAdmissionQueue queue(256);
        SeenSet seen;
        MonitorSession session(make_config(SessionStartPolicy::kBackfill, 3), clock, probe, queue,
                               seen, nullptr, nullptr);
        EventLog log;
        session.set_event_sink(log.sink());
        std::string err;
        check(session.start(&err), "F-01 启动时目录还在");
        const SessionCounters c = session.run(StopToken{});

        check(log.has(SessionEventKind::kDegraded), "F-01 目录消失有 monitor_degraded");
        check(log.has(SessionEventKind::kRecovered), "F-01 恢复后有 monitor_recovered");
        check(c.pushed == 2, "F-01 恢复后窗口内的文件照常入队（不丢）");
        check(!log.has_code("file_disappeared"), "F-01 不产生假的「文件消失」事件");
    }

    // =====================================================================
    // I. kManual：主循环不产出，scan_once() 是唯一入口
    // =====================================================================
    {
        dva::test::FakeDirectoryProbe probe;
        ManualClock clock;
        const std::int64_t now_ns = (kWallBaseMs + 1000) * 1000000LL;
        probe.add("m1.dxd", 4096, now_ns - 1 * kDayMs * 1000000LL);
        probe.add("m2.dxd", 4096, now_ns - 2 * kDayMs * 1000000LL);

        InMemoryAdmissionQueue queue(256);
        SeenSet seen;
        MonitorSession session(make_config(SessionStartPolicy::kManual, 2), clock, probe, queue,
                               seen, nullptr, nullptr);
        std::string err;
        check(session.start(&err), "I 启动预检通过");
        const SessionCounters c = session.run(StopToken{});
        check(c.pushed == 0, "kManual 主循环不产出候选（v2.2 的 break 写在这里）");

        const ScanReport report = session.scan_once();
        check(report.ok, "kManual scan_once() 成功");
        check(report.enumerated == 2, "scan_once 枚举到 2 个");
        check(report.pushed == 2, "scan_once 入队 2 个（手动模式的唯一入口）");
        check(queue.depth() == 2, "scan_once 之后队列里有 2 个");

        // 非 kManual 策略调 scan_once() 必须被拒——否则"手动触发"就成了绕过策略的后门。
        InMemoryAdmissionQueue q2(8);
        SeenSet s2;
        MonitorSession other(make_config(SessionStartPolicy::kOnlyNew, 1), clock, probe, q2, s2,
                             nullptr, nullptr);
        check(other.start(&err), "I 第二个会话启动");
        const ScanReport rejected = other.scan_once();
        check(!rejected.ok && rejected.error_code == "not_manual",
              "非 kManual 策略调 scan_once() 被拒（不是静默生效）");
    }

    std::filesystem::remove_all(tmp_root(), ec);

    evidence.set_failures(failures);
    if (failures == 0) {
        std::printf("\nP5_MONITOR_SESSION_PASSED\n");
        return 0;
    }
    std::printf("\nP5_MONITOR_SESSION_FAILED: %d\n", failures);
    return 1;
}
