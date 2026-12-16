// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 任务管理与终态仲裁的实现（P5-S1-02 / S1-03 / S1-04，§10.8 / §8.7 / §6.7.5）

#include "dva/application/TaskManager.h"

#include <chrono>
#include <utility>

namespace dva {
namespace application {
namespace {

bool is_terminal_state(TaskState s) noexcept
{
    return is_terminal(s);
}

} // namespace

TaskManager::TaskManager(ResourceLedger &ledger, IClock &clock, IResultStore &store, EventBus *bus,
                         IDiagnosticsSink *diag)
    : ledger_(ledger), clock_(clock), store_(store), bus_(bus), diag_(diag)
{
}

TaskId TaskManager::create(AnalysisRequest request, TaskClass cls, std::optional<BatchId> batch,
                           std::uint64_t reserve_bytes, bool cancellable)
{
    // 先预留再建记录：反过来的话，预留失败就要回滚一条已经存在的记录，
    // 而"回滚"是本项目最不擅长的动作（旧系统的归档 `Task.Run` 裸 `File.Copy`
    // 吞异常就是回滚没做好）。
    auto ticket = ledger_.reserve(reserve_bytes, ResourceClass::kQueuedReserve);
    if (!ticket) {
        if (diag_ != nullptr) {
            diag_->note("task_manager", "resource_exhausted", "reserve failed", -1);
        }
        return 0;
    }
    if (reserve_bytes > 0) {
        ledger_.commit(*ticket, reserve_bytes); // 估算即实占（解析前没有更准的数）
    }

    std::lock_guard<std::mutex> lock(mu_);
    const TaskId tid = next_tid_++;
    TaskRecord record;
    record.tid = tid;
    record.request = std::move(request);
    record.cls = cls;
    record.batch = batch;
    record.reserved_bytes = reserve_bytes;
    record.cancellable = cancellable;
    // 引擎选择随请求走（空 = 用记录默认值）。见 `AnalysisRequest::engine_id` 的注释：
    // 执行器不选引擎，它只执行"已经被选好"的那个。
    if (!record.request.engine_id.empty()) {
        record.engine_id = record.request.engine_id;
    }
    record.ticket = std::move(*ticket);
    records_.emplace(tid, std::move(record));
    return tid;
}

bool TaskManager::enqueue(TaskId tid)
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = records_.find(tid);
    if (it == records_.end()) {
        return false;
    }
    TaskRecord &record = it->second;
    const TransitionResult tr = transition(record.state_, TaskEvent::kEnqueue);
    if (!tr.ok) {
        return false;
    }
    record.state_ = tr.next;
    // 入队时刻在**状态转移成功之后**取：被拒的一次 enqueue 不该留下"等过"的痕迹，
    // 否则 `started - enqueued` 会把一次失败的入队算进等待时长。
    record.enqueued_monotonic_ms = clock_.monotonic_ms();
    return true;
}

bool TaskManager::erase(TaskId tid)
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = records_.find(tid);
    if (it == records_.end()) {
        return false;
    }
    // 三个前置条件（见头文件）：非终态、不在暂存区、不在已发布集合。
    if (::dva::application::is_terminal(it->second.state_)) {
        return false;
    }
    if (pending_.count(tid) > 0 || published_.count(tid) > 0) {
        return false;
    }
    // 析构 `TaskRecord` 会让它的 `ResourceTicket` 走 RAII release——
    // 这正是 `erase` 能当"回滚"用的原因，不需要额外写归还代码。
    records_.erase(it);
    // 记录被删 → 等待方必须能退出（否则只能等超时）。`wait_terminal` 见到
    // "记录不存在"就返回 false，不会把 `erase` 当成终态。
    terminal_cv_.notify_all();
    return true;
}

