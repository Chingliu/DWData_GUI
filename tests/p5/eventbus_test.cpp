// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 事件总线（P5-S1-06，对应 P5 详细设计 §9.5 / §9.5.1 / §9.6、ADR-0018 v2）
// F-21 / F-22 / F-42 / F-43
//
// 这组用例证明的是**两条通道互不干扰**：
//   * 终态：只允许延迟，不允许消失（去重表 + 逐订阅者 unacked + 退避重投）；
//   * 进度：可合并、可丢，但**丢数可见**，且积压不影响终态投递时延。
//
// F-42 的五条断言逐条对应 §9.5.1 的规则：①其余订阅者照常收到 ②退避重投且间隔递增
// ③超限转 needs_resync + error 诊断 ④resync 后补齐 ⑤投递线程未阻塞。
//
// DVA_MUTATION：
//   * 把 `deliver_once` 的 `catch` 分支改成 `pending_.erase(...)`（即 v2.1 的
//     "log 一下算隔离"）→ "F-42 ② 退避重投" 与 "F-42 ④ resync 补齐" 一起变红；
//   * 把 `unacked` 换成布尔"已投递" → "F-42 ① 其余订阅者照常收到" 变红；
//   * 让投递线程在 `emit_progress` 里推送（而不是订阅者 poll）→
//     "F-43 ④ 进度积压不影响终态" 变红（慢订阅者会拖住终态）；
//   * 把 `emit_progress` 的"替换同任务"改成"替换后再 push_back"（v1 的真身）→
//     "F-22 进度队列有界" 与 "F-22 不同任务涌入时队列仍有界" 一起变红
//     （已实测：容量 64 被 10 万条进度撑到 10 万，poll 出 1000 条 > 64）。
//   * 把 `wait_until_pumping` 换回 `wait_until`（冻住虚拟时钟）→ F-21 / F-42②③ /
//     F-43④ 六条同时红。**这不是实现坏了，是用例坏了**——所以这个 helper 的存在
//     本身是"退避真的走 IClock"的证据。

#include "dva/application/EventBus.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DiagnosticsSink.h"

#include "evidence.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

using namespace dva::application;

int failures = 0;

/// §11.7 证据：`main` 返回时落 `run.json`。`DVA_TEST_ID` 由 CMake 按 target
/// 注入（`dva_p5_x` → `p5.x`），与本用例的 ctest 名是同一个字符串。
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

/// 测试订阅者。`throw_budget` 是**还能抛几次**：>0 时 on_event 抛异常并递减。
/// 用"预算"而不是布尔，才能构造"持续抛异常 → 停止抛 → resync 补齐"这条完整链路。
class Recorder : public IEventSubscriber
{
public:
    explicit Recorder(SubscriberId id, int throw_budget = 0, bool resyncable = true)
        : id_(id), throw_budget_(throw_budget), resyncable_(resyncable)
    {
    }

    void on_event(const TerminalEvent &ev) override
    {
        if (throw_budget_.load() > 0) {
            --throw_budget_;
            ++attempts_;
            throw std::runtime_error("subscriber boom");
        }
        ++attempts_;
        std::lock_guard<std::mutex> lock(mu_);
        got_.push_back(ev);
    }

    std::vector<TerminalEvent> query_terminal_since(std::uint64_t seq) override
    {
        if (!resyncable_) {
            // "没有追平能力"的运行期表现：方法存在但答不了（§9.5.1 规则 3）。
            throw std::runtime_error("no_resync_capability");
        }
        std::lock_guard<std::mutex> lock(mu_);
        std::vector<TerminalEvent> out;
        for (const TerminalEvent &ev : got_) {
            if (ev.seq > seq) {
                out.push_back(ev);
            }
        }
        return out;
    }

    SubscriberId id() const override { return id_; }

    std::size_t count() const
    {
        std::lock_guard<std::mutex> lock(mu_);
        return got_.size();
    }
    std::vector<TerminalEvent> got() const
    {
        std::lock_guard<std::mutex> lock(mu_);
        return got_;
    }
    int attempts() const { return attempts_.load(); }
    void stop_throwing() { throw_budget_.store(0); }

private:
    SubscriberId id_;
    std::atomic<int> throw_budget_;
    bool resyncable_;
    std::atomic<int> attempts_{ 0 };
    mutable std::mutex mu_;
    std::vector<TerminalEvent> got_;
};

TerminalEvent make_event(TaskId tid, TaskState state = TaskState::kSucceeded)
{
    TerminalEvent ev;
    ev.task_id = tid;
    ev.state = state;
    ev.at_unix_ms = 0;
    ev.reason = "test";
    return ev;
}

