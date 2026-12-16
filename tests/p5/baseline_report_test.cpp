// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 启动基线是否可观测 / 准入口径（2026-11-06 现场事故的回归靶子）
//
// ## 事故原样（`share/` 目录实测）
//
//   1. 启动监控**之前**放进 `my_data_zhongjianxxx.dxd`；
//   2. 启动后复制出 `… - 副本.dxd`，只有副本被分析；
//   3. 统计卡"今日发现文件"显示 **2**（实际只分析了 1 个文件）；
//   4. 重启程序后四张卡全 **0**。
//
// 本文件锁 ①②，③ 的持久域一半在 `p7.daily_stats`，界面一半在 `p9.today_cards`。
//
// ## 三条断言各自防什么
//
// A. `kOnlyNew` 的基线登记**必须看得见**：205 轮扫描里被跳过 205 次，而事故日志
//    0 条记录——"被故意跳过"与"扫描根本没看见"在日志里同形。所以要求
//    `SessionCounters::baseline` + 一条带 path 的 `kSkipped` 事件（`baseline_skipped`）。
// B. `pushed` 是**尝试次数**，`admitted` 是**文件数**。首次观察必被稳定性门拒绝，
//    同一文件会 push 两次（F-51 已把这件事写死）。卡片要显示文件数。
// C. 同一个目录、同一批文件，`kBackfill` 下基线必须是 0 且文件被处理——
//    这是"配置可切换策略"的语义锚点（没有它，A 的数字可能只是"恰好"）。
//
// ## DVA_MUTATION（改哪一行会红）
//
//   * `mark_baseline()` 不落 `baseline_skipped` → A ② 红；
//   * `counters_.baseline` 不累加 → A ① / A ⑤ 红；
//   * `admitted` 改到 `try_push()` 之前累加（同 `pushed` 的口径） → B ② 红；
//   * `kBackfill` 也登记基线 → C ① 红。

#include "dva/application/FileAdmission.h"
#include "dva/application/Identity.h"
#include "dva/application/MonitorSession.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/LedgerSink.h"

#include "fake_fs.h"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

using namespace dva::application;

