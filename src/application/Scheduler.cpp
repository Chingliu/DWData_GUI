// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 调度器实现（P5-S1-05，§10.9 / §10.9.1）

#include "dva/application/Scheduler.h"

#include <chrono>
#include <exception>
#include <stdexcept>
#include <utility>

namespace dva {
namespace application {

const char *to_string(PickResult result) noexcept
{
    switch (result) {
    case PickResult::kNone:
        return "none";
    case PickResult::kInteractive:
        return "interactive";
    case PickResult::kBatch:
        return "batch";
    case PickResult::kBackground:
        return "background";
    }
    return "none";
}

PickResult pick_class(const DispatchState &state, std::uint32_t k_starve)
{
    const bool can_i = state.dispatchable_interactive();
    const bool can_b = state.dispatchable_batch();
    const bool can_g = state.dispatchable_background();

    // 六行表，逐行对应 §10.9.1。**顺序即优先级**，不要重排。
    if (can_i && can_b) {
        return state.interactive_streak >= k_starve ? PickResult::kBatch : PickResult::kInteractive;
    }
    if (can_i) {
        return PickResult::kInteractive; // 批量不可派发（无活或槽满）：streak 不推进
    }
    if (can_b) {
        return PickResult::kBatch; // ★ v2.1 在此错误返回 interactive（F-49 第 4 行）
    }
    if (can_g) {
        return PickResult::kBackground;
    }
    return PickResult::kNone; // 谓词为假 → 线程真正睡下
}

Scheduler::Scheduler(TaskManager &tasks, IClock &clock, ITaskRunner &runner, IDiagnosticsSink *diag)
    : Scheduler(tasks, clock, runner, diag, Config{})
{
}

Scheduler::Scheduler(TaskManager &tasks, IClock &clock, ITaskRunner &runner, IDiagnosticsSink *diag,
                     const Config &config)
    : tasks_(tasks), clock_(clock), runner_(runner), diag_(diag), config_(config)
{
    // 装配期配置错误在**构造时**炸。运行期才发现"某类永远派发不出去"是最难查的
    // 形态：任务静静躺在 Queued 里，没有任何错误码，只能靠人盯着 UI 猜。
    for (int i = 0; i < 3; ++i) {
        if (config_.concurrency[i] == 0) {
            throw std::invalid_argument("Scheduler: concurrency 必须 >= 1");
        }
        if (config_.capacity[i] == 0) {
            throw std::invalid_argument("Scheduler: capacity 必须 >= 1");
        }
    }
    if (config_.k_starve == 0) {
        throw std::invalid_argument("Scheduler: k_starve 必须 >= 1");
    }
}

Scheduler::~Scheduler()
{
    stop();
}

void Scheduler::start()
{
    std::lock_guard<std::mutex> lock(mu_);
    if (started_) {
        return;
    }
    shutting_down_ = false;
    dispatch_stopped_ = false;
    started_ = true;
    dispatcher_ = std::thread(&Scheduler::dispatch_loop, this);
    for (std::size_t idx = 0; idx < 3; ++idx) {
        for (std::uint32_t k = 0; k < config_.concurrency[idx]; ++k) {
            workers_.emplace_back(&Scheduler::worker_loop, this, idx);
        }
    }
}

void Scheduler::stop_dispatch()
{
    {
        std::lock_guard<std::mutex> lock(mu_);
        dispatch_stopped_ = true;
    }
    cv_.notify_all();
    if (dispatcher_.joinable()) {
        dispatcher_.join();
    }
}

void Scheduler::stop()
{
    stop_dispatch(); // 先停派发器，再收工作线程
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!started_) {
            return;
        }
        shutting_down_ = true;
    }
    cv_.notify_all();
    cv_work_.notify_all();
    for (std::thread &t : workers_) {
        if (t.joinable()) {
            t.join();
        }
    }
    workers_.clear();
    std::lock_guard<std::mutex> lock(mu_);
    started_ = false;
}

void Scheduler::attach_watchdog(ProgressWatchdog *dog)
{
    std::lock_guard<std::mutex> lock(mu_);
    watchdog_ = dog;
}

