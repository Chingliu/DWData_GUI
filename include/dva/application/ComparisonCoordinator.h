// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 对比协调器 M7（P5-S5-02，对应 P5 详细设计 §3.6 / §10.7 / ADR-P5-F、F-10 / F-36 / SC-07 / SC-08）
//
// ## 它存在的理由：`kind` 决定**任务形态**，不只是决定校验
//
// 旧系统的"对比"是两个单通道分析并排显示（`FormRTA.cs:1926-1951` 的 `FileDB()`
// 函数体全是注释）。所以"对比"在旧系统里**没有对象**——没有 `ComparisonId`，
// 没有"这两张图是同一个对比的两侧"这个事实，也就无法回答"其中一侧失败了算什么"。
//
// 新系统把 `kind` 提到一等位置，三种 kind 的任务形态**互不相同**：
//
// | kind | 任务形态 | 为什么 |
// |---|---|---|
// | `kAcrossChannels` | **1 个多输入任务** | 轴心轨迹是两路信号的**联合**轨迹；拆成两个任务各自只是两条时域波形，根本算不出轨迹 |
// | `kAcrossRuns` | **2 个任务** | P4 的 I-1 要求同一 `AnalysisTask` 的输入同属一个 `TestRun`；合并会破坏输入指纹与可追溯性 |
// | `kAcrossParameters` | **2 个任务** | 同输入不同参数，两次独立计算 |
//
// 把三种形态"统一成两个任务"是 v2.0 的错误（`kAcrossChannels` 会算错），
// 把三种"统一成一个任务"会违反 I-1。**没有统一形态**。
//
// ## 它不拥有任务生命周期
//
// 与 `BatchCoordinator` 同一条纪律：协调器只提交、计数、判终态。要叫停子任务
// 必须由调用方执行——替别人改终态会让"终态唯一"（I-01）出现第二个写入者。
// 所以两侧提交只成功一个时，`StartResult` 把已提交那个 task id 放进 `orphans`，
// **由调用方去叫停**，而不是协调器假装它不存在。
//
// ## `length_mismatch` 不是 M5 的错误码
//
// A.7.7 把 M5 的 `SubmitError.code` 定成**封闭的 8 个**。两侧长度不一致是
// **M7 的组合约束**（`kAcrossChannels` 要求两路可逐点配对），不是 M5 的输入
// 校验失败——M5 单看每一路都合法。所以它出现在 M7 自己的 `error_code` 里，
// 不去污染那 8 个码。
//
// ## 为什么长度不一致只拒绝、不做"按声明对齐"//
// §11.3 的 SC-08 ④ 写的是"必须 `Rejected(LengthMismatch)` **或**按声明对齐"。
// 本实现选**第一条**，理由：`kAcrossChannels` 的对齐策略只有
// `sample_index` / `time_origin` 两种，它们解决的是"起点/采样率不同"，
// **不解决**"1576 点 vs 7 679 999 点"这种量级差异——真要配平只能截断，
// 而截断正是 SC-08 ④ 明令禁止的动作（"不得静默截到较短者"）。
// 与其实现一个只会被用来截断的策略，不如直接拒绝。
//
// ## 消费方的**唯一**入口判据是 `complete`
//
// `ComparisonResult.complete == false` 时，`left_result_id` / `right_result_id`
// 任何一个非零都只表示"那一侧算完了"，**不表示可以拿来比**。对比对象在
// 任一侧失败时不出图，但那一侧的结果仍在结果存储里可单独查询——两者是
// 独立事实（与 `archive_state` / `terminal_state` 正交是同一条纪律）。

#pragma once

