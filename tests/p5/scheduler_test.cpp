// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 调度器（P5-S1-05，对应 P5 详细设计 §6.1 / §6.2 / §6.5 / §10.9 / §10.9.1）
// F-49 / F-15 / F-14 / F-34
//
// 这组用例分三层，各有各的判据：
//   1. **纯函数层**：`pick_class` 的六行表 + 不变式
//      `pick != kNone ⇒ dispatchable(pick)`，在 64 种布尔组合 × 4 个 streak 上穷举。
//      这是唯一能覆盖"槽满"形态的地方，所以必须穷举而不是挑几个好写的。
//   2. **集成层**：真线程下的优先级（批量在跑不挡交互）、反饥饿、异常不终止、
//      队列满带水位、关闭后入队被拒。
//   3. **CPU 层**：全满（三类队列非空 + 三类槽位都占满）时进程 CPU < 1%。
//
// 第 3 层是**这次重构的直接理由**：v1 让派发线程自己执行 `runner_.run()`，于是
// `inflight_` 恒 ≤ 1，"槽满"在运行期不可达——那条验收行根本无从测起，写个
// "队列空时 CPU 低"的替代断言就是假绿。改成"单派发器 + 每类工作线程"之后，
// 全满可达，判据才成立。
//
// DVA_MUTATION（改回哪一行会红）：
//   * 把 `pick_class` 里 `if (can_b) return kBatch` 改回 `return kInteractive`
//     （v2.1 的写法）→ "F-49 第 4 行"与"不变式（64 组合）"一起变红；
//   * 把 `record_streak_locked` 的自增条件从 `dispatchable_batch()` 改成 `true`
//     → "反饥饿：批量不可派发时 streak 不推进"变红；
//   * 把 `dispatch_loop` 的 `cv_.wait` 换成忙循环 → "F-49 全满 CPU < 1%"变红；
//   * 让派发线程自己执行任务（v1 的形态）→ "批量在跑不挡交互"变红（优先级反转）。

#include "dva/application/EventBus.h"
#include "dva/application/Result.h"
#include "dva/application/Scheduler.h"
#include "dva/application/TaskManager.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DiagnosticsSink.h"
#include "dva/application/ports/ResultStore.h"
#include "dva/application/ports/ThreadProbe.h"

#include "evidence.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#else
#  include <time.h>
#endif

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

constexpr std::uint64_t kMiB = 1024ull * 1024ull;
constexpr std::uint64_t kGiB = 1024ull * kMiB;

/// 进程 CPU 时间（毫秒）。**必须是真的 CPU 而不是墙上时间**：
/// MSVC 的 `std::clock()` 返回的是墙上时间，用它测"有没有忙等"会恒等于 100%。
/// 两个平台各有自己的接口，所以这里分叉——用例不受 §16.1 第 5 条约束（那条约束
/// 的是 `src/application` 不得为测试开洞），但**测量手段必须真的能红**。
double process_cpu_ms()
{
#if defined(_WIN32)
    FILETIME creation{}, exit_time{}, kernel{}, user{};
    if (GetProcessTimes(GetCurrentProcess(), &creation, &exit_time, &kernel, &user) == 0) {
        return -1.0;
    }
    ULARGE_INTEGER k{};
    ULARGE_INTEGER u{};
    k.LowPart = kernel.dwLowDateTime;
    k.HighPart = kernel.dwHighDateTime;
    u.LowPart = user.dwLowDateTime;
    u.HighPart = user.dwHighDateTime;
    return static_cast<double>(k.QuadPart + u.QuadPart) / 10000.0; // 100ns → ms
#else
    timespec ts{};
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0) {
        return -1.0;
    }
    return static_cast<double>(ts.tv_sec) * 1000.0 + static_cast<double>(ts.tv_nsec) / 1e6;
#endif
}

AnalysisRequest make_request(const char *op = "spectrum.bode")
{
    AnalysisRequest request;
    request.request_id = 1;
    request.operator_id = op;
    request.parameters["fs"] = dva::domain::ParamValue::make_f64(25600.0);
    return request;
}