bool Scheduler::running() const
{
    std::lock_guard<std::mutex> lock(mu_);
    // "还在接活"：停了派发器就不算——否则关闭流程里 `running()` 仍为真，
    // 调用方会以为还能提交任务。
    return started_ && !shutting_down_ && !dispatch_stopped_;
}

std::size_t Scheduler::index_of(TaskClass cls)
{
    switch (cls) {
    case TaskClass::kInteractive:
        return 0;
    case TaskClass::kBatch:
        return 1;
    case TaskClass::kBackground:
        return 2;
    }
    return 1;
}

Scheduler::EnqueueResult Scheduler::enqueue(TaskId tid, TaskClass cls)
{
    const std::size_t idx = index_of(cls);
    std::lock_guard<std::mutex> lock(mu_);
    if (shutting_down_ || dispatch_stopped_) {
        // 进了没人取的队列 = 任务永远 Queued，比显式拒绝难查得多。
        return EnqueueResult{ false, "shutting_down", queues_[idx].size(), config_.capacity[idx] };
    }
    if (queues_[idx].size() >= config_.capacity[idx]) {
        // 任务类队列满 → **显式拒绝**（§6.1 的统一规则：背压 ≠ 丢弃）。
        ++rejected_full_;
        return EnqueueResult{ false, "queue_full", queues_[idx].size(), config_.capacity[idx] };
    }

    // ★ 状态转移与入队必须**一起**发生（`Created --kEnqueue--> Queued`）。
    //
    // 这不是"顺手补一句"。§10.5 的后置条件明写"成功时任务处于 `Queued`"，
    // 而 `execute()` 的第一步是 `tasks_.start(tid)`，`start` 要求当前状态是
    // `Queued`（`Created --kStart-->` 不在 14 条合法转换里）。所以少了这一句，
    // **每个**被派发的任务都会走 `start() == false` 分支，被记成
    // `Failed / not_started`：提交全部"成功"、任务全部瞬间失败，
    // 而账本、队列、计数器全都正常——没有任何计数能发现它。
    //
    // 放在调度器里而不是放在调用方（`AnalysisService`）里，是因为后置条件
    // 要对**所有**调用方成立；放在调用方就变成"记得的人写对，忘了的人写错"，
    // 而第二个调用方出现之前不会有任何症状。
    //
    // 顺序也是刻意的：容量先判（无副作用），再转移状态，最后入队。
    // 反过来会留下"已 Queued 但不在任何队列里"的任务——那是永久挂起。
    if (!tasks_.enqueue(tid)) {
        // 记录不存在 / 已是终态 / 已经不是 Created（重复入队）。
        // 单独一个码：与 `queue_full` 混在一起会让"队列满"的背压
        // 掩盖掉一个真正的状态机错误。
        return EnqueueResult{ false, "illegal_state", queues_[idx].size(), config_.capacity[idx] };
    }
    queues_[idx].push_back(tid);
    const std::size_t depth = queues_[idx].size();
    cv_.notify_all();
    return EnqueueResult{ true, "ok", depth, config_.capacity[idx] };
}

DispatchState Scheduler::state_locked() const
{
    DispatchState state;
    state.queued_interactive = !queues_[0].empty();
    state.queued_batch = !queues_[1].empty();
    state.queued_background = !queues_[2].empty();
    state.slot_interactive = inflight_[0] < config_.concurrency[0];
    state.slot_batch = inflight_[1] < config_.concurrency[1];
    state.slot_background = inflight_[2] < config_.concurrency[2];
    state.interactive_streak = interactive_streak_;
    return state;
}

void Scheduler::record_streak_locked(TaskClass cls)
{
    // §10.9.1 规则 2/3：streak 只在"交互被派发**且**批量可派发"时自增；
    // 批量被派发后归零。写反会让反饥饿变成"批量永远优先"。
    if (cls == TaskClass::kInteractive && state_locked().dispatchable_batch()) {
        ++interactive_streak_;
    } else if (cls == TaskClass::kBatch) {
        interactive_streak_ = 0;
    }
}