bool TaskManager::start(TaskId tid)
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = records_.find(tid);
    if (it == records_.end()) {
        return false;
    }
    TaskRecord &record = it->second;
    const TransitionResult tr = transition(record.state_, TaskEvent::kStart);
    if (!tr.ok) {
        return false;
    }
    record.state_ = tr.next;
    record.started_monotonic_ms = clock_.monotonic_ms();

    // 输入票 kQueuedReserve → kExecInput（§6.7.5 的两条合法箭头之一）。
    // 转移失败**不阻止执行**：账本只记账，不决定能不能跑（§6.7.2 规则 3）。
    if (record.ticket) {
        auto moved =
                ledger_.transfer(record.ticket, ResourceClass::kExecInput, record.reserved_bytes);
        if (moved) {
            record.ticket = std::move(*moved);
        } else if (diag_ != nullptr) {
            diag_->note("task_manager", "transfer_failed", "kQueuedReserve->kExecInput", -1);
        }
    }
    return true;
}

CancelResult TaskManager::request_cancel(TaskId tid)
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = records_.find(tid);
    if (it == records_.end()) {
        return CancelResult{ false, "not_found" };
    }
    TaskRecord &record = it->second;

    if (is_terminal_state(record.state_)) {
        // §8.7.1 交错 A：完成先到，取消返回 AlreadyTerminal 且**不改终态**。
        return CancelResult{ false, "already_terminal" };
    }
    if (!record.cancellable) {
        // §5.4：不可取消算子 → 拒绝取消，返回 UnsupportedCapability，**不改终态**。
        // 静默成功是绝对禁止的：用户点了取消却什么都没发生，会被读成"程序卡了"。
        if (diag_ != nullptr) {
            diag_->note("task_manager", "cancel_rejected_unsupported",
                        record.request.operator_id.c_str(), -1);
        }
        return CancelResult{ false, "unsupported_capability" };
    }
    if (record.state_ != TaskState::kRunning) {
        // Created / Queued 的任务还没跑，走 commit_terminal(Cancelled) 而不是"请求取消"（§7.5 第 3 步）。
        return CancelResult{ false, "not_running" };
    }
    const TransitionResult tr = transition(record.state_, TaskEvent::kRequestCancel);
    if (!tr.ok) {
        return CancelResult{ false, "illegal_transition" };
    }
    record.state_ = tr.next;
    return CancelResult{ true, "cancel_accepted" };
}

StageResult TaskManager::stage(TaskId tid, AnalysisResult result)
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = records_.find(tid);
    if (it == records_.end()) {
        return StageResult{ StageOutcome::kRejected, "not_found" };
    }
    if (::dva::application::is_terminal(it->second.state_)) {
        // 已终态还在 stage：结果永远不会被仲裁，直接拒（不占额度）。
        return StageResult{ StageOutcome::kRejected, "already_terminal" };
    }
    if (pending_.count(tid) != 0) {
        // 同任务二次暂存：第一次的票会泄漏。拒绝并要求调用方先 drop。
        return StageResult{ StageOutcome::kRejected, "already_staged" };
    }

    const std::uint64_t bytes = result.byte_size();
    auto ticket = ledger_.reserve(bytes, ResourceClass::kCandidateOutput);
    if (!ticket) {
        // §8.7 规则 3：暂存区有界，超额在**仲裁前**失败 → 结果从未可见。
        return StageResult{ StageOutcome::kRejected, "resource_exhausted" };
    }
    if (bytes > 0) {
        ledger_.commit(*ticket, bytes);
    }
    PendingEntry entry;
    entry.result = std::move(result);
    entry.ticket = std::move(*ticket);
    entry.validated = true; // M11 校验失败走 OutputInvalid，不会走到这里（§A.7.5）
    pending_.emplace(tid, std::move(entry));
    return StageResult{ StageOutcome::kStaged, "" };
}