AnalysisResult make_result(TaskId tid, std::size_t n)
{
    AnalysisResult result;
    result.result_id = tid;
    result.task_id = tid;
    OutputDesc out;
    out.output_id = "out";
    out.dims = { n };
    out.unit = "g";
    out.data.assign(n, 1.0);
    result.outputs.push_back(std::move(out));
    return result;
}

template <typename Pred>
bool wait_until(Pred pred, int timeout_ms = 5000)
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

/// 可编程执行器：记录派发顺序、可让指定任务阻塞、可抛异常、可"成功但无结果"。
/// 一个类覆盖 F-14 / F-26 / F-34 / 优先级反转四个场景，省得每个用例一套假执行器。
class ProgrammableRunner : public ITaskRunner
{
public:
    /// 任务开始执行时的回调。**执行顺序不等于派发顺序**（多工作线程会竞争），
    /// 所以"派发顺序"这类断言只能靠在执行起点读调度器的计数器，不能靠记录顺序。
    std::function<void(const ExecutionTask &)> on_start_;

    RunnerOutcome run(const ExecutionTask &task) override
    {
        if (on_start_) {
            on_start_(task);
        }
        {
            std::unique_lock<std::mutex> lock(mu_);
            cv_.wait(lock, [&] { return !blocked_.count(task.tid) || release_; });
        }
        if (throw_on_ != 0 && task.tid == throw_on_) {
            throw std::runtime_error("runner boom");
        }
        if (fail_on_ != 0 && task.tid == fail_on_) {
            return RunnerOutcome{ false, "engine_error", "engine said no", std::nullopt };
        }
        if (no_result_on_ != 0 && task.tid == no_result_on_) {
            return RunnerOutcome{ true, "", "", std::nullopt };
        }
        return RunnerOutcome{ true, "", "", make_result(task.tid, 4) };
    }

    void block(TaskId tid)
    {
        std::lock_guard<std::mutex> lock(mu_);
        blocked_.insert(tid);
    }
    void release_all()
    {
        {
            std::lock_guard<std::mutex> lock(mu_);
            release_ = true;
        }
        cv_.notify_all();
    }
    void set_throw_on(TaskId tid) { throw_on_ = tid; }
    void set_fail_on(TaskId tid) { fail_on_ = tid; }
    void set_no_result_on(TaskId tid) { no_result_on_ = tid; }

private:
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::set<TaskId> blocked_;
    bool release_ = false;
    TaskId throw_on_ = 0;
    TaskId fail_on_ = 0;
    TaskId no_result_on_ = 0;
};

/// 一个装配好的最小世界。账本 / 时钟 / store / 总线 / 任务管理 / 调度器。
struct Fixture
{
    ResourceLedger ledger{ kGiB };
    ManualClock clock;
    InMemoryResultStore store;
    RecordingDiagnosticsSink diag;
    EventBus bus{ diag, clock };
    TaskManager tm{ ledger, clock, store, &bus, &diag };
    ProgrammableRunner runner;
    Scheduler sched{ tm, clock, runner, &diag, Scheduler::Config{} };

    /// 建任务。**不在这里推 `Queued`**：`Created --kEnqueue--> Queued` 由
    /// `Scheduler::enqueue` 与入队一起完成（§10.5 后置条件）。若这里先转移，
    /// 调度器会拿到 `Queued` 状态、转移非法、任务进不了队列——
    /// 而所有"任务没被派发"的断言都只会看起来像"调度器不工作"。
    TaskId queued(TaskClass cls) { return tm.create(make_request(), cls, std::nullopt, 1000); }
};

// ------------------------------------------------- 纯函数层：六行表与不变式

const char *state_name(const DispatchState &s)
{
    static thread_local char buf[160];
    std::snprintf(buf, sizeof(buf), "q(i=%d b=%d g=%d) slot(i=%d b=%d g=%d) streak=%u",
                  s.queued_interactive, s.queued_batch, s.queued_background, s.slot_interactive,
                  s.slot_batch, s.slot_background, s.interactive_streak);
    return buf;
}

bool dispatchable(const DispatchState &s, PickResult p)
{
    switch (p) {
    case PickResult::kInteractive:
        return s.dispatchable_interactive();
    case PickResult::kBatch:
        return s.dispatchable_batch();
    case PickResult::kBackground:
        return s.dispatchable_background();
    case PickResult::kNone:
        return false;
    }
    return false;
}