void Scheduler::dispatch_loop()
{
    std::unique_lock<std::mutex> lock(mu_);
    while (!shutting_down_ && !dispatch_stopped_) {
        // 谓词与决策是**同一个函数**（§10.9.1 规则 4）：醒来一定派发得出去。
        const PickResult pick = pick_class(state_locked(), config_.k_starve);
        if (pick == PickResult::kNone) {
            cv_.wait(lock);
            continue;
        }
        const std::size_t idx = static_cast<std::size_t>(pick) - 1;
        const TaskClass cls = (pick == PickResult::kInteractive)
                ? TaskClass::kInteractive
                : (pick == PickResult::kBatch ? TaskClass::kBatch : TaskClass::kBackground);
        const TaskId tid = queues_[idx].front();
        queues_[idx].pop_front();
        ++inflight_[idx];
        ++dispatched_[idx];
        // streak 在**派发那一刻**结算：此时批量队列与批量槽位都是当时的事实。
        // 放到执行完再算，读到的是"跑完时的队列"，反饥饿就会被执行耗时带偏。
        record_streak_locked(cls);
        ready_[idx].push_back(tid);
        // ★ 必须 `notify_all`，不能 `notify_one`：三类工作线程共用这一个条件变量，
        //   `notify_one` 完全可能唤醒"类别不对"的那个——它看自己的 `ready_` 是空的，
        //   又睡回去，通知就此丢失，真正该干活的线程永远醒不来。
        //   这不是理论风险：v1 用 `notify_one` 时，F-14/F-26/F-34 的四个任务里
        //   只有第一个跑完，其余全部停在 `ready_` 里，表现为"调度器悄悄不干活了"。
        //   代价是每次派发多几次唤醒（线程数 = Σconcurrency，量级个位数），
        //   与"任务丢失"完全不成比例。
        cv_work_.notify_all();
    }
}

void Scheduler::worker_loop(std::size_t idx)
{
    std::unique_lock<std::mutex> lock(mu_);
    for (;;) {
        if (ready_[idx].empty()) {
            if (shutting_down_) {
                return;
            }
            cv_work_.wait(lock);
            continue;
        }
        if (shutting_down_) {
            // 关闭中不再开新活；在途的会由 ShutdownController 的排空流程等掉。
            return;
        }
        const TaskId tid = ready_[idx].front();
        ready_[idx].pop_front();
        lock.unlock();
        execute(tid,
                idx == 0 ? TaskClass::kInteractive
                         : (idx == 1 ? TaskClass::kBatch : TaskClass::kBackground));
        lock.lock();
        --inflight_[idx];
        cv_.notify_all(); // 槽位腾出来了，派发线程可能正等着它
    }
}

