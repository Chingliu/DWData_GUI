// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 任务管理与终态仲裁（P5-S1-02 / S1-03 / S1-04，对应 P5 详细设计 §10.8、§8.7、A.7.4、A.7.6）
//
// ## 一条纪律：只有这里能写状态
//
// §5.2 的职责划分是"状态机只管转换；TaskManager 管身份与生命周期；
// TerminalArbiter 在同步边界内提交唯一终态"。旧系统的 `DataAnalyseFlag` 永久死锁
// 与 `currentTestItemIndex` 竞态，本质都是"没有单一权威的终态与状态写入路径"。
// 所以 `TaskRecord::state` 是 private 的——只有 `commit_terminal()` 能改它。
//
// ## 三件事必须在同一个临界区里（§8.7 ③）
//
// `promote`（结果进入可查询集合）+ `t.state = …` + `t.seq++`。
// 拆开就会出现"看得到结果但状态是 Cancelled"或"显示 Succeeded 却查不到"的窗口，
// 而这两个窗口一旦被外部观察到就无法撤回（`discard` 撤不掉"已经有人看见了"）。
//
// ## 五条拒绝路径都要归还额度（F-32 / F-54 ④）
//
// `kAlreadyTerminal` / `kIllegalTransition` / `kNotValidated` / 非成功终态 /
// 发布失败——**每一条**都调 `drop_staged()`。v2.2 的 `NotValidated` 分支直接
// `return`，`kCandidateOutput` 就永久泄漏了，而且泄漏是静默的。

#pragma once

#include "dva/application/EventBus.h"
#include "dva/application/Request.h"
#include "dva/application/Resource.h"
#include "dva/application/Result.h"
#include "dva/application/TaskStateMachine.h"
#include "dva/application/Types.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DiagnosticsSink.h"
#include "dva/application/ports/ResultStore.h"

#include <cstdint>
#include <condition_variable>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dva {
namespace application {

/// 任务记录（§A.7.4）。**唯一**持有 `ResourceTicket` 的地方。
///
/// `state` / `seq` 是 private：只有 `TaskManager::commit_terminal` 能改。
/// 这不是封装洁癖——§5.2 明写"禁止各模块直接写状态字段"。
class TaskRecord
{
public:
    TaskRecord() = default;
    TaskRecord(TaskRecord &&) = default;
    TaskRecord &operator=(TaskRecord &&) = default;
    TaskRecord(const TaskRecord &) = delete;
    TaskRecord &operator=(const TaskRecord &) = delete;

    TaskId tid = 0;
    AnalysisRequest request;
    std::vector<InputRange> ranges;
    std::optional<BatchId> batch;
    TaskClass cls = TaskClass::kBatch;
    std::string engine_id = "engine.m2c";
    std::uint64_t reserved_bytes = 0;
    std::int64_t started_monotonic_ms = 0; // `start()` 的时刻，供 running_ms 计算
    /// 入队时刻（`enqueue()` 成功那一刻的单调毫秒）。`started - enqueued` 就是
    /// **排队等待时长**——没有它，"交互任务等待上界"这条判据无法计算，只能写成
    /// "尽可能实时"这种永远不会红的句子。
    std::int64_t enqueued_monotonic_ms = 0;
    bool cancellable = false;

    /// 输入额度票（`kQueuedReserve` → `kExecInput`）。终态提交时释放。
    ResourceTicket ticket;

    TaskState state() const { return state_; }
    std::uint64_t seq() const { return seq_; }
    std::optional<ResultId> result_id() const { return result_id_; }
    const std::string &error_code() const { return error_code_; }