void test_pick_class_table()
{
    const std::uint32_t k = 8;

    { // 只有交互
        DispatchState s;
        s.queued_interactive = true;
        s.slot_interactive = true;
        check(pick_class(s, k) == PickResult::kInteractive, "F-49 行2 只有交互 → interactive");
    }
    { // 只有批量
        DispatchState s;
        s.queued_batch = true;
        s.slot_batch = true;
        check(pick_class(s, k) == PickResult::kBatch, "F-49 行3 只有批量 → batch");
    }
    { // 只有后台
        DispatchState s;
        s.queued_background = true;
        s.slot_background = true;
        check(pick_class(s, k) == PickResult::kBackground, "F-49 行5 只有后台 → background");
    }
    { // 交互与批量都可派发，未饿死
        DispatchState s;
        s.queued_interactive = true;
        s.slot_interactive = true;
        s.queued_batch = true;
        s.slot_batch = true;
        s.interactive_streak = 7;
        check(pick_class(s, k) == PickResult::kInteractive, "F-49 行1 交互优先（未达 k_starve）");
    }
    { // 交互与批量都可派发，已饿死
        DispatchState s;
        s.queued_interactive = true;
        s.slot_interactive = true;
        s.queued_batch = true;
        s.slot_batch = true;
        s.interactive_streak = 8;
        check(pick_class(s, k) == PickResult::kBatch, "F-49 行1' streak 达 k_starve → 让给 batch");
    }
    { // ★ F-49 第 4 行：交互**队列非空但槽满**、批量有空槽
        DispatchState s;
        s.queued_interactive = true;
        s.slot_interactive = false;
        s.queued_batch = true;
        s.slot_batch = true;
        check(pick_class(s, k) == PickResult::kBatch,
              "F-49 行4 交互队列非空但槽满 → batch（不是 interactive）");
    }
    { // 三类都可派发 → 交互
        DispatchState s;
        s.queued_interactive = true;
        s.slot_interactive = true;
        s.queued_batch = true;
        s.slot_batch = true;
        s.queued_background = true;
        s.slot_background = true;
        check(pick_class(s, k) == PickResult::kInteractive, "F-49 三类齐备 → interactive 最高");
    }
    { // 批量与后台都可派发 → 批量
        DispatchState s;
        s.queued_batch = true;
        s.slot_batch = true;
        s.queued_background = true;
        s.slot_background = true;
        check(pick_class(s, k) == PickResult::kBatch, "F-49 批量优先于后台");
    }
    { // 全空
        DispatchState s;
        check(pick_class(s, k) == PickResult::kNone, "F-49 行6 全空 → kNone（线程真睡下）");
    }
}

void test_pick_class_invariant()
{
    // 不变式：`pick != kNone ⇒ dispatchable(pick)`。**穷举** 2^6 布尔组合 × 4 个 streak，
    // 因为"槽满"这类形态在集成层难以稳定构造，只能在这里穷尽。
    bool ok = true;
    const std::uint32_t streaks[] = { 0, 1, 7, 8 };
    for (unsigned bits = 0; bits < 64 && ok; ++bits) {
        for (std::uint32_t streak : streaks) {
            DispatchState s;
            s.queued_interactive = (bits & 1u) != 0;
            s.queued_batch = (bits & 2u) != 0;
            s.queued_background = (bits & 4u) != 0;
            s.slot_interactive = (bits & 8u) != 0;
            s.slot_batch = (bits & 16u) != 0;
            s.slot_background = (bits & 32u) != 0;
            s.interactive_streak = streak;
            const PickResult p = pick_class(s, 8);
            if (p != PickResult::kNone && !dispatchable(s, p)) {
                std::printf("  不变式被破：%s → %s\n", state_name(s), to_string(p));
                ok = false;
                break;
            }
            // 反向：三类都不可派发时必须 kNone，否则"醒来但派发不出去"就是忙循环。
            const bool any = s.dispatchable_interactive() || s.dispatchable_batch()
                    || s.dispatchable_background();
            if (!any && p != PickResult::kNone) {
                std::printf("  该睡不睡：%s → %s\n", state_name(s), to_string(p));
                ok = false;
                break;
            }
        }
    }
    check(ok, "F-49 不变式：64 组合 × 4 streak 上 pick != kNone ⇒ dispatchable");
}