bool TaskManager::promote_locked(TaskId tid)
{
    const auto it = pending_.find(tid);
    if (it == pending_.end()) {
        return false;
    }
    const std::uint64_t bytes = it->second.result.byte_size();

    // 顺序是刻意的：**先写 store（结果变可见），再转移额度**。
    // 反过来会在"store 写失败"时留下一个已转移的票——而 transfer 只有
    // kCandidateOutput→kPublishedResult 一条箭头，**没有回头路**。
    std::string err;
    ResultId canonical = 0;
    if (!store_.commit(it->second.result, &err, &canonical)) {
        if (diag_ != nullptr) {
            diag_->note("task_manager", "publish_failed", err.c_str(), -1);
        }
        return false;
    }
    // 缓存键冲突时，**库里那一行才是权威**：新行根本没写进去，把内存里的 id
    // 改成已有的那个，否则随后 `acquire(新 id)` 查不到——"分析成功但结果取不回来"。
    // 改在同一个临界区内：外部只可能通过 `view()`/`result_id()` 看到它，
    // 看不到中间态。
    if (canonical != 0 && canonical != it->second.result.result_id) {
        if (diag_ != nullptr) {
            const std::string note = "new_id=" + std::to_string(it->second.result.result_id)
                    + " canonical_id=" + std::to_string(canonical);
            diag_->note("task_manager", "cache_key_reused", note.c_str(),
                        static_cast<std::int64_t>(canonical));
        }
        it->second.result.result_id = canonical;
    }
    auto promoted = ledger_.transfer(it->second.ticket, ResourceClass::kPublishedResult, bytes);
    if (!promoted) {
        // 配对合法 + 票 owns ⇒ 理论上不可能。真发生了就把刚写进 store 的结果删掉，
        // 保证"可见"与"可提交终态"永远同真同假（否则 F-26 的"结果从未可见"不成立）。
        std::string erase_err;
        store_.erase(it->second.result.result_id, &erase_err);
        if (diag_ != nullptr) {
            diag_->note("task_manager", "promote_transfer_failed", "rolled back store", -1);
        }
        return false;
    }

    PendingEntry entry;
    entry.result = std::move(it->second.result);
    entry.ticket = std::move(*promoted);
    entry.validated = true;
    pending_.erase(tid); // ★ FIX-12b：所有权已移交，此后再调 drop_staged 是空操作
    published_.emplace(tid, std::move(entry));
    return true;
}

void TaskManager::drop_staged_locked(TaskId tid)
{
    const auto it = pending_.find(tid);
    if (it == pending_.end()) {
        return; // 幂等（§8.7 规则 3.1）
    }
    // 票的析构即 release —— 不需要显式调 ledger_.release。
    pending_.erase(it);
}

void TaskManager::drop_staged(TaskId tid)
{
    std::lock_guard<std::mutex> lock(mu_);
    drop_staged_locked(tid);
}

void TaskManager::release_input_ticket_locked(TaskRecord &record)
{
    if (record.ticket) {
        ledger_.release(record.ticket);
    }
}

TerminalEvent TaskManager::make_event_locked(const TaskRecord &record,
                                             std::optional<ResultId> result_id) const
{
    TerminalEvent ev;
    ev.task_id = record.tid;
    ev.state = record.state_;
    ev.at_unix_ms = clock_.wallclock_unix_ms();
    ev.reason = record.error_code_;
    ev.result_id = result_id;
    // ev.seq 由总线分配（全局单调）；TaskRecord::seq 是每任务计数，两者不同源。
    return ev;
}

