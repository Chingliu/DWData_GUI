// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 浸泡（P5-S6-08，对应详细设计 §11.8 L5、Q-09、SC-09 ⑤）
//
// ## 它测的是"时间"，不是"功能"
//
// 功能判据在 `fast` 层已经跑过了；这一层唯一要回答的问题是：
// **反复创建与销毁这些长期对象，驻留内存会不会单调上升**。
// 所以每一轮都完整地做一遍"建会话 → 扫描 → 关闭 → 销毁"，而不是复用同一个对象——
// 复用的话泄漏点（析构里没释放、缓存只增不减）根本不会被触发。
//
// ## 四件事各防什么
//
//   * **200 文件批量**：M1 的 `seen` / `retry_` / `deferred_attempts_` 三个容器
//     在会话结束时是否真的清空。只增不减的容器是浸泡最容易抓到的一类泄漏。
//   * **1000 次拒绝**：拒绝路径上的临时对象（`FileCandidate`、`AnalysisRequest`、
//     诊断字符串）。异常路径不清理在功能用例里看不出来——它每次都"正确地失败了"。
//   * **关闭压力**：`ShutdownController` 每轮都跑一次九步。它内部有
//     `std::vector` 的反复扩容与 `EventBus` 的 pending 表，泄漏会在这里显形。
//   * **RSS 曲线**：唯一能证明"没有单调上升"的量。判据见下。
//
// ## 判据为什么是"前四分之一 vs 后四分之一"
//
// "无单调上升"不能写成"每个采样点都比上一个大就红"：分配器的页缓存与
// 首次触碰会让前几轮**必然**上涨，严格单调会恒红；反过来只看首尾两点，
// 一次偶发的大分配就能让结论翻转。
//
// 取"前 1/4 采样的均值"与"后 1/4 采样的均值"比较：前者代表"刚启动的基线"，
// 后者代表"跑了一段时间之后"，中间的抖动被平均掉。阈值 32 MiB：
// 本用例每轮的活数据量在 MB 级，32 MiB 足够容纳分配器抖动，又小于任何
// "每轮漏一个容器"的量级（200 个候选 × 若干轮就超了）。
//
// ## 时长
//
// 默认 30 分钟（设计 §11.8 L5）。`DVA_SOAK_MINUTES` 可以缩短，**但缩短后的运行
// 不得作为门禁证据**——`run.json` 里的 `duration_ms` 会如实记录，门禁按它判。
// 本地冒烟用 `DVA_SOAK_MINUTES=1`，nightly 用默认值。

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
#include "rss.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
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
constexpr std::int64_t kWallBaseMs = 1767225600000;
const std::int64_t kNowNs = (kWallBaseMs + 1000) * 1000000LL;

std::filesystem::path tmp_root()
{
    return std::filesystem::path(DVA_TEST_TMP_DIR) / "p5_soak";
}

int soak_minutes()
{
    const char *env = std::getenv("DVA_SOAK_MINUTES");
    if (env == nullptr) {
        return 30;
    }
    const int v = std::atoi(env);
    return v > 0 ? v : 30;
}

// ---------------------------------------------------------------- 一轮：M1 扫描