/// 等条件成立（真实时间上限），避免用固定 sleep 制造不稳定用例。
template <typename Pred>
bool wait_until(Pred pred, int timeout_ms = 3000)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return pred();
}

/// 等条件成立，同时**推进虚拟时钟**。
///
/// 为什么必须有它：退避重投的到期时刻来自 `IClock`，而 `ManualClock` 不推进就
/// 永远等不到第二次投递。第一版用例在这里直接用了 `wait_until`，于是 F-21 /
/// F-42②③ / F-43④ 六条断言全红——红的原因**不是**实现不重投，而是用例把时钟
/// 冻在 0 点、让"退避 200 ms"变成了"永远"。
///
/// 用 pump 而不是改用 `SteadyClock`：真实时钟下"退避 200 ms"要么让用例变慢、
/// 要么在 CI 上抖，而这里要证明的恰恰是"退避被遵守"这件事本身可复现。
template <typename Pred>
bool wait_until_pumping(ManualClock &clock, Pred pred, int timeout_ms = 3000,
                        std::int64_t step_ms = 50)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        clock.advance(step_ms);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return pred();
}

// ---------------------------------------------------------------- 注册契约

void test_registration()
{
    RecordingDiagnosticsSink diag;
    ManualClock clock;
    EventBus bus(diag, clock);

    Recorder good(1);
    check(bus.register_subscriber(&good) == RegisterOutcome::kAccepted, "注册：正常订阅者被接受");
    check(bus.register_subscriber(&good) == RegisterOutcome::kRejectedDuplicate,
          "注册：同 id 重复注册被拒（不是静默覆盖）");

    Recorder no_resync(2, 0, /*resyncable=*/false);
    check(bus.register_subscriber(&no_resync) == RegisterOutcome::kRejectedNotResyncable,
          "§9.5.1-3 缺追平能力的订阅者注册被拒");
    check(diag.has("subscriber_not_resyncable"), "注册被拒有诊断");

    Recorder zero_id(0);
    check(bus.register_subscriber(&zero_id) == RegisterOutcome::kRejectedNotResyncable,
          "注册：id==0 视为不符合契约");
    check(bus.register_subscriber(nullptr) == RegisterOutcome::kRejectedNotResyncable,
          "注册：空指针被拒（不崩）");
}

// ------------------------------------------------------------ F-21 隔离异常

void test_f21_subscriber_throws()
{
    RecordingDiagnosticsSink diag;
    ManualClock clock;
    EventBus bus(diag, clock);
    Recorder healthy(1);
    Recorder broken(2, /*throw_budget=*/1); // 抛一次，之后正常
    check(bus.register_subscriber(&healthy) == RegisterOutcome::kAccepted, "F-21 注册健康订阅者");
    check(bus.register_subscriber(&broken) == RegisterOutcome::kAccepted, "F-21 注册会抛的订阅者");

    bus.start();
    check(bus.emit_terminal(make_event(7)), "F-21 提交终态");
    const bool delivered =
            wait_until_pumping(clock, [&] { return healthy.count() == 1 && broken.count() == 1; });
    check(delivered, "F-21 其它订阅者照常收到，抛异常的订阅者退避后也收到");
    check(diag.has("subscriber_threw"), "F-21 异常被隔离并记诊断（不是静默）");
    check(bus.running(), "F-21 总线没被一个坏订阅者搞崩");
    bus.stop();
}

// ------------------------------------------------------- F-42 退避重投与追平

