// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 调度器（P5-S1-05，对应 P5 详细设计 §6.1 / §6.2 / §6.5 / §10.9 / §10.9.1）
//
// ## 单派发器，不是"每类一个循环"
//
// v2.0 的 `dispatch_loop(class)` 每类一个循环，于是"交互优先于批量"**从未实现**
// （注释与代码矛盾）。优先级与反饥饿只有在**同一个决策点**上才可能生效。
//
// ## 等待谓词与派发决策必须是同一个函数
//
// v2.1 的谓词写"存在非空队列且有槽"，决策写 `pick_class`，两者条件不一致就会出现
// "醒来但派发不了"——那是忙循环的变体。这里谓词直接调 `pick_class(...) != kNone`，
// **结构上不可能不一致**。
//
// ## `pick_class` 永不返回不可派发的类
//
// 不变式：`pick_class(...) != kNone ⇒ dispatchable(result)`。
// v2.1 在"交互队列非空但交互槽满、批量有空槽"时返回 `interactive`，然后 pop 一个
// 已满的类——这不是偶发，而是"交互并发 = 1、批量持续到达"这个**最常见**配置下的
// 必然结果（F-49 第 4 行组合）。
//
// ## S1 的执行器是**缝**，不是 M10
//
// 设计 §10.9 的派发路径是 M10 → M11 → stage → commit 四段。S1 没有 M10/M11
// （`Candidate`/`ResultAssembler` 归 S2），所以这里抽一个 `ITaskRunner`：
// **S2 会把 `ITaskRunner` 的实现换成 M10→M11**，而派发循环、优先级、反饥饿、
// 异常不终止（I-10）这四件事在 S1 就钉死。这不是"跳过 M11"——M11 的接线断言
// （F-18/F-19/F-20/F-55）在 S2 才到期，届时 runner 必须调它。
//
// ## 派发线程**不执行**任务（`concurrency` 必须是真旋钮）
//
// v1 让派发线程自己 `runner_.run()`，于是 `inflight_` 恒 ≤ 1，"槽满"这个形态
// 在运行期**不可达**——`concurrency[3] = {1,1,2}` 变成装饰品，而 F-49 的验收行
// 正是"全满时 CPU < 1%"。更糟的是它带来真实的优先级反转：一个跑着的批量任务
// 会把交互任务一起挡住，而 §6.2 给交互独立槽位就是为了不发生这件事。
//
// 所以派发线程只做决策与交接：`pick_class` → 出队 → 进该类 `ready_` 队列 →
// 唤醒该类工作线程。每类 `concurrency[cls]` 个工作线程负责执行。这样
// ①`inflight_` 真能达到 `concurrency`；②"全满"可达 → CPU 行可测；
// ③批量在跑不挡交互派发。工作线程本身仍只是 `ITaskRunner` 的调用者，
// 真正的 worker 池（M10）在 S2 替换它。

#pragma once

#include "dva/application/ProgressWatchdog.h"
#include "dva/application/Result.h"
#include "dva/application/TaskManager.h"
#include "dva/application/Types.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DiagnosticsSink.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace dva {
namespace application {

/// 执行器返回（S1 的缝）。`ok == true` 时 `result` 必须存在——
/// "成功但没有结果"正是 F-26 要防的形态，所以这里用 `optional` 强制调用方表态。
struct RunnerOutcome
{
    bool ok = false;
    std::string error_code; // 稳定码："engine_error" / "worker_crashed" / …
    std::string message;
    std::optional<AnalysisResult> result;
};

struct ITaskRunner
{
    virtual ~ITaskRunner() = default;
    /// **可以抛异常**：F-14 要求"执行器抛未捕获异常 → 队列继续前进"（I-10）。
    virtual RunnerOutcome run(const ExecutionTask &task) = 0;
};

/// 派发决策（§10.9.1 的六行表）。
enum class PickResult { kNone = 0, kInteractive = 1, kBatch = 2, kBackground = 3 };

const char *to_string(PickResult result) noexcept;

/// `pick_class` 的四个前置布尔量。**纯数据**，所以 6 种组合可以逐条穷举（F-49）。
struct DispatchState
{
    bool queued_interactive = false;
    bool queued_batch = false;
    bool queued_background = false;
    bool slot_interactive = false;
    bool slot_batch = false;
    bool slot_background = false;
    std::uint32_t interactive_streak = 0;

    bool dispatchable_interactive() const { return queued_interactive && slot_interactive; }
    bool dispatchable_batch() const { return queued_batch && slot_batch; }
    bool dispatchable_background() const { return queued_background && slot_background; }
};

/// 纯函数：前置条件 → 唯一结果（§10.9.1 表）。
/// `k_starve` = 连续多少次交互派发后必须让一次批量（§6.5 的 `K_STARVE = 8`）。
PickResult pick_class(const DispatchState &state, std::uint32_t k_starve = 8);

class Scheduler
{
public:
    struct Config
    {
        /// 队列容量（§6.2 的初始值）。**容量存在且有满时策略**这件事不可待定：
        /// 没有容量就是无界队列，首启回补会直接吃光内存。
        std::size_t capacity[3] = { 32, 256, 64 }; // 交互 / 批量 / 后台
        /// 每类并发槽位 = 该类工作线程数。**必须 ≥ 1**：0 会让该类永远派发不出去
        /// （`pick_class` 永远返回 `kNone`），表现为"任务永远 Queued"。构造期抛
        /// `std::invalid_argument`——装配期的配置错误要在启动时炸，不能等运行期。
        std::uint32_t concurrency[3] = { 1, 1, 2 };
        std::uint32_t k_starve = 8;
    };