    /// 已运行时长（毫秒）。`now_ms` 由调用方从**单调时钟**取——不在这里读时钟，
    /// 因为记录本身不知道时钟来源，而"每条记录各读一次时钟"会让同一批快照
    /// 出现互相矛盾的时间。未启动或时间倒退时返回 0。
    std::uint64_t running_ms(std::int64_t now_ms) const
    {
        if (started_monotonic_ms == 0 || now_ms <= started_monotonic_ms) {
            return 0;
        }
        return static_cast<std::uint64_t>(now_ms - started_monotonic_ms);
    }

private:
    friend class TaskManager;
    TaskState state_ = TaskState::kCreated;
    std::uint64_t seq_ = 0;
    std::optional<ResultId> result_id_;
    std::string error_code_;
    std::string error_message_zh_;
};

/// 可拷贝的任务视图（查询用）。`TaskRecord` 含 move-only 的票，不能直接外发。
struct TaskView
{
    TaskId tid = 0;
    OperatorId op_id;
    TaskClass cls = TaskClass::kBatch;
    TaskState state = TaskState::kCreated;
    std::uint64_t seq = 0;
    std::optional<ResultId> result_id;
    /// **非成功终态的原因码**，不只是"错误码"：`Succeeded` 时为空，
    /// `Failed` 时是稳定错误码（`engine_error` / `no_result` / `internal_error`…），
    /// `Cancelled` / `TimedOut` 时是原因（`shutdown` / `user` / `timeout`）。
    /// 名字沿用 A.7.4 的 `error_code`，但语义是"终态原因"，否则 UI 要为一个字段
    /// 准备两套读法。取值集合由调用方给，仲裁者只负责**不丢**。
    std::string error_code;
    /// 具体原因（可空）。见 `TerminalCandidate::message`。
    std::string error_message;
    std::optional<BatchId> batch;
    /// `start()` 的单调时刻。关闭流程要报"卡了多久"（`BlockedTask::running_ms`），
    /// 没有它那一列只能恒填 0——一列恒为 0 的字段等于没有。
    std::int64_t started_monotonic_ms = 0;
    /// `enqueue()` 的单调时刻（0 = 从未入队）。`started - enqueued` = 排队时长。
    std::int64_t enqueued_monotonic_ms = 0;
};

/// M10 的**只读快照**（§A.7.4）。不拥有资源、不跨调用存活。
struct ExecutionTask
{
    TaskId tid = 0;
    OperatorId op_id;
    std::string engine_id;
    ParameterSet parameters;
    /// 输入缓冲。S1 用深拷贝的 `vector<double>`；S2 换成 `SampleView` 非拥有视图
    /// （`dva/domain/SampleView.h` 已就位，但那时才有真实 reader）。
    std::vector<std::vector<double>> inputs;
    std::uint32_t expected_output_count = 1;

    /// 输入**引用**（ADR-0041）。执行器要据此从 `IRunRepository` 取样本，并把
    /// `test_run_id` / `channel_id` / 区间写进 `ValidationContext`——否则结果
    /// 无法追溯到"算的是哪个文件的哪一段"。
    ///
    /// 来源唯一：`TaskManager::create()` 收到的 `AnalysisRequest::inputs`。
    /// 不在执行器里挂旁表：旁表是第二个事实源，重试与重放都会错配。
    std::vector<InputRef> input_refs;

    /// 请求级诊断（见 `AnalysisRequest::diagnostics`）。执行器把它们并入
    /// `ValidationContext::diagnostics`，于是"路由回退"这类事实会随结果一起留下。
    std::vector<domain::Diagnostic> diagnostics;