void test_f42_retry_and_resync()
{
    RecordingDiagnosticsSink diag;
    ManualClock clock;
    EventBus::Config config;
    config.max_terminal_attempts = 3;
    config.backoff_base_ms = 1;
    config.backoff_cap_ms = 4;
    EventBus bus(diag, clock, config);

    Recorder healthy(1);
    Recorder doomed(2, /*throw_budget=*/1000); // 一直抛
    bus.register_subscriber(&healthy);
    bus.register_subscriber(&doomed);
    bus.start();

    bus.emit_terminal(make_event(11));
    const bool others_ok = wait_until([&] { return healthy.count() == 1; });
    check(others_ok, "F-42 ① 其余订阅者照常收到");
    check(wait_until_pumping(clock, [&] { return doomed.attempts() >= 2; }),
          "F-42 ② 抛异常的订阅者被重投（attempts 递增）");

    // ③ 超限 → needs_resync + error 级诊断；pending 不再拖住投递线程
    const bool degraded =
            wait_until_pumping(clock, [&] { return diag.has("terminal_delivery_degraded"); });
    check(degraded, "F-42 ③ 超限后记 terminal_delivery_degraded");
    check(diag.has_error("terminal_delivery_degraded"),
          "F-42 ③ 降级诊断是 **error 级**（§9.5.1 规则 2 要求 error，不是 warn）");
    check(bus.cursor(2).needs_resync, "F-42 ③ 该订阅者被标 needs_resync");
    check(wait_until_pumping(clock, [&] { return bus.pending_count() == 0; }),
          "F-42 ③ 超限后不再拖住投递线程（pending 清空）");

    // ⑤ 投递线程未阻塞：后续终态继续送达健康订阅者
    bus.emit_terminal(make_event(12));
    check(wait_until([&] { return healthy.count() == 2; }), "F-42 ⑤ 投递线程未被阻塞");

    // ④ 停止抛异常后 resync 补齐（历史来自总线，不依赖 pending）
    doomed.stop_throwing();
    const std::size_t resynced = bus.resync(2);
    check(resynced >= 1, "F-42 ④ resync 补齐了漏掉的终态");
    check(!bus.cursor(2).needs_resync, "F-42 ④ resync 后 needs_resync 清除");
    check(bus.cursor(2).acked_seq == bus.next_seq(), "F-42 ④ resync 后游标追平");
    bus.stop();
}

// ------------------------------------------------------- F-22 背压不丢终态

void test_f22_backpressure()
{
    RecordingDiagnosticsSink diag;
    ManualClock clock;
    EventBus::Config config;
    config.progress_capacity = 64;
    config.resync_threshold = 1000000; // 本用例只测进度背压，不测 lag
    EventBus bus(diag, clock, config);
    Recorder sub(1);
    bus.register_subscriber(&sub);
    bus.start();

    // 阶段一：8 个任务各推 12500 条。队列必须**有界**，而且同任务进度被
    // `replace_last_same_task` 合并掉了 —— 合并是"无损"，丢最旧是"有损"，
    // 两者不能混成一条断言：把合并当成丢弃会让 `dropped_progress` 谎报丢数。
    for (int i = 0; i < 100000; ++i) {
        ProgressEvent ev;
        ev.task_id = static_cast<TaskId>(i % 8);
        ev.ratio = 0.5;
        bus.emit_progress(ev);
    }
    std::vector<ProgressEvent> drained;
    const std::size_t taken = bus.poll_progress(1, &drained, 1000);
    check(taken <= config.progress_capacity, "F-22 进度队列有界（不超过 capacity）");
    check(bus.cursor(1).dropped_progress == 0, "F-22 同任务进度合并后无需丢弃（合并 ≠ 丢数）");

    // 阶段二：10 万个**互不相同**的任务，合并无从下手 → 必须丢最旧并计数可见。
    for (int i = 0; i < 100000; ++i) {
        ProgressEvent ev;
        ev.task_id = static_cast<TaskId>(i) + 1000u;
        ev.ratio = 0.5;
        bus.emit_progress(ev);
    }
    std::vector<ProgressEvent> drained2;
    const std::size_t taken2 = bus.poll_progress(1, &drained2, 1000000);
    check(taken2 <= config.progress_capacity, "F-22 不同任务涌入时队列仍有界");
    check(bus.cursor(1).dropped_progress > 0, "F-22 丢弃计数可见（dropped_progress > 0）");

    // 终态永不丢弃：并发提交 200 个，逐条比对 seq 集合
    for (TaskId tid = 1; tid <= 200; ++tid) {
        bus.emit_terminal(make_event(tid));
    }
    check(wait_until([&] { return sub.count() == 200; }), "F-22 200 条终态一条不少");
    const std::vector<TerminalEvent> got = sub.got();
    bool seq_ok = true;
    for (std::size_t i = 0; i < got.size(); ++i) {
        if (got[i].seq != i + 1) {
            seq_ok = false;
        }
    }
    check(seq_ok, "F-22 终态 seq 连续且与提交顺序一致");
    bus.stop();
}

// ------------------------------------------- F-43 慢订阅者降级但终态仍送达