// ------------------------------------------------------ F-15 队列满带水位

void test_f15_queue_full()
{
    Fixture f;
    Scheduler::Config config;
    config.capacity[1] = 2; // 批量队列容量 2
    Scheduler sched(f.tm, f.clock, f.runner, &f.diag, config);

    const TaskId a = f.queued(TaskClass::kBatch);
    const TaskId b = f.queued(TaskClass::kBatch);
    const TaskId c = f.queued(TaskClass::kBatch);

    const auto r1 = sched.enqueue(a, TaskClass::kBatch);
    const auto r2 = sched.enqueue(b, TaskClass::kBatch);
    check(r1.ok && r2.ok && r1.code == "ok", "F-15 未满时入队成功");

    // 满时**立即**返回，不阻塞调用方：用一个宽的墙上时间上限证明"没有等待"。
    const auto t0 = std::chrono::steady_clock::now();
    const auto r3 = sched.enqueue(c, TaskClass::kBatch);
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0)
                                .count();
    check(!r3.ok && r3.code == "queue_full", "F-15 满时返回 queue_full（不是静默丢）");
    check(r3.depth == 2 && r3.capacity == 2, "F-15 拒绝时带水位（depth == capacity == 2）");
    check(r2.depth == 2, "F-15 每次入队都回报当前水位");
    check(waited < 50, "F-15 满时不阻塞调用方（< 50 ms 返回）");
    check(sched.rejected_queue_full() == 1, "F-15 拒绝计数可见");
    check(sched.depth(TaskClass::kBatch) == 2, "F-15 被拒的任务没有进队");
}

// --------------------------------------------- 优先级：批量在跑不挡交互

void test_batch_does_not_block_interactive()
{
    Fixture f;
    Scheduler::Config config;
    config.concurrency[0] = 1;
    config.concurrency[1] = 1;
    Scheduler sched(f.tm, f.clock, f.runner, &f.diag, config);
    sched.start();

    const TaskId batch = f.queued(TaskClass::kBatch);
    f.runner.block(batch); // 批量任务卡住不返回
    sched.enqueue(batch, TaskClass::kBatch);
    check(wait_until([&] { return sched.inflight(TaskClass::kBatch) == 1; }),
          "批量任务已占住自己的槽位");

    // 交互任务必须能在这期间被派发并完成。v1（派发线程自己执行）在这里会卡死：
    // 派发线程正卡在 batch 的 `run()` 里，交互任务连派发都轮不到。
    const TaskId inter = f.queued(TaskClass::kInteractive);
    sched.enqueue(inter, TaskClass::kInteractive);
    const bool done = wait_until([&] {
        const auto v = f.tm.view(inter);
        return v.has_value() && v->state == TaskState::kSucceeded;
    });
    check(done, "批量在跑时交互任务照常派发并完成（无优先级反转）");
    check(sched.inflight(TaskClass::kBatch) == 1, "此时批量仍在跑（不是靠结束才腾出的槽）");

    f.runner.release_all();
    check(wait_until([&] { return sched.idle(); }), "释放后调度器回到空闲");
    sched.stop();
}

// --------------------------------------------------- 反饥饿 streak 语义