    struct EnqueueResult
    {
        bool ok = false;
        std::string code; // "ok" | "queue_full"
        std::size_t depth = 0; // 当前水位（F-15 要求"带水位"）
        std::size_t capacity = 0;
    };

    /// 两个重载而不是 `Config config = Config{}`：`Config` 带 NSDMI，GCC 9.3 不接受
    /// 在类内默认实参里构造它（`default member initializer ... required before the end
    /// of its enclosing class`），MSVC 放行。麒麟是目标平台，必须写成可移植形式。
    Scheduler(TaskManager &tasks, IClock &clock, ITaskRunner &runner, IDiagnosticsSink *diag);
    Scheduler(TaskManager &tasks, IClock &clock, ITaskRunner &runner, IDiagnosticsSink *diag,
              const Config &config);
    ~Scheduler();

    Scheduler(const Scheduler &) = delete;
    Scheduler &operator=(const Scheduler &) = delete;

    void start();
    /// 停派发器**并**等工作线程退出。**关闭流程不要用它**：不可取消任务正在跑时
    /// 它会一直等到任务返回，第 5 步的期限与第 6 步的阻塞登记根本没机会生效。
    void stop();

    /// 只停派发器（§7.5 第 2 步"停生产者"）。工作线程继续把已交接的任务跑完——
    /// 那正是"不可取消任务仍在跑 → 进 `kBlocked` 等它终局"这条路径的前提。
    /// 幂等；`stop()` 会顺带完成这件事。
    void stop_dispatch();

    /// 接前进性看门狗（I-10 / F-24）。**必须在 `start()` 之前调**。
    ///
    /// 调度器负责 `watch()`（`tasks_.start()` 成功那一刻）与 `forget()`（终局），
    /// 因为这两件事它本来就掌握；`beat()` **不由它调**——心跳来自真实进展，
    /// 只有执行器（S2 的 M10/M11，接 `progress()` 回调）知道进展何时发生。
    /// 若 S1 的执行器从不 beat，那么"超过阈值没有进展"就是**事实**，不是误报。
    void attach_watchdog(ProgressWatchdog *dog);

    bool running() const;

    /// 入队。**满时不阻塞调用方**（F-15）：立即返回 `queue_full` + 水位。
    /// 关闭中返回 `shutting_down`——否则任务进了一个再也没人取的队列，
    /// 表现为"永远 Queued"，比显式拒绝难查得多。
    ///
    /// **它同时完成 `Created --kEnqueue--> Queued` 的状态转移**（§10.5 后置条件
    /// "成功时任务处于 Queued"）。调用方**不要**先自己调 `TaskManager::enqueue`：
    /// 那会让这里拿到 `Queued` 状态、转移非法，返回 `illegal_state`。
    /// 转移与入队在 `mu_` 内一次完成，所以不存在"已 Queued 但不在队列里"的窗口。
    EnqueueResult enqueue(TaskId tid, TaskClass cls);

    // ---- 观测（Q-11 与 F-49 ③ 的断言对象） ------------------------------
    std::size_t depth(TaskClass cls) const;
    std::uint32_t inflight(TaskClass cls) const;
    std::uint64_t dispatched(TaskClass cls) const;
    std::uint64_t dispatched_total() const;
    std::uint64_t rejected_queue_full() const;
    std::uint32_t interactive_streak() const;
    /// 队列全空且在途为零。测试用它等"派发完"而不用 sleep。
    bool idle() const;

private:
    void dispatch_loop();
    void worker_loop(std::size_t idx);
    void execute(TaskId tid, TaskClass cls);
    DispatchState state_locked() const;
    static std::size_t index_of(TaskClass cls);
    void record_streak_locked(TaskClass cls);

    TaskManager &tasks_;
    IClock &clock_;
    ITaskRunner &runner_;
    IDiagnosticsSink *diag_ = nullptr;
    ProgressWatchdog *watchdog_ = nullptr;
    Config config_;

    mutable std::mutex mu_;
    std::condition_variable cv_; // 派发线程等"有活可派"
    std::condition_variable cv_work_; // 工作线程等"有活可执行"
    std::thread dispatcher_;
    std::vector<std::thread> workers_; // 每类 `concurrency[cls]` 个，顺序按类
    bool started_ = false;
    bool shutting_down_ = false;
    /// 只停派发、不停工作线程（关闭流程的第 2 步）。与 `shutting_down_` 分开是
    /// 刻意的：合成一个标志就没有"停生产但让在途跑完"这个中间态。
    bool dispatch_stopped_ = false;

    std::deque<TaskId> queues_[3]; // 待派发
    std::deque<TaskId> ready_[3]; // 已派发、等工作线程取
    std::uint32_t inflight_[3] = { 0, 0, 0 }; // 已交接未完成（含 ready_ 里排队的）
    std::uint64_t dispatched_[3] = { 0, 0, 0 };
    std::uint64_t rejected_full_ = 0;
    std::uint32_t interactive_streak_ = 0;
};

} // namespace application
} // namespace dva