CommitResult TaskManager::commit_terminal(TaskId tid, TerminalCandidate candidate)
{
    if (!is_terminal_state(candidate.state)) {
        // "必须是终态，非终态直接拒绝"（§A.7.6）。按非法转换归类：
        // 它同样意味着"这次提交没有资格改变状态"。
        return CommitResult{ CommitOutcome::kIllegalTransition, TaskState::kCreated };
    }
    if (candidate.state == TaskState::kSucceeded && !candidate.result.has_value()) {
        // 成功终态必须带 result id：没有它，"可查询"这件事无法验证（§8.7 规则 1）。
        return CommitResult{ CommitOutcome::kIllegalTransition, TaskState::kCreated };
    }

    std::optional<TerminalEvent> ev;
    CommitResult result{ CommitOutcome::kIllegalTransition, TaskState::kCreated };
    {
        std::lock_guard<std::mutex> lock(mu_);
        const auto it = records_.find(tid);
        if (it == records_.end()) {
            return CommitResult{ CommitOutcome::kIllegalTransition, TaskState::kCreated };
        }
        TaskRecord &record = it->second;

        // ① 已有终态：本次候选必须丢弃，且**不推进 seq**（F-54 ⑤）。
        if (is_terminal_state(record.state_)) {
            drop_staged_locked(tid);
            return CommitResult{ CommitOutcome::kAlreadyTerminal, record.state_ };
        }

        // ② 转换合法性。注意 Created --Succeeded--> 在这里就被拒（F-54 ②）。
        const TransitionResult tr = transition(record.state_, event_for_terminal(candidate.state));
        if (!tr.ok) {
            drop_staged_locked(tid);
            return CommitResult{ CommitOutcome::kIllegalTransition, record.state_ };
        }

        TaskState target = candidate.state;
        std::string reason = candidate.reason;

        if (target == TaskState::kSucceeded) {
            // ③ 成功终态必须有已验证的暂存（F-54 ③）。v2.2 在这里直接 return，
            //    kCandidateOutput 就永久泄漏了——所以下面必须 drop_staged_locked。
            const auto pending_it = pending_.find(tid);
            if (pending_it == pending_.end() || !pending_it->second.validated) {
                drop_staged_locked(tid);
                return CommitResult{ CommitOutcome::kNotValidated, record.state_ };
            }
            if (!promote_locked(tid)) {
                // F-12：发布失败 → 终态 Failed，**不是** Succeeded；内存结果明确丢弃。
                target = TaskState::kFailed;
                reason = "publish_failed";
                drop_staged_locked(tid); // promote 失败时 pending 还在；成功时这里已是空操作
            } else {
                // **从已发布的那一份取 id**，不用 candidate：缓存键冲突时
                // `promote_locked` 会把 id 改成库里已有的那个（见上面的注释），
                // 而 candidate 还是提交方给的旧值。用旧值发终态事件，订阅方
                // `acquire` 就查不到——症状是"成功但结果取不回来"。
                const auto published_it = published_.find(tid);
                record.result_id_ = published_it != published_.end()
                        ? std::optional<ResultId>(published_it->second.result.result_id)
                        : candidate.result;
            }
        } else {
            // 非成功终态若曾 stage 过，结果必须丢弃（终审 FIX：v2.2 只在两条路径丢）。
            drop_staged_locked(tid);
        }

        record.state_ = target;
        ++record.seq_; // 只有成功提交才推进
        record.error_code_ = (target == TaskState::kSucceeded) ? "" : reason;
        record.error_message_zh_ = candidate.message.empty() ? reason : candidate.message;
        release_input_ticket_locked(record);
        ev = make_event_locked(record, record.result_id_);
        result = CommitResult{ CommitOutcome::kCommitted, target };
    }

    // ④ 通知在锁外（§10.8）：投递失败不影响可查询性（§8.7 交错 E）。
    //
    // `wait_terminal` 的唤醒也在这里：终态一旦提交就必然唤醒，否则等待方要等超时。
    // 放在 `emit_terminal` **之前**——订阅者回调里若再查 `view()`，看到的必须已经是
    // 终态；而条件变量先唤醒只是让等待线程进入"重新取视图"的队列，不会读到中间态。
    terminal_cv_.notify_all();
    if (ev.has_value() && bus_ != nullptr) {
        bus_->emit_terminal(*ev);
    }
    return result;
}

bool TaskManager::try_commit(TaskId tid, TaskState terminal, std::string_view reason)
{
    TerminalCandidate candidate;
    candidate.state = terminal;
    candidate.reason = std::string(reason);
    if (terminal == TaskState::kSucceeded) {
        // 没有 result 的成功提交一律非法；try_commit 的语义是"只提交状态"，
        // 所以成功必须走 commit_terminal 并带上 result。
        return false;
    }
    return commit_terminal(tid, candidate).is_committed();
}

bool TaskManager::is_terminal(TaskId tid) const
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = records_.find(tid);
    return it != records_.end() && is_terminal_state(it->second.state_);
}