    /// 结果缓存键（S2）。执行器原样搬进 `ValidationContext`，再由组装器写进结果。
    /// **执行器不解释它**：键的语义属于提交侧，执行器只负责不丢。
    std::string cache_key;
};

// ---------------------------------------------------------------- 暂存与提交

enum class StageOutcome { kStaged, kRejected };

/// §A.7.6。两个枚举是**顶层名字**（不嵌套）：嵌套会让文档里出现两个同名类型，
/// 而 A.0 的"同名即缺陷"无法区分"嵌套作用域同名"与"真的定义了两遍"（终审 FIX-13e）。
struct StageResult
{
    StageOutcome kind = StageOutcome::kRejected;
    std::string reject_reason; // "resource_exhausted"
    explicit operator bool() const { return kind == StageOutcome::kStaged; }
};

enum class CommitOutcome { kCommitted, kAlreadyTerminal, kIllegalTransition, kNotValidated };

struct CommitResult
{
    CommitOutcome kind = CommitOutcome::kIllegalTransition;
    TaskState committed_state = TaskState::kCreated;
    bool is_committed() const { return kind == CommitOutcome::kCommitted; }
};

/// M8 的输入（§A.7.6）。`state` **必须是终态**；`result` 仅 `kSucceeded` 可非空。
struct TerminalCandidate
{
    TaskState state = TaskState::kSucceeded;
    std::optional<ResultId> result;
    std::string reason; // 稳定码
    /// 给人看的具体原因（引擎原文、异常 `what()`）。可空。
    ///
    /// 与 `reason` 分开的理由：`reason` 是**判据**（UI 与测试按它断言），
    /// 它必须稳定；引擎原文是**线索**，措辞随版本变。混成一个字段之后，
    /// 要么判据不稳（测试跟着引擎文案飘），要么线索丢失（只剩 `invalid_value`，
    /// 而"转速非单调"和"数据太短"都是它）。
    std::string message;
};

struct CancelResult
{
    bool accepted = false;
    std::string
            code; // "cancel_accepted" | "unsupported_capability" | "already_terminal" | "not_running"
};

/// 唯一允许提交终态的入口（§A.5 / ADR-P5-G）。它只提交**状态**；
/// 结果可见性由 `promote` 在同一个临界区内一并完成。
struct TerminalArbiter
{
    virtual ~TerminalArbiter() = default;
    virtual bool try_commit(TaskId tid, TaskState terminal, std::string_view reason) = 0;
    virtual bool is_terminal(TaskId tid) const = 0;
};

// ---------------------------------------------------------------- TaskManager

class TaskManager final : public TerminalArbiter
{
public:
    /// 三个**必填**依赖用引用而不是指针：装配漏了就在编译期报错，而不是运行期
    /// 静默什么都不做（"忘了注入"在 P4 出现过一次，代价是整层测试假绿）。
    /// `bus` / `diag` 可空——纯状态机单测不需要它们。
    TaskManager(ResourceLedger &ledger, IClock &clock, IResultStore &store, EventBus *bus = nullptr,
                IDiagnosticsSink *diag = nullptr);

    /// 建任务并**预留输入额度**。`reserve_bytes` 是 M5 的估算（§6.7.1）。
    /// 预留失败返回 0（`TaskId == 0` 恒表示"没建"）。
    TaskId create(AnalysisRequest request, TaskClass cls, std::optional<BatchId> batch,
                  std::uint64_t reserve_bytes, bool cancellable = false);

    /// `Created → Queued`。任务不存在或状态不对返回 false。
    bool enqueue(TaskId tid);

    /// 回滚一条**尚未入队**的任务（§10.5 第 6 步：`enqueue` 失败 → `erase`）。
    ///
    /// 为什么必须有它：`create` 与 `enqueue` 之间有一个窗口，`enqueue` 失败时
    /// 记录已经存在、票已经占用。不删的话这条记录会永远停在 `Created`，
    /// 而关闭流程（§7.5 第 6 步）会把它当成"在途任务"等下去——一个从未
    /// 排队的任务把整个关闭流程拖到期限。
    ///
    /// **只允许删非终态、且不在 pending/published 里的记录**。已进入终态的
    /// 任务删掉会破坏"终态唯一"的可查性（事件已经发出去了，记录却没了）。
    /// 违反这两条返回 false，且**不做任何修改**。
    bool erase(TaskId tid);

    /// `Queued → Running`，并把输入票从 `kQueuedReserve` 转到 `kExecInput`。
    bool start(TaskId tid);

    /// 取消请求。**不是终态**：`kCancelRequested` 只表示"后端接受了取消请求"。
    /// 不可取消的算子在这里被拒，**不改终态**（§5.4），并记一条诊断。
    CancelResult request_cancel(TaskId tid);

    /// 暂存候选结果（§8.7 ②）：结果只对仲裁者可见，`query()` 查不到。
    StageResult stage(TaskId tid, AnalysisResult result);

