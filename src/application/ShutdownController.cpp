// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 关闭控制器实现（P5-S1-07，§7.5 九步 / §10.13）

#include "dva/application/ShutdownController.h"

#include <chrono>
#include <thread>

namespace dva {
namespace application {
namespace {

/// 相位推进：**所有**相位变化都过 `can_transition`，非法转移一律不动并记诊断。
/// 把"改相位"收成一个函数，是为了让 `kBlocked → kReadyToExit` 这条被明令禁止的边
/// 在代码里**没有**出现的语法形式——想写也写不出来。
bool advance(ShutdownPhase &phase, ShutdownPhase to, IDiagnosticsSink *diag)
{
    if (phase == to) {
        return true; // T3：kDraining → kDraining 是合法自环
    }
    if (!can_transition(phase, to)) {
        if (diag != nullptr) {
            diag->note("shutdown", "illegal_phase_transition",
                       (std::string(to_string(phase)) + "->" + to_string(to)).c_str(), -1,
                       DiagLevel::kError);
        }
        return false;
    }
    phase = to;
    return true;
}

} // namespace

ShutdownController::ShutdownController(TaskManager &tasks, IClock &clock, Scheduler *scheduler,
                                       EventBus *bus, IRetentionProbe *retention,
                                       IDiagnosticsSink *diag)
    : ShutdownController(tasks, clock, Config{}, scheduler, bus, retention, diag)
{
}

ShutdownController::ShutdownController(TaskManager &tasks, IClock &clock, const Config &config,
                                       Scheduler *scheduler, EventBus *bus,
                                       IRetentionProbe *retention, IDiagnosticsSink *diag)
    : tasks_(tasks),
      clock_(clock),
      config_(config),
      scheduler_(scheduler),
      bus_(bus),
      retention_(retention),
      diag_(diag)
{
}

void ShutdownController::request()
{
    std::lock_guard<std::mutex> lock(mu_);
    accepting_ = false; // 第 1 步：关闭接纳门
    if (started_ms_ == 0) {
        started_ms_ = clock_.monotonic_ms();
    }
}

ShutdownController::SubmitGate ShutdownController::gate() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return SubmitGate{ accepting_, accepting_ ? "ok" : "shutting_down" };
}

ShutdownPhase ShutdownController::phase() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return phase_;
}

bool ShutdownController::any_running() const
{
    return !tasks_.in_state(TaskState::kRunning).empty()
            || !tasks_.in_state(TaskState::kCancelRequested).empty();
}

std::vector<BlockedTask> ShutdownController::collect_blocked() const
{
    std::vector<BlockedTask> blocked;
    const std::int64_t now = clock_.monotonic_ms();
    for (TaskState state : { TaskState::kRunning, TaskState::kCancelRequested }) {
        for (TaskId tid : tasks_.in_state(state)) {
            const auto view = tasks_.view(tid);
            BlockedTask task;
            task.task_id = tid;
            task.op_id = view.has_value() ? view->op_id : std::string{};
            // "卡了多久"是 UI 上唯一能让人判断"要不要强杀"的信息，所以它必须是真的。
            // v1 这里恒填 0——一列恒为 0 的字段等于没有，而它看起来像有。
            task.running_ms = view.has_value() && now > view->started_monotonic_ms
                    ? static_cast<std::uint64_t>(now - view->started_monotonic_ms)
                    : 0;
            task.resource_classes = { "exec_input" }; // 账本里在途任务的固定占类
            blocked.push_back(std::move(task));
        }
    }
    return blocked;
}