namespace {

constexpr std::int64_t kDayMs = 24LL * 3600 * 1000;
/// 固定的"现在"（毫秒）。用例不依赖墙上时钟，也不受时区影响。
constexpr std::int64_t kNowMs = 1'800'000'000'000LL;

int g_failures = 0;
int g_assertions = 0;

void check(bool ok, const char *what)
{
    ++g_assertions;
    if (!ok) {
        std::printf("[FAIL] %s\n", what);
        ++g_failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

void check_u64(std::uint64_t actual, std::uint64_t expected, const char *what)
{
    ++g_assertions;
    if (actual != expected) {
        std::printf("[FAIL] %s（实际 %llu，期望 %llu）\n", what,
                    static_cast<unsigned long long>(actual),
                    static_cast<unsigned long long>(expected));
        ++g_failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

// ---------------------------------------------------------------- 时钟

class FixedClock final : public IClock
{
public:
    explicit FixedClock(std::int64_t start_ms = 0) : monotonic_(start_ms), wall_ms_(kNowMs) { }

    std::int64_t monotonic_ms() const override { return monotonic_; }
    std::int64_t wallclock_unix_ms() const override { return wall_ms_; }

private:
    std::int64_t monotonic_;
    std::int64_t wall_ms_;
};

// ---------------------------------------------------------------- 事件收集

struct EventLog
{
    std::vector<SessionEvent> events;

    SessionEventSink sink()
    {
        return [this](const SessionEvent &e) { events.push_back(e); };
    }
    std::size_t count_of(SessionEventKind kind) const
    {
        std::size_t n = 0;
        for (const SessionEvent &e : events) {
            if (e.kind == kind)
                ++n;
        }
        return n;
    }
    const SessionEvent *find(const char *code) const
    {
        for (const SessionEvent &e : events) {
            if (e.code == code)
                return &e;
        }
        return nullptr;
    }
};

/// 与 `scenario_s6_test.cpp` 的 `Consumer` 同一套路：把 M2 挂在队列上，
/// 让"入队 → 准入 → 台账"在一轮内闭环，这样 `admitted` 是确定的。
struct Consumer
{
    FileAdmission &admission;
    InFlightSet in_flight;
    std::vector<AdmissionDecision> decisions;

    void operator()(const FileCandidate &cand)
    {
        const AdmissionDecision d = admission.decide(cand, in_flight);
        decisions.push_back(d);
    }
};

StabilityPolicy instant_policy()
{
    StabilityPolicy sp;
    sp.quiet_ms = 0;
    sp.require_readable = false;
    sp.min_bytes = 0;
    return sp;
}

SessionConfig make_config(SessionStartPolicy policy, std::uint32_t max_rounds = 1)
{
    SessionConfig cfg;
    cfg.directory = "fake:/watch";
    cfg.stable_source_id = "test";
    cfg.scan_period_ms = 0;
    cfg.start_policy = policy;
    cfg.backfill_window_ms = 90 * kDayMs;
    cfg.max_rounds = max_rounds;
    return cfg;
}

} // namespace

// =====================================================================
// A. 基线登记必须看得见（事故第 1 步）
// =====================================================================

static void test_baseline_is_observable()
{
    std::printf("\n--- A. 启动前已存在的文件：跳过必须有计数与事件 ---\n");

    dva::test::FakeDirectoryProbe probe;
    FixedClock clock(1000);
    probe.add("preexisting.dxd", 4096, (kNowMs - 5 * kDayMs) * 1000000LL);

    InMemoryAdmissionQueue queue(16);
    SeenSet seen;
    MonitorSession session(make_config(SessionStartPolicy::kOnlyNew), clock, probe, queue, seen,
                           nullptr, nullptr);
    EventLog log;
    session.set_event_sink(log.sink());
    std::string err;
    check(session.start(&err), "A 启动预检通过");
    const SessionCounters c = session.run(StopToken{});

    // 产品语义不变：启动前就存在的文件在 kOnlyNew 下**不处理**（ADR-P5-J）。
    check_u64(c.pushed, 0, "A ① kOnlyNew 不处理启动前已存在的文件（策略语义不变）");
    // ★ 但它必须**说出来**。事故当天的日志里这个数字是"不存在"，不是 0。
    check_u64(c.baseline, 1, "A ② 基线登记计数 == 1（跳过要有计数，不能只是静默）");
    const SessionEvent *ev = log.find("baseline_skipped");
    check(ev != nullptr, "A ③ 基线文件产生一条 baseline_skipped 事件");
    if (ev != nullptr) {
        check(ev->kind == SessionEventKind::kSkipped,
              "A ④ 事件 kind 是 kSkipped（跳过是策略行为，不是故障）");
        check(ev->path.find("preexisting.dxd") != std::string::npos,
              "A ⑤ 事件带出文件路径（哪个文件被跳过必须是事实）");
    }
    check_u64(log.count_of(SessionEventKind::kSkipped), 1,
              "A ⑥ 基线事件只报一次（不是每轮扫一次报一次）");

    const SessionEvent *started = nullptr;
    for (const SessionEvent &e : log.events) {
        if (e.kind == SessionEventKind::kStarted) {
            started = &e;
        }
    }
    check(started != nullptr && started->counters.baseline == 1,
          "A ⑦ SessionStarted 带出 baseline 计数（启动那一刻就说清跳过了几个）");
}

// =====================================================================
// B. pushed 是尝试次数，admitted 是文件数（事故第 3 步）
// =====================================================================

static void test_admitted_counts_files()
{
    std::printf("\n--- B. admitted 去重：一个文件多次入队只算一个 ---\n");

    dva::test::FakeDirectoryProbe probe;
    FixedClock clock(1000);
    const std::int64_t mtime = (kNowMs - 1 * kDayMs) * 1000000LL;
    // 与事故完全同型：启动之后**复制进来**一份（kOnlyNew 不会把它当基线）。
    std::uint64_t lists = 0;
    probe.on_list = [&probe, &lists, mtime]() {
        ++lists;
        if (lists == 2) {
            probe.add("copied.dxd", 8192, mtime);
        }
    };

    InMemoryAdmissionQueue queue(16);
    SeenSet seen;
    InMemoryLedgerSink ledger;
    StabilityPolicy sp = instant_policy();
    // `quiet_ms = 0` 也挡不住第一次观察：M2 的"首次见到先等"是硬规则
    // （`FileAdmission.cpp:122-128`），所以这一个文件必然被 push 两次。
    FileAdmission admission(clock, probe, &ledger, &seen, sp);
    Consumer consumer{ admission, InFlightSet{}, {} };
    queue.set_consumer([&consumer](const FileCandidate &c) { consumer(c); });

    MonitorSession session(make_config(SessionStartPolicy::kOnlyNew, 2), clock, probe, queue, seen,
                           &ledger, nullptr);
    std::string err;
    check(session.start(&err), "B 启动预检通过");
    const SessionCounters c = session.run(StopToken{});

    check_u64(c.pushed, 2, "B ① push 两次（第 1 次被稳定性门拒，第 2 次接受）——这是事实");
    check_u64(c.admitted, 1, "B ② admitted == 1（去重后的文件数，卡片该显示的就是它）");
    check(c.admitted < c.pushed, "B ③ 两个口径必须能分开（否则卡片把尝试数当文件数）");

    const auto rejected = std::count_if(consumer.decisions.begin(), consumer.decisions.end(),
                                        [](const AdmissionDecision &d) { return !d.accepted; });
    check_u64(static_cast<std::uint64_t>(rejected), 1,
              "B ④ 前置：确实发生过一次拒绝（否则这条用例没测到去重）");

    const DiscoveryKey key =
            make_discovery_key("test", canonicalize_path("fake:/watch/copied.dxd"), 8192, mtime);
    check(seen.stage_of(key) == AdmissionStage::kEnqueued,
          "B ⑤ 文件在 kEnqueued（admitted 计的是「进了流水线」，不是「算完了」）");
}

// =====================================================================
// C. 同一目录换策略：kBackfill 下基线为 0（配置开关的语义锚点）
// =====================================================================

static void test_backfill_has_no_baseline()
{
    std::printf("\n--- C. kBackfill：同一目录、同一文件，基线 0 且被处理 ---\n");

    dva::test::FakeDirectoryProbe probe;
    FixedClock clock(1000);
    probe.add("preexisting.dxd", 4096, (kNowMs - 5 * kDayMs) * 1000000LL);

    InMemoryAdmissionQueue queue(16);
    SeenSet seen;
    InMemoryLedgerSink ledger;
    StabilityPolicy sp = instant_policy();
    FileAdmission admission(clock, probe, &ledger, &seen, sp);
    Consumer consumer{ admission, InFlightSet{}, {} };
    queue.set_consumer([&consumer](const FileCandidate &c) { consumer(c); });

    MonitorSession session(make_config(SessionStartPolicy::kBackfill, 2), clock, probe, queue, seen,
                           &ledger, nullptr);
    EventLog log;
    session.set_event_sink(log.sink());
    std::string err;
    check(session.start(&err), "C 启动预检通过");
    const SessionCounters c = session.run(StopToken{});

    check_u64(c.baseline, 0, "C ① kBackfill 不登记基线");
    check_u64(c.admitted, 1, "C ② 回补策略下同一文件被接纳为 1 个");
    check(log.find("baseline_skipped") == nullptr, "C ③ 没有基线跳过事件（不是「报了但没跳」）");
    const DiscoveryKey key =
            make_discovery_key("test", canonicalize_path("fake:/watch/preexisting.dxd"), 4096,
                               (kNowMs - 5 * kDayMs) * 1000000LL);
    check(seen.stage_of(key) == AdmissionStage::kEnqueued, "C ④ 文件进了流水线");
}

int main()
{
    test_baseline_is_observable();
    test_admitted_counts_files();
    test_backfill_has_no_baseline();

    std::printf("\n");
    if (g_failures == 0) {
        std::printf("P5_BASELINE_REPORT_PASSED（%d 条断言）\n", g_assertions);
        return 0;
    }
    std::printf("P5_BASELINE_REPORT_FAILED（%d 条断言，%d 条失败）\n", g_assertions, g_failures);
    return 1;
}