    /// 仲裁 + 可见性（§8.7 ③）。三条拒绝路径都归还 `kCandidateOutput` 额度。
    CommitResult commit_terminal(TaskId tid, TerminalCandidate candidate);

    /// 丢弃暂存（幂等；`promote` 之后是空操作，§8.7 规则 3.1）。
    void drop_staged(TaskId tid);

    /// 已发布结果引用归零（§6.7.5）：`used[kPublishedResult]` 减、`reclaimable` 加。
    /// **必须**与 `on_published_freed` 成对：前者是"逻辑上释放"，后者是"物理上归还"。
    void release_published(TaskId tid);

    /// 物理释放完成（安全点）：`reclaimable` 减。S1 没有延迟释放，故紧随上一条调用。
    void on_published_freed(std::uint64_t bytes);

    // ---- TerminalArbiter ------------------------------------------------
    bool try_commit(TaskId tid, TaskState terminal, std::string_view reason) override;
    bool is_terminal(TaskId tid) const override;

    // ---- 查询 -----------------------------------------------------------
    std::optional<TaskView> view(TaskId tid) const;

    /// 阻塞等到终态（或超时 / 任务消失）。返回 true 时 `out` 是终态视图。
    ///
    /// **为什么放在 TaskManager 而不是让调用方轮询**：轮询要么太密（空转 CPU）、
    /// 要么太疏（交互路径多等一个周期）。终态提交点本来就在这里，加一个条件变量
    /// 是零成本的；而"每个调用方自己写一个 sleep 循环"必然出现不同的超时语义。
    ///
    /// `timeout_ms <= 0` 表示只查一次不等待。**超时不是失败**：调用方要自己区分
    /// "还没跑完"与"跑失败了"（`TaskView::state`）。
    bool wait_terminal(TaskId tid, int timeout_ms, TaskView *out);
    std::optional<ExecutionTask> snapshot(TaskId tid) const;
    TaskState state_of(TaskId tid) const;
    std::vector<TaskId> in_state(TaskState state) const;
    std::size_t size() const;

    /// 账本快照（F-48 的 `before == after` 断言用它）。
    LedgerSnapshot ledger_snapshot() const;
    /// 暂存区当前字节数（诊断用）。
    std::uint64_t staged_bytes() const;

private:
    /// 把记录映射成可外发的视图。**调用方必须已持锁**（记录含 move-only 的票）。
    /// 抽出来是为了让 `view()` 与 `wait_terminal()` 用同一份映射——两份手写映射
    /// 迟早在某个新字段上分叉，而症状是"查询看得到、等待看不到"。
    TaskView make_view_locked(const TaskRecord &record) const;

    /// `promote`：候选输出 → 已发布结果。**调用方必须已持锁**（§6.7.5 的前置条件）。
    bool promote_locked(TaskId tid);
    void drop_staged_locked(TaskId tid);
    void release_input_ticket_locked(TaskRecord &record);
    TerminalEvent make_event_locked(const TaskRecord &record,
                                    std::optional<ResultId> result_id) const;

    ResourceLedger &ledger_;
    IClock &clock_;
    IResultStore &store_;
    EventBus *bus_ = nullptr;
    IDiagnosticsSink *diag_ = nullptr;

    mutable std::mutex mu_;
    /// 终态提交 / 记录被删时通知（`wait_terminal`）。与 `mu_` 配对使用。
    std::condition_variable terminal_cv_;
    TaskId next_tid_ = 1;
    std::map<TaskId, TaskRecord> records_;

    struct PendingEntry
    {
        AnalysisResult result;
        ResourceTicket ticket;
        bool validated = true;
    };
    /// `pending[tid]`：`stage` 建立，`promote` 或 `drop_staged` 清除（清后为空操作）。
    std::map<TaskId, PendingEntry> pending_;
    /// `published[tid]`：`promote` 建立；引用归零后由调用方 `release_published()`。
    std::map<TaskId, PendingEntry> published_;
};

} // namespace application
} // namespace dva