void Scheduler::execute(TaskId tid, TaskClass cls)
{
    (void)cls;
    // 看门狗的 watch/forget 用 RAII 配对：`execute` 有三条出口（正常、catch 两个），
    // 手写三遍 forget 必然漏一处，而漏掉的那一处会让任务永远停在"卡住"名单里。
    struct WatchGuard
    {
        ProgressWatchdog *dog = nullptr;
        TaskId tid = 0;
        bool armed = false;
        ~WatchGuard()
        {
            if (armed && dog != nullptr) {
                dog->forget(tid);
            }
        }
    } guard;
    guard.dog = watchdog_;
    guard.tid = tid;

    bool staged = false;
    bool committed = false;
    try {
        if (!tasks_.start(tid)) {
            // 状态不对（被别人取消/已终态）：记一笔 Failed，循环继续（I-10）。
            TerminalCandidate candidate;
            candidate.state = TaskState::kFailed;
            candidate.reason = "not_started";
            committed = tasks_.commit_terminal(tid, candidate).is_committed();
        } else {
            // `start()` 成功 = 真的进入 Running。这里才开始计时：在派发那一刻计
            // 会把"排队等了多久"算成"跑了多久没进展"。
            if (watchdog_ != nullptr) {
                watchdog_->watch(tid, clock_.monotonic_ms());
                guard.armed = true;
            }
            const auto snapshot = tasks_.snapshot(tid);
            if (!snapshot.has_value()) {
                TerminalCandidate candidate;
                candidate.state = TaskState::kFailed;
                candidate.reason = "not_found";
                committed = tasks_.commit_terminal(tid, candidate).is_committed();
            } else {
                RunnerOutcome outcome = runner_.run(*snapshot);
                TerminalCandidate candidate;
                if (!outcome.ok) {
                    candidate.state = TaskState::kFailed;
                    candidate.reason =
                            outcome.error_code.empty() ? "runner_failed" : outcome.error_code;
                    // 引擎原文必须随终态一起留下：只留稳定码时，`invalid_value`
                    // 无法区分"转速非单调"和"数据太短"，而那两类错误用户能自己纠正。
                    candidate.message = outcome.message;
                } else if (!outcome.result.has_value()) {
                    // 成功但没有结果：不允许发布半套（F-26 的形态）。
                    candidate.state = TaskState::kFailed;
                    candidate.reason = "no_result";
                } else {
                    const ResultId rid = outcome.result->result_id;
                    StageResult sr = tasks_.stage(tid, std::move(*outcome.result));
                    if (!sr) {
                        candidate.state = TaskState::kFailed;
                        candidate.reason = sr.reject_reason;
                    } else {
                        staged = true;
                        candidate.state = TaskState::kSucceeded;
                        candidate.result = rid;
                    }
                }
                committed = tasks_.commit_terminal(tid, candidate).is_committed();
            }
        }
    } catch (const std::exception &e) {
        // ★ I-10：执行器抛异常**不得**终止派发循环（这里是工作线程，同样不得终止）。
        //   只在自己确实暂存过时 drop（避免二次释放），且 commit 失败时不再递归仲裁。
        if (staged) {
            tasks_.drop_staged(tid);
        }
        if (!committed) {
            try {
                TerminalCandidate candidate;
                candidate.state = TaskState::kFailed;
                candidate.reason = "internal_error";
                (void)tasks_.commit_terminal(tid, candidate);
            } catch (...) {
                if (diag_ != nullptr) {
                    diag_->note("scheduler", "terminal_commit_failed", e.what(), -1,
                                DiagLevel::kError);
                }
            }
        }
        if (diag_ != nullptr) {
            diag_->note("scheduler", "executor_threw", e.what(), -1, DiagLevel::kError);
        }
    } catch (...) {
        if (staged) {
            tasks_.drop_staged(tid);
        }
        if (!committed) {
            TerminalCandidate candidate;
            candidate.state = TaskState::kFailed;
            candidate.reason = "internal_error";
            (void)tasks_.commit_terminal(tid, candidate);
        }
    }
}

std::size_t Scheduler::depth(TaskClass cls) const
{
    std::lock_guard<std::mutex> lock(mu_);
    return queues_[index_of(cls)].size();
}

std::uint32_t Scheduler::inflight(TaskClass cls) const
{
    std::lock_guard<std::mutex> lock(mu_);
    return inflight_[index_of(cls)];
}

std::uint64_t Scheduler::dispatched(TaskClass cls) const
{
    std::lock_guard<std::mutex> lock(mu_);
    return dispatched_[index_of(cls)];
}

std::uint64_t Scheduler::dispatched_total() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return dispatched_[0] + dispatched_[1] + dispatched_[2];
}

std::uint64_t Scheduler::rejected_queue_full() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return rejected_full_;
}

std::uint32_t Scheduler::interactive_streak() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return interactive_streak_;
}

bool Scheduler::idle() const
{
    std::lock_guard<std::mutex> lock(mu_);
    // `inflight_` 在**派发那一刻**就自增、完成才减，所以它已覆盖 `ready_` 里排队的，
    // 不必再单独看 `ready_`——但那两个队列是两段流水，漏一个就会让用例在"已交接
    // 未执行"的窗口里误判空闲，故这里显式把两边都判掉。
    return queues_[0].empty() && queues_[1].empty() && queues_[2].empty() && ready_[0].empty()
            && ready_[1].empty() && ready_[2].empty() && inflight_[0] == 0 && inflight_[1] == 0
            && inflight_[2] == 0;
}

} // namespace application
} // namespace dva