#include "dva/application/Comparison.h"
#include "dva/application/Request.h"
#include "dva/application/RunRepository.h"
#include "dva/application/TaskStateMachine.h"
#include "dva/application/Types.h"

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace dva {
namespace application {

/// 提交一个对比子任务。返回 `ok=false` 时 `error_code` 取自 M5 的 8 个稳定码。
struct ComparisonSubmitResult
{
    bool ok = false;
    TaskId task_id = 0;
    std::string error_code;
    std::string error_message;
};

class ComparisonCoordinator
{
public:
    using SubmitFn = std::function<ComparisonSubmitResult(const AnalysisRequest &)>;
    /// 对比终态提交（只调用一次）。
    using TerminalFn = std::function<void(const ComparisonResult &)>;

    ComparisonCoordinator(IRunRepository &repo, SubmitFn submit);

    void set_on_terminal(TerminalFn fn);

    struct StartResult
    {
        bool ok = false;
        ComparisonId id = 0;
        /// `ok` 时的骨架（`complete == false`，`children` 已填）。
        ComparisonResult result;
        std::string error_code;
        std::string error_message;
        /// **已提交、但整个对比已放弃**的子任务。调用方必须去叫停它们。
        /// 非空只可能出现在 `ok == false` 的路径上——那是"回滚到一半"的
        /// 如实记录，不是泄漏。
        std::vector<TaskId> orphans;
    };

    /// 校验 → 解析区间 → 按 kind 分岔提交。失败时**不留下半个对比**
    /// （已提交的子任务进 `orphans`，由调用方取消）。
    StartResult start(const ComparisonPlan &plan);

    /// 子任务终结通知（可来自任意线程）。重复通知幂等。
    ///
    /// `result_id` 只在成功时有意义（0 = 没有结果）。它让 `ComparisonResult`
    /// 能引用两侧结果而不必让 M7 去持有结果存储（P7 才落库）。
    void on_child_terminal(TaskId task_id, TaskState state, ResultId result_id = 0,
                           std::string error_code = {}, std::string error_message = {});

    bool find(ComparisonId id, ComparisonResult *out) const;
    std::size_t live() const;

private:
    struct Record
    {
        ComparisonPlan plan;
        ComparisonResult result;
        /// `children` 的顺序是**提交顺序**（左、右），不是终结到达顺序。
        /// `first_failure` 按这个顺序取——按到达顺序取会让"哪一侧先报错"
        /// 变成调度决定的随机量，同一份输入两次跑给出不同的 `failure_code`。
        std::vector<TaskId> children;
        std::map<TaskId, TaskState> states;
        std::map<TaskId, ResultId> result_ids;
        std::map<TaskId, std::string> failure_codes;
        std::map<TaskId, std::string> failure_messages;
        bool terminal_committed = false;
    };

    /// 一侧的解析结果：能提交时给出 `InputRange`，不能时给出错误码。
    struct ResolvedSide
    {
        bool ok = false;
        InputRange range;
        std::string error_code;
        std::string error_message;
    };

    /// "提交还没返回、终态先到"的暂存条目。
    ///
    /// 这不是理论情形：`submit()` 只是入队，执行在 worker 线程上。一个秒失败的
    /// 请求完全可能在 `start()` 还没登记 `children` 之前就终结。丢弃那条通知会
    /// 让对比永远等不到终结（挂在 `kRunning`，UI 上表现为"对比一直转圈"）。
    ///
    /// 名字不叫 `PendingTerminal`：那个名字已被 `EventBus.h` 占用（GATE-P5-17
    /// 抓到过——同一份代码里两个同名不同类型，谁同时 include 谁就编译冲突）。
    struct StashedTerminal
    {
        TaskState state = TaskState::kCreated;
        ResultId result_id = 0;
        std::string code;
        std::string message;
    };

    ResolvedSide resolve_side(const InputRef &ref) const;

    void commit_terminal_locked(Record &record, std::vector<ComparisonResult> *pending);
    /// 把一条终态写进记录（幂等）。`start()` 回放暂存与 `on_child_terminal`
    /// 都走它——两处各写一遍必然有一天只改了一处。
    static void apply_terminal_locked(Record &record, TaskId task_id, TaskState state,
                                      ResultId result_id, std::string error_code,
                                      std::string error_message);
    static AnalysisRequest make_request(const ComparisonPlan &plan, const ParameterSet &params,
                                        const std::vector<InputRef> &inputs, RequestId request_id);

    IRunRepository &repo_;
    SubmitFn submit_;
    TerminalFn on_terminal_;

    mutable std::mutex mu_;
    ComparisonId next_comparison_id_ = 0;
    RequestId next_request_id_ = 0;
    std::map<ComparisonId, Record> comparisons_;
    std::map<TaskId, ComparisonId> task_to_comparison_;
    /// 暂存表。**有上限**（见 `.cpp` 的 `kMaxPendingTerminals`）：调用方若把
    /// 别人的 task 终态也喂进来，无上限的表会随运行时长无限增长。
    std::map<TaskId, StashedTerminal> pending_terminals_;
};

} // namespace application
} // namespace dva