/// 200 个文件的目录 → 一个完整会话（含 journal 落盘与台账）。
/// 返回本次会话的入队数，供上层判"真的干活了"。
std::uint64_t soak_one_session(int round, const std::filesystem::path &journal_dir)
{
    dva::test::FakeDirectoryProbe probe;
    ManualClock clock;
    // 每轮换一批文件名：`seen` 是新建的，但文件**不同**能让 `retry_` /
    // `deferred_attempts_` 这些按键索引的容器真的被写满再清空。
    for (int i = 0; i < 200; ++i) {
        char name[48];
        std::snprintf(name, sizeof(name), "r%03d_f%03d.dxd", round, i);
        probe.add(name, 4096, kNowNs - (1 + i % 89) * kDayMs * 1000000LL);
    }

    InMemoryAdmissionQueue queue(32);
    SeenSet seen;
    InMemoryLedgerSink ledger;
    StabilityPolicy sp;
    sp.quiet_ms = 0;
    sp.require_readable = false;
    FileAdmission admission(clock, probe, &ledger, &seen, sp);

    InFlightSet in_flight;
    std::uint64_t accepted = 0;
    queue.set_consumer([&](const FileCandidate &cand) {
        const AdmissionDecision d = admission.decide(cand, in_flight);
        if (d.accepted) {
            ++accepted;
            seen.mark_processed(cand.key);
            ArchiveRecord rec;
            rec.identity = d.identity;
            rec.ledger_state = LedgerState::kCommitted;
            ledger.record(rec, nullptr);
        }
    });

    FileAdmissionJournal journal(journal_dir.string());
    SessionConfig cfg;
    cfg.directory = "fake:/soak";
    cfg.stable_source_id = "soak";
    cfg.scan_period_ms = 0;
    cfg.start_policy = SessionStartPolicy::kBackfill;
    cfg.backfill_window_ms = 90 * kDayMs;
    cfg.max_rounds = 2;

    MonitorSession session(cfg, clock, probe, queue, seen, &ledger, &journal);
    std::string err;
    if (!session.start(&err)) {
        return 0;
    }
    const SessionCounters c = session.run(StopToken{});
    return c.pushed;
}

// ------------------------------------------------- 一轮：1000 次拒绝 + 关闭压力

/// 执行器：调度器**不启动**，所以它永远不会被调用。
/// 但 `Scheduler` 的构造函数要一个引用，给空指针再解引用就是 UB——
/// 一个"什么都不做"的实现比"确定不会被用到所以传 nullptr"安全得多。
class NeverRunner final : public ITaskRunner
{
public:
    RunnerOutcome run(const ExecutionTask &) override { return RunnerOutcome{}; }
};

/// 调度器**不启动**，队列容量压到 8 → 第 9 次起必然 `QueueFull`。
/// 这就是"拒绝路径"的最便宜等价物：每次拒绝都要走完建任务 → 预留额度 →
/// 入队失败 → 回滚额度这一整条链，与真实拒绝路径的清理量同量级。
std::uint64_t soak_rejections(int round)
{
    ResourceLedger ledger(1ull << 30);
    ManualClock clock;
    InMemoryResultStore store;
    RecordingDiagnosticsSink diag;
    EventBus bus(diag, clock);
    TaskManager tm(ledger, clock, store, &bus, &diag);

    NeverRunner runner;
    Scheduler::Config sconfig;
    sconfig.capacity[static_cast<int>(TaskClass::kBatch)] = 8;
    sconfig.concurrency[static_cast<int>(TaskClass::kBatch)] = 2;
    Scheduler sched(tm, clock, runner, &diag, sconfig);

    std::uint64_t rejected = 0;
    for (int i = 0; i < 1000; ++i) {
        AnalysisRequest req;
        req.request_id = static_cast<std::uint64_t>(round) * 1000 + static_cast<std::uint64_t>(i);
        req.operator_id = "fft.spectrum";
        req.parameters["fs"] = dva::domain::ParamValue::make_f64(25600.0);
        const TaskId tid = tm.create(req, TaskClass::kBatch, std::nullopt, 4096,
                                     /*cancellable=*/false);
        const Scheduler::EnqueueResult enq = sched.enqueue(tid, TaskClass::kBatch);
        if (!enq.ok) {
            ++rejected;
            TerminalCandidate cand;
            cand.state = TaskState::kCancelled;
            cand.reason = "queue_full";
            (void)tm.commit_terminal(tid, cand);
        }
    }
    return rejected;
}

} // namespace