void TaskManager::release_published(TaskId tid)
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = published_.find(tid);
    if (it == published_.end()) {
        return;
    }
    const std::uint64_t bytes = it->second.result.byte_size();
    ResourceTicket ticket = std::move(it->second.ticket);
    published_.erase(it);
    // 手动置 owns=false：这一笔由 `on_result_ref_zero` 记账（used 减、reclaimable 加），
    // 不能让 RAII 再减一次——否则同一批字节被计两次（§6.7.5 规则 1）。
    ticket.owns = false;
    ledger_.on_result_ref_zero(bytes);
}

void TaskManager::on_published_freed(std::uint64_t bytes)
{
    ledger_.on_actually_freed(bytes);
}

TaskView TaskManager::make_view_locked(const TaskRecord &record) const
{
    TaskView out;
    out.tid = record.tid;
    out.op_id = record.request.operator_id;
    out.cls = record.cls;
    out.state = record.state_;
    out.seq = record.seq_;
    out.result_id = record.result_id_;
    out.error_code = record.error_code_;
    out.error_message = record.error_message_zh_;
    out.batch = record.batch;
    out.started_monotonic_ms = record.started_monotonic_ms;
    out.enqueued_monotonic_ms = record.enqueued_monotonic_ms;
    return out;
}

std::optional<TaskView> TaskManager::view(TaskId tid) const
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = records_.find(tid);
    if (it == records_.end()) {
        return std::nullopt;
    }
    return make_view_locked(it->second);
}

bool TaskManager::wait_terminal(TaskId tid, int timeout_ms, TaskView *out)
{
    std::unique_lock<std::mutex> lock(mu_);
    // 谓词与"等待"必须看同一件事（同 `Scheduler::dispatch_loop` 的纪律）：
    // 记录消失也算"可以醒了"，否则 `erase` 之后等待方只能干等超时。
    const auto ready = [this, tid]() {
        const auto it = records_.find(tid);
        return it == records_.end() || is_terminal_state(it->second.state_);
    };
    if (timeout_ms > 0) {
        terminal_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), ready);
    }
    const auto it = records_.find(tid);
    if (it == records_.end() || !is_terminal_state(it->second.state_)) {
        // 超时 / 记录被删：**不是终态**。调用方要自己区分"还在跑"与"跑失败了"。
        return false;
    }
    if (out != nullptr) {
        *out = make_view_locked(it->second);
    }
    return true;
}

std::optional<ExecutionTask> TaskManager::snapshot(TaskId tid) const
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = records_.find(tid);
    if (it == records_.end()) {
        return std::nullopt;
    }
    const TaskRecord &record = it->second;
    ExecutionTask out;
    out.tid = record.tid;
    out.op_id = record.request.operator_id;
    out.engine_id = record.engine_id;
    out.parameters = record.request.parameters;
    out.input_refs = record.request.inputs;
    out.diagnostics = record.request.diagnostics;
    out.cache_key = record.request.cache_key;
    out.expected_output_count = 1; // 真正的路数由执行器按目录覆盖（ADR-0041）
    return out;
}

TaskState TaskManager::state_of(TaskId tid) const
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = records_.find(tid);
    return it == records_.end() ? TaskState::kCreated : it->second.state_;
}

std::vector<TaskId> TaskManager::in_state(TaskState state) const
{
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<TaskId> out;
    for (const auto &kv : records_) {
        if (kv.second.state_ == state) {
            out.push_back(kv.first);
        }
    }
    return out;
}

std::size_t TaskManager::size() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return records_.size();
}

LedgerSnapshot TaskManager::ledger_snapshot() const
{
    return ledger_.snapshot();
}

std::uint64_t TaskManager::staged_bytes() const
{
    std::lock_guard<std::mutex> lock(mu_);
    std::uint64_t bytes = 0;
    for (const auto &kv : pending_) {
        bytes += kv.second.result.byte_size();
    }
    return bytes;
}

} // namespace application
} // namespace dva