void test_streak_anti_starvation()
{
    Fixture f;
    Scheduler::Config config;
    config.concurrency[0] = 8; // 交互槽足够宽，让"交互槽满"不成为干扰
    config.concurrency[1] = 1;
    config.k_starve = 2;
    Scheduler sched(f.tm, f.clock, f.runner, &f.diag, config);

    std::vector<TaskId> inter;
    for (int i = 0; i < 8; ++i) {
        inter.push_back(f.queued(TaskClass::kInteractive));
    }
    const TaskId batch = f.queued(TaskClass::kBatch);

    // 批量任务**开始执行**的那一刻，交互已经被派发了几条？这是"派发顺序"的
    // 唯一可靠观测点：记录执行顺序没用，8 个交互工作线程会把它打乱。
    std::atomic<int> inter_at_batch{ -1 };
    f.runner.on_start_ = [&](const ExecutionTask &t) {
        if (t.tid == batch) {
            inter_at_batch.store(static_cast<int>(sched.dispatched(TaskClass::kInteractive)));
        }
    };

    sched.start();

    for (TaskId tid : inter) {
        sched.enqueue(tid, TaskClass::kInteractive);
    }
    sched.enqueue(batch, TaskClass::kBatch);

    check(wait_until([&] { return sched.dispatched(TaskClass::kBatch) == 1; }),
          "F-49 反饥饿：批量在 k_starve 次交互之后被派发（不是永远饿着）");

    // 反饥饿的机器判据：批量**开始执行时**，已派发的交互数必须 >= k_starve。
    // 反向变异（streak 恒为 0 → 永远优先交互）会让批量一直派发不出去，
    // 上一条断言先红；反向变异（批量永远优先）会让这个计数为 0，这条红。
    //
    // ★ 先等它**真的开跑**再读：`dispatched()` 在派发那一刻自增，而 `on_start_`
    //   在工作线程里才触发，两者之间有窗口。第一版直接读，于是 40 次里有 5 次读到
    //   哨兵值 -1（"批量已派发但还没开始执行"），红得像实现有问题，其实是用例
    //   抢跑了。这与 F-11 的教训同型：**等条件，不要等时间，也不要假设顺序**。
    check(wait_until([&] { return inter_at_batch.load() >= 0; }), "批量任务已开始执行");
    char msg[160];
    std::snprintf(msg, sizeof(msg),
                  "F-49 批量让位发生在 k_starve 次交互派发之后（批量开跑时已派发交互 %d 条）",
                  inter_at_batch.load());
    check(inter_at_batch.load() >= 2, msg);

    f.runner.release_all();
    check(wait_until([&] { return sched.idle(); }), "全部派发完毕");
    check(sched.interactive_streak() == 0, "F-49 批量派发后 streak 归零");
    sched.stop();
}

void test_streak_not_incremented_when_batch_not_dispatchable()
{
    Fixture f;
    Scheduler::Config config;
    config.concurrency[0] = 8;
    config.concurrency[1] = 1;
    config.k_starve = 2;
    Scheduler sched(f.tm, f.clock, f.runner, &f.diag, config);
    sched.start();

    // 先让一个批量任务占住批量槽 → 批量从此不可派发
    const TaskId blocker = f.queued(TaskClass::kBatch);
    f.runner.block(blocker);
    sched.enqueue(blocker, TaskClass::kBatch);
    check(wait_until([&] { return sched.inflight(TaskClass::kBatch) == 1; }), "批量槽被占");

    std::vector<TaskId> inter;
    for (int i = 0; i < 6; ++i) {
        inter.push_back(f.queued(TaskClass::kInteractive));
    }
    for (TaskId tid : inter) {
        sched.enqueue(tid, TaskClass::kInteractive);
    }
    check(wait_until([&] { return sched.dispatched(TaskClass::kInteractive) == 6; }),
          "6 个交互任务全部派发");
    // §10.9.1 规则 2：streak **只在批量可派发时**自增。写反会让反饥饿变成
    // "批量永远优先"——批量一旦长期占槽，交互就再也拿不到派发机会。
    check(sched.interactive_streak() == 0, "F-49 批量不可派发时 streak 不推进");

    f.runner.release_all();
    check(wait_until([&] { return sched.idle(); }), "释放后空闲");
    sched.stop();
}

// ------------------------------------------------------- F-49 全满 CPU < 1%