void ShutdownController::wait_ms(std::int64_t ms) const
{
    if (ms <= 0) {
        return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

bool ShutdownController::any_worker_crash(const std::vector<TaskId> &inflight) const
{
    for (const TaskId tid : inflight) {
        const auto view = tasks_.view(tid);
        if (view.has_value() && view->state == TaskState::kFailed
            && view->error_code == "worker_crashed") {
            return true;
        }
    }
    return false;
}

ShutdownResult ShutdownController::remember(ShutdownResult result)
{
    std::lock_guard<std::mutex> lock(mu_);
    last_ = result;
    have_last_ = true;
    return result;
}

ShutdownResult ShutdownController::run()
{
    request(); // 幂等
    {
        // 已经判定可退出了就别再重走一遍：`kReadyToExit → kDraining` 不在合法表里，
        // 重走只会产生一条 illegal_phase_transition 诊断，然后把同样的结论再算一次。
        std::lock_guard<std::mutex> lock(mu_);
        if (phase_ == ShutdownPhase::kReadyToExit || phase_ == ShutdownPhase::kExited) {
            if (have_last_) {
                return last_; // SC-11 ④：同一结论，不重算（clean 可能因崩溃而为假）
            }
            ShutdownResult result;
            result.phase = phase_;
            result.clean = true;
            return result;
        }
    }
    const std::int64_t t0 = clock_.monotonic_ms();

    {
        std::lock_guard<std::mutex> lock(mu_);
        advance(phase_, ShutdownPhase::kDraining, diag_); // T2
    }

    // 第 2 步：停生产者。**派发器也在生产者的范围内**——不停它，第 3 步扫到的
    // "未启动任务"可能在扫描与提交之间被派发出去，取消就变成了竞态。
    //
    // ★ 只停派发器，**不 join 工作线程**：m2c 算子 28/28 不可取消，工作线程正卡在
    //   引擎调用里；若这里 `stop()`（含 join），第 5 步的期限与第 6 步的阻塞登记
    //   永远轮不到，整个关闭流程就在第二步静静挂死——那正是 F-50 要防的形态。
    if (scheduler_ != nullptr) {
        scheduler_->stop_dispatch();
    }

    // 关闭开始时**在途**的任务集（F-38 的判据范围）。必须在第 3/4 步之前取：
    // 那两步会把 Created/Queued 转成 Cancelled、把 Running 转成 CancelRequested，
    // 之后再枚举就取不到"关闭时在途"这个集合了。
    std::vector<TaskId> inflight;
    for (TaskState state : { TaskState::kCreated, TaskState::kQueued, TaskState::kRunning,
                             TaskState::kCancelRequested }) {
        for (TaskId tid : tasks_.in_state(state)) {
            inflight.push_back(tid);
        }
    }

    // 第 3 步：未启动任务全部转 Cancelled（它们还没跑，不需要"请求取消"）。
    for (TaskState state : { TaskState::kCreated, TaskState::kQueued }) {
        for (TaskId tid : tasks_.in_state(state)) {
            TerminalCandidate candidate;
            candidate.state = TaskState::kCancelled;
            candidate.reason = "shutdown";
            (void)tasks_.commit_terminal(tid, candidate);
        }
    }

    // 第 4 步：在途**可取消**任务发取消请求。不可取消的会返回
    // `unsupported_capability` 并**保持 Running**——那正是第 6 步要登记的阻塞项。
    for (TaskId tid : tasks_.in_state(TaskState::kRunning)) {
        (void)tasks_.request_cancel(tid);
    }

    // 第 5 步：等待终局或到期。**不强杀**。
    const std::int64_t deadline = clock_.monotonic_ms() + config_.drain_deadline_ms;
    while (any_running() && clock_.monotonic_ms() < deadline) {
        wait_ms(config_.block_poll_ms);
    }

    // 关闭期间终态仍要投递（§9.5.2 交错 6）：先排空到期限，再停总线。
    if (bus_ != nullptr) {
        (void)bus_->drain_until(clock_.monotonic_ms() + config_.drain_deadline_ms);
    }

    const std::int64_t hard_stop = clock_.monotonic_ms() + config_.hard_stop_ms;

    for (;;) {
        // ★ `hard_stop` 必须在**每一轮**开头判，不能只在"有任务在跑"的内层循环里判：
        //   `retained` 非空但 `running` 为空时（保留着一份 reader 租约之类），
        //   内层 while 一次都不进，`if (any_running())` 也进不去，于是 T6 回
        //   kDraining、再来一轮——同样的输入、同样的结论，**自旋到进程被杀**。
        //   这是 S1 实现里真实存在过的活锁，`AlwaysRetainedProbe` 的用例钉死它。
        if (clock_.monotonic_ms() >= hard_stop) {
            std::vector<BlockedTask> blocked = collect_blocked();
            std::vector<ResourceLease> retained;
            if (retention_ != nullptr) {
                retained = retention_->retained();
            }
            ShutdownResult result;
            {
                std::lock_guard<std::mutex> lock(mu_);
                advance(phase_, ShutdownPhase::kBlocked, diag_); // T5
                result.phase = ShutdownPhase::kBlocked;
                result.clean = false;
                result.blocked_reason =
                        blocked.empty() ? "resource_retained" : "uncancellable_running";
                result.blocked_tasks = std::move(blocked);
                result.retained = std::move(retained);
                result.elapsed_ms = static_cast<std::uint64_t>(clock_.monotonic_ms() - t0);
            }
            // `remember()` 会加 `mu_`，而 `std::mutex` 不可重入 —— 所以它必须在
            // 上面的作用域之外调用，否则这里会自锁死。
            if (diag_ != nullptr) {
                diag_->note("shutdown", "shutdown_hard_stop", result.blocked_reason.c_str(), -1,
                            DiagLevel::kError);
            }
            return remember(std::move(result));
        }

        // 第 6 步：登记阻塞（此时才判定"谁还在跑"）。
        std::vector<BlockedTask> blocked = collect_blocked();

        // 第 7/8 步：**只释放零引用资源**。有引用的一律保留并记录。
        if (retention_ != nullptr) {
            (void)retention_->release_zero_ref();
        }
        std::vector<ResourceLease> retained;
        if (retention_ != nullptr) {
            retained = retention_->retained();
        }

        // 第 9 步：三态互斥（§7.5.1 规则 3：clean 只在 kReadyToExit 可能为真）。
        if (blocked.empty() && retained.empty()) {
            {
                std::lock_guard<std::mutex> lock(mu_);
                advance(phase_, ShutdownPhase::kReadyToExit, diag_); // T4
            }
            // 到这里在途任务已归零，`stop()` 的 join 不会挂住——这时才收工作线程。
            if (scheduler_ != nullptr) {
                scheduler_->stop();
            }
            ShutdownResult result;
            result.phase = ShutdownPhase::kReadyToExit;
            // F-38：`clean` 与阶段是两件事。`kReadyToExit` 的进入条件是
            // "running==∅ 且 retained==∅"（§7.5.1 表），而崩溃的任务**是终态**，
            // 这两个集合里都没有它——所以进程**能退**。但它绝不能被算作"正常关闭"。
            // §7.5.1 规则 3 只约束"`clean` 为真 ⟹ `kReadyToExit`"，不约束
            // `clean=false` 时的阶段，因此 `kReadyToExit + clean=false` 是合法组合，
            // 也是唯一能同时满足"能退出"与"不伪装成正常关闭"的组合。
            const bool crashed = any_worker_crash(inflight);
            result.clean = !crashed;
            if (crashed) {
                result.blocked_reason = "worker_crashed";
                if (diag_ != nullptr) {
                    diag_->note("shutdown", "worker_crashed",
                                "关闭期间 worker 崩溃（不是用户取消，也不是正常关闭）", -1,
                                DiagLevel::kError);
                }
            } else {
                result.blocked_reason.clear();
            }
            result.blocked_tasks = std::move(blocked);
            result.retained = std::move(retained);
            result.elapsed_ms = static_cast<std::uint64_t>(clock_.monotonic_ms() - t0);
            return remember(std::move(result));
        }

        const char *reason = blocked.empty() ? "resource_retained" : "uncancellable_running";
        {
            std::lock_guard<std::mutex> lock(mu_);
            advance(phase_, ShutdownPhase::kBlocked, diag_); // T5
        }
        if (diag_ != nullptr) {
            diag_->note("shutdown", "shutdown_blocked", reason, -1);
        }

        // 阻塞是**稳定状态**：继续等，直到最后一个阻塞任务终局 → 重走第 6–9 步。
        while (any_running() && clock_.monotonic_ms() < hard_stop) {
            wait_ms(config_.block_poll_ms);
        }

        if (any_running()) {
            // 兜底到期：如实返回 kBlocked，**不清算它们的资源**。
            ShutdownResult result;
            result.phase = ShutdownPhase::kBlocked;
            result.clean = false;
            result.blocked_reason = reason;
            result.blocked_tasks = std::move(blocked);
            result.retained = std::move(retained);
            result.elapsed_ms = static_cast<std::uint64_t>(clock_.monotonic_ms() - t0);
            return remember(std::move(result));
        }

        // T6：阻塞解除 → **只能回到 kDraining**，然后重走第 6–9 步。
        // 这里绝不直接置 kReadyToExit——那会跳过 retained 的重判。
        {
            std::lock_guard<std::mutex> lock(mu_);
            advance(phase_, ShutdownPhase::kDraining, diag_);
        }
    }
}

} // namespace application
} // namespace dva