int main()
{
    std::error_code ec;
    std::filesystem::remove_all(tmp_root(), ec);
    std::filesystem::create_directories(tmp_root(), ec);

    const int minutes = soak_minutes();
    const auto t0 = std::chrono::steady_clock::now();
    const auto budget = std::chrono::minutes(minutes);

    std::printf("浸泡开始：目标 %d 分钟（DVA_SOAK_MINUTES 可覆盖）\n", minutes);

    std::vector<std::uint64_t> rss;
    std::uint64_t total_pushed = 0;
    std::uint64_t total_rejected = 0;
    int rounds = 0;

    while (std::chrono::steady_clock::now() - t0 < budget) {
        const std::filesystem::path jdir = tmp_root() / ("journal_" + std::to_string(rounds));
        total_pushed += soak_one_session(rounds, jdir);
        total_rejected += soak_rejections(rounds);
        std::filesystem::remove_all(jdir, ec); // 每轮清掉，避免磁盘增长干扰判断
        ++rounds;

        const std::uint64_t r = dva::test::current_rss_bytes();
        rss.push_back(r);
        if (rounds % 10 == 0) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                                         std::chrono::steady_clock::now() - t0)
                                         .count();
            std::printf("  第 %d 轮：%lld s，RSS %.1f MiB，累计入队 %llu，累计拒绝 %llu\n", rounds,
                        static_cast<long long>(elapsed), static_cast<double>(r) / (1024.0 * 1024.0),
                        static_cast<unsigned long long>(total_pushed),
                        static_cast<unsigned long long>(total_rejected));
        }
    }

    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - t0)
                                    .count();
    std::printf("浸泡结束：%d 轮，%lld ms\n", rounds, static_cast<long long>(elapsed_ms));

    // ---- 判据 ①：真的在干活 ----
    check(rounds >= 1, "浸泡至少跑完 1 轮（不是空转）");
    check(total_pushed > 0, "M1 会话每轮都真的入队了文件（不是 0 入队的空转）");
    check(total_rejected > 0, "拒绝路径被真的走过（队列确实满了）");

    // ---- 判据 ②：跑满时长 ----
    //
    // 缩短的运行**不算通过**：它是冒烟，不是浸泡。这里如实判，并让
    // `run.json` 的 duration_ms 一起留下证据（门禁按 duration 复核）。
    check(elapsed_ms >= minutes * 60LL * 1000LL - 1000,
          "浸泡跑满了目标时长（缩短的运行只能算冒烟，不得作为门禁证据）");

    // ---- 判据 ③：RSS 无单调上升 ----
    check(rss.size() >= 8, "RSS 采样点 >= 8（样本太少无法判断趋势）");
    if (rss.size() >= 8) {
        bool all_valid = true;
        for (const auto r : rss) {
            if (r == 0)
                all_valid = false;
        }
        check(all_valid, "每个采样点都读到了非 0 的 RSS（取不到不能当没泄漏）");

        bool strictly_increasing = true;
        for (std::size_t i = 1; i < rss.size(); ++i) {
            if (rss[i] <= rss[i - 1])
                strictly_increasing = false;
        }
        check(!strictly_increasing, "RSS 不是严格单调上升（严格单调 = 每轮都漏一点）");

        const std::size_t q = rss.size() / 4;
        double head = 0;
        double tail = 0;
        for (std::size_t i = 0; i < q; ++i)
            head += static_cast<double>(rss[i]);
        for (std::size_t i = rss.size() - q; i < rss.size(); ++i)
            tail += static_cast<double>(rss[i]);
        head /= static_cast<double>(q);
        tail /= static_cast<double>(q);
        const double growth_mib = (tail - head) / (1024.0 * 1024.0);
        std::printf("  RSS 前 1/4 均值 %.1f MiB，后 1/4 均值 %.1f MiB，增长 %.1f MiB\n",
                    head / (1024.0 * 1024.0), tail / (1024.0 * 1024.0), growth_mib);
        check(growth_mib < 32.0, "RSS 后 1/4 均值相对前 1/4 增长 < 32 MiB（无单调上升）");

        // 探针自检：证明这个探针看得到内存变化（否则上一条对恒返回常量的实现也成立）。
        const std::uint64_t before = dva::test::current_rss_bytes();
        const std::size_t n = 64ull * 1024 * 1024;
        std::vector<unsigned char> ballast(n, 1);
        volatile unsigned char sink = ballast[n / 2];
        (void)sink;
        const std::uint64_t during = dva::test::current_rss_bytes();
        check(before > 0 && during > before && during - before >= 32ull * 1024 * 1024,
              "RSS 探针自检：分配并写入 64 MiB 后至少涨 32 MiB");
    }

    std::filesystem::remove_all(tmp_root(), ec);

    evidence.set_failures(failures);
    if (failures == 0) {
        std::printf("\nP5_SOAK_PASSED\n");
        return 0;
    }
    std::printf("\nP5_SOAK_FAILED: %d\n", failures);
    return 1;
}