void test_f49_idle_cpu_when_saturated()
{
    Fixture f;
    Scheduler::Config config;
    config.concurrency[0] = 1;
    config.concurrency[1] = 1;
    config.concurrency[2] = 1;
    config.capacity[0] = 8;
    config.capacity[1] = 8;
    config.capacity[2] = 8;
    Scheduler sched(f.tm, f.clock, f.runner, &f.diag, config);
    sched.start();

    // 每类各派一个"卡住"的任务占满槽位，再各排两个在队列里 → 全满。
    const TaskId i1 = f.queued(TaskClass::kInteractive);
    const TaskId b1 = f.queued(TaskClass::kBatch);
    const TaskId g1 = f.queued(TaskClass::kBackground);
    f.runner.block(i1);
    f.runner.block(b1);
    f.runner.block(g1);
    sched.enqueue(i1, TaskClass::kInteractive);
    sched.enqueue(b1, TaskClass::kBatch);
    sched.enqueue(g1, TaskClass::kBackground);

    const bool saturated = wait_until([&] {
        return sched.inflight(TaskClass::kInteractive) == 1
                && sched.inflight(TaskClass::kBatch) == 1
                && sched.inflight(TaskClass::kBackground) == 1;
    });
    check(saturated, "F-49 三类槽位都被占满（这次真的可达）");

    for (int k = 0; k < 2; ++k) {
        sched.enqueue(f.queued(TaskClass::kInteractive), TaskClass::kInteractive);
        sched.enqueue(f.queued(TaskClass::kBatch), TaskClass::kBatch);
        sched.enqueue(f.queued(TaskClass::kBackground), TaskClass::kBackground);
    }
    check(sched.depth(TaskClass::kInteractive) == 2 && sched.depth(TaskClass::kBatch) == 2
                  && sched.depth(TaskClass::kBackground) == 2,
          "F-49 三类队列都非空（满 + 有活）");

    const double cpu0 = process_cpu_ms();
    check(cpu0 >= 0.0, "CPU 计时可用（测不出来就不许判绿）");
    const auto wall0 = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    const double cpu1 = process_cpu_ms();
    const auto wall_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - wall0)
                                 .count();

    const double pct = (cpu1 - cpu0) / static_cast<double>(wall_ms) * 100.0;
    if (pct >= 1.0) {
        std::printf("  CPU %.3f%%（%.1f ms / %lld ms）\n", pct, cpu1 - cpu0,
                    static_cast<long long>(wall_ms));
    }
    check(pct < 1.0, "F-49 全满时 CPU < 1%（谓词与决策同一函数，醒不来就真睡下）");

    f.runner.release_all();
    check(wait_until([&] { return sched.idle(); }, 8000), "释放后全部完成");
    check(sched.dispatched_total() == 9, "F-49 全满期间没有丢任务（3 + 6 全部派发）");
    sched.stop();
}

// -------------------------------------------- 执行器异常 / 失败 / 无结果

void test_executor_faults_do_not_stop_the_loop()
{
    Fixture f;
    Scheduler sched(f.tm, f.clock, f.runner, &f.diag, Scheduler::Config{});
    sched.start();

    const TaskId throws = f.queued(TaskClass::kBatch);
    const TaskId fails = f.queued(TaskClass::kBatch);
    const TaskId no_result = f.queued(TaskClass::kBatch);
    const TaskId good = f.queued(TaskClass::kBatch);

    f.runner.set_throw_on(throws);
    f.runner.set_fail_on(fails);
    f.runner.set_no_result_on(no_result);

    sched.enqueue(throws, TaskClass::kBatch);
    sched.enqueue(fails, TaskClass::kBatch);
    sched.enqueue(no_result, TaskClass::kBatch);
    sched.enqueue(good, TaskClass::kBatch);

    check(wait_until([&] { return sched.idle(); }), "F-14 四次派发全部走完（循环没被打断）");

    const auto s_throws = f.tm.view(throws);
    const auto s_fails = f.tm.view(fails);
    const auto s_nores = f.tm.view(no_result);
    const auto s_good = f.tm.view(good);
    check(s_throws.has_value() && s_throws->state == TaskState::kFailed
                  && s_throws->error_code == "internal_error",
          "F-14 执行器抛异常 → Failed/internal_error（不是永远 Running）");
    check(f.diag.has("executor_threw"), "F-14 抛异常有诊断（不是静默吞）");
    check(f.diag.has_error("executor_threw"), "F-14 该诊断是 error 级（I-10 要求可见）");
    check(s_fails.has_value() && s_fails->state == TaskState::kFailed
                  && s_fails->error_code == "engine_error",
          "F-34 执行器返回失败 → Failed 且**保留稳定错误码**");
    check(s_nores.has_value() && s_nores->state == TaskState::kFailed
                  && s_nores->error_code == "no_result",
          "F-26 成功但没有结果 → Failed/no_result（不发布半套）");
    check(s_good.has_value() && s_good->state == TaskState::kSucceeded && s_good->result_id,
          "正常任务照常 Succeeded 并拿到 result_id");
    sched.stop();
}

// ------------------------------------------------------- 装配期配置校验