void test_f43_slow_subscriber()
{
    RecordingDiagnosticsSink diag;
    ManualClock clock;
    EventBus::Config config;
    config.progress_capacity = 16;
    config.resync_threshold = 2; // 小阈值：让 lag 快速触发
    config.max_terminal_attempts = 2;
    EventBus bus(diag, clock, config);

    Recorder fast(1);
    Recorder slow(2, /*throw_budget=*/100000); // 终态也一直抛 → acked_seq 不动
    bus.register_subscriber(&fast);
    bus.register_subscriber(&slow);
    bus.start();

    constexpr int kTasks = 1000;
    for (int i = 0; i < kTasks; ++i) {
        ProgressEvent pv;
        pv.task_id = static_cast<TaskId>(i);
        pv.ratio = 0.1;
        bus.emit_progress(pv); // slow 从不 poll → 进度积压
        bus.emit_terminal(make_event(static_cast<TaskId>(i) + 1u));
    }

    check(wait_until([&] { return fast.count() == kTasks; }, 8000),
          "F-43 ③ 终态一条不少（逐条比对计数）");
    check(bus.cursor(2).dropped_progress > 0, "F-43 ① 慢订阅者 dropped_progress 可见");
    check(bus.cursor(2).needs_resync, "F-43 ② lag_seq 超阈值 → needs_resync");
    check(wait_until_pumping(
                  clock, [&] { return bus.pending_count() == 0; }, 8000),
          "F-43 ④ 进度积压不影响终态投递（pending 已清空）");
    check(diag.has("slow_subscriber") || diag.has("terminal_delivery_degraded"),
          "F-43 降级有诊断（不是静默丢）");

    const std::vector<TerminalEvent> got = fast.got();
    bool exact = got.size() == static_cast<std::size_t>(kTasks);
    for (std::size_t i = 0; exact && i < got.size(); ++i) {
        exact = got[i].seq == i + 1;
    }
    check(exact, "F-43 ③ 收到的 seq 集合与提交集合完全相同");
    bus.stop();
}

// ------------------------------------------------------- 去重表与游标语义

void test_dedup_and_cursor()
{
    RecordingDiagnosticsSink diag;
    ManualClock clock;
    EventBus bus(diag, clock);
    Recorder sub(9);
    bus.register_subscriber(&sub);

    check(bus.emit_terminal(make_event(3)), "去重：首次提交成功");
    check(!bus.emit_terminal(make_event(3)), "§9.5.1 同一 TaskId 二次提交被拒（终态唯一）");

    const auto pending = bus.pending_of(3);
    check(pending.has_value(), "去重表里有该任务");
    check(pending->unacked.count(9) == 1, "§9.5.1 unacked 是**逐订阅者集合**，不是布尔");
    check(pending->attempts == 0, "未投递前 attempts 为 0");

    check(bus.query_terminal_since(0).size() == 1, "query_terminal_since(0) 返回全部历史");
    check(bus.query_terminal_since(1).empty(), "query_terminal_since(seq) 只返回 seq 之后");

    // 中途注册的订阅者从注册点开始收（§9.5.2 交错 5）
    Recorder late(10);
    bus.register_subscriber(&late);
    check(bus.cursor(10).acked_seq == bus.next_seq(),
          "§9.5.2-5 中途注册者从注册点开始（历史自己 query_terminal_since 拉）");
    bus.emit_terminal(make_event(4));
    bus.start();
    check(wait_until([&] { return late.count() == 1; }), "§9.5.2-5 中途注册者能收到之后的终态");
    bus.stop();
}

// -------------------------------------------------------------- 退避表本身

void test_backoff_table()
{
    EventBus::Config config;
    config.backoff_base_ms = 200;
    config.backoff_cap_ms = 30000;

    const std::int64_t a1 = EventBus::backoff_ms(1, config);
    const std::int64_t a2 = EventBus::backoff_ms(2, config);
    const std::int64_t a3 = EventBus::backoff_ms(3, config);
    check(a1 == 200, "退避表：第 1 次 200 ms");
    check(a2 == 800, "退避表：第 2 次 800 ms（×4）");
    check(a3 == 3200, "退避表：第 3 次 3.2 s");
    check(a1 < a2 && a2 < a3, "F-42 ② 间隔严格递增");
    check(EventBus::backoff_ms(20, config) == 30000, "退避表：封顶 30 s");
    check(EventBus::backoff_ms(0, config) == 0, "退避表：第 0 次不等待");
}

} // namespace

int main()
{
    test_registration();
    test_f21_subscriber_throws();
    test_f42_retry_and_resync();
    test_f22_backpressure();
    test_f43_slow_subscriber();
    test_dedup_and_cursor();
    test_backoff_table();

    evidence.set_failures(failures);
    if (failures != 0) {
        std::printf("\n%d 处失败\n", failures);
        return 1;
    }
    std::printf("\n全部通过\n");
    return 0;
}