void test_config_validation()
{
    Fixture f;
    bool threw = false;
    Scheduler::Config bad;
    bad.concurrency[0] = 0;
    try {
        Scheduler s(f.tm, f.clock, f.runner, &f.diag, bad);
    } catch (const std::invalid_argument &) {
        threw = true;
    }
    check(threw, "concurrency == 0 在构造期抛（否则该类永远派发不出去）");

    threw = false;
    Scheduler::Config bad2;
    bad2.capacity[1] = 0;
    try {
        Scheduler s(f.tm, f.clock, f.runner, &f.diag, bad2);
    } catch (const std::invalid_argument &) {
        threw = true;
    }
    check(threw, "capacity == 0 在构造期抛");

    threw = false;
    Scheduler::Config bad3;
    bad3.k_starve = 0;
    try {
        Scheduler s(f.tm, f.clock, f.runner, &f.diag, bad3);
    } catch (const std::invalid_argument &) {
        threw = true;
    }
    check(threw, "k_starve == 0 在构造期抛");
}

// --------------------------------------------- N-01 编排层不占 UI 线程

void test_n01_orchestration_off_ui_thread()
{
    Fixture f;
    // 主线程 = UI 线程。旧系统正是在 `CellClick` 里同步解析 `.dxd`（N-01 的原型）。
    RecordingThreadProbe probe(RecordingThreadProbe::current_thread_id());
    f.runner.on_start_ = [&](const ExecutionTask &) {
        // 每次"跨插件调用"前记一笔，判据是**调用线程**而不是"代码看起来在后台"。
        probe.on_cross_plugin_call("engine.invoke:spectrum.bode");
    };

    Scheduler sched(f.tm, f.clock, f.runner, &f.diag, Scheduler::Config{});
    sched.start();

    std::vector<TaskId> tasks;
    for (int i = 0; i < 5; ++i) {
        const TaskId tid = f.queued(TaskClass::kBatch);
        tasks.push_back(tid);
        sched.enqueue(tid, TaskClass::kBatch);
    }
    check(wait_until([&] { return sched.idle(); }), "N-01 五个任务全部派发完毕");

    check(probe.calls().size() == 5, "N-01 每次执行都记了一笔（不是只记第一次）");
    check(probe.violation_count() == 0, "N-01 没有一次调用落在 UI 线程上");
    check(probe.all_calls_off_ui_thread(), "N-01 编排层的跨插件调用全部离开 UI 线程");

    // ★ 反向证明：这个探针不是恒真。在 UI 线程上直接调一次必须被判红——
    //   否则"all_calls_off_ui_thread() == true"只说明"没测到"，不说明"没违规"。
    probe.on_cross_plugin_call("engine.invoke:decomp.emd.all");
    check(!probe.all_calls_off_ui_thread(), "N-01 探针能识别 UI 线程调用（断言不是空转）");
    check(probe.violation_count() == 1, "N-01 违规计数可见（可定位到具体调用）");

    sched.stop();
}

// ------------------------------------------------- 关闭后入队被拒

void test_enqueue_after_stop_rejected()
{
    Fixture f;
    Scheduler sched(f.tm, f.clock, f.runner, &f.diag, Scheduler::Config{});
    sched.start();
    sched.stop();

    const TaskId tid = f.queued(TaskClass::kBatch);
    const auto r = sched.enqueue(tid, TaskClass::kBatch);
    check(!r.ok && r.code == "shutting_down",
          "关闭后入队被显式拒绝（否则任务永远 Queued，比拒绝难查得多）");
}

} // namespace

int main()
{
    test_pick_class_table();
    test_pick_class_invariant();
    test_f15_queue_full();
    test_batch_does_not_block_interactive();
    test_streak_anti_starvation();
    test_streak_not_incremented_when_batch_not_dispatchable();
    test_f49_idle_cpu_when_saturated();
    test_executor_faults_do_not_stop_the_loop();
    test_config_validation();
    test_n01_orchestration_off_ui_thread();
    test_enqueue_after_stop_rejected();

    evidence.set_failures(failures);
    if (failures != 0) {
        std::printf("\n%d 处失败\n", failures);
        return 1;
    }
    std::printf("\n全部通过\n");
    return 0;
}
