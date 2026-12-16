// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 对比分析（P5-S0-10，对应 P5 详细设计 §3.6 / ADR-P5-F）
//
// 旧系统的"对比"其实是两个单通道分析并排显示（`FileDB()` 函数体全是注释，
// 文件对比未实现）。新系统把它建模为**跨 TestRun 的组合**：
//   kAcrossChannels → 1 个多输入任务（轴心轨迹是联合轨迹，不是两张图）
//   kAcrossRuns     → 2 个任务（P4 I-1 禁止两个 run 进同一任务）
// **禁止**把两个文件的样本拼进一个 `AnalysisTask`——那会破坏输入指纹与可追溯性。

#pragma once

#include "dva/application/Request.h"
#include "dva/application/Types.h"

#include <cstdint>
#include <string>
#include <vector>

namespace dva {
namespace application {

enum class ComparisonKind {
    kAcrossRuns = 0, // 两个不同 TestRun（文件对比）—— left.run != right.run
    kAcrossChannels = 1, // 同一 TestRun 的两个通道（轴心轨迹、通道对比）
    kAcrossParameters = 2, // 同一输入、不同参数（如两种窗长）
};

struct ComparisonSide
{
    InputRef input;
    std::string label_zh; // 图上显示名（如"3 号测点"）

    /// 该侧覆盖的参数。**空 = 用 `ComparisonPlan::params`**。
    ///
    /// 为什么需要它（DEV-014）：设计 §3.6 的 `ComparisonPlan` 只有**一个**
    /// `ParameterSet`，而 `kAcrossParameters` 的定义是"同一输入、**不同参数**
    /// （如两种窗长）"。只有一个参数集时，两侧会提交两个**完全相同**的请求，
    /// 算出来的东西一模一样——"对比"退化成"同一件事做两遍"。
    ///
    /// 所以按侧补一个覆盖字段（加法扩展，不改任何既有字段语义）。
    /// `kAcrossChannels` 是单任务多输入，只有一套参数，两侧都不许填（见
    /// `validate_comparison_plan`）。
    ParameterSet params_override;
};

struct ComparisonPlan
{
    ComparisonId comparison_id = 0;
    ComparisonKind kind = ComparisonKind::kAcrossRuns;
    ComparisonSide left;
    ComparisonSide right;
    std::string alignment_policy; // "sample_index" | "time_origin" | ""（必须显式声明）
    OperatorId operator_id;
    ParameterSet params;
};

struct ComparisonResult
{
    ComparisonId comparison_id = 0;
    ComparisonKind kind = ComparisonKind::kAcrossRuns;
    bool complete = false; // 任一侧失败 → false，且整体 Failed，不得输出"半边对比"
    std::string alignment_policy; // 实际使用的对齐策略（回写，便于追溯）
    InputRange left_range;
    InputRange right_range;

    /// 两侧的 run / task / result 身份（SC-07 断言 ②："明确引用两个 `run_id`
    /// 与两个 `task_id`"）。`kAcrossChannels` 时两侧共用**同一个**任务——
    /// 那是多输入算子的正常形态，不是"半边"。
    ///
    /// `left_task == 0` 表示这一侧从未提交（另一侧提交失败后回滚），
    /// 那时 `complete` 必为 false 且 `failure_code` 非空。
    TestRunId left_run = 0;
    TestRunId right_run = 0;
    TaskId left_task = 0;
    TaskId right_task = 0;
    /// 成功侧的结果 id；0 = 没有结果（失败/未提交）。
    ResultId left_result_id = 0;
    ResultId right_result_id = 0;

    std::vector<TaskId> children; // kAcrossRuns 时两个；kAcrossChannels 时一个
    std::string failure_code; // 空 = 无失败
    std::string failure_message_zh;
};

/// 提交前的 `kind × 关系` 校验（§3.6 规则表）。返回空串表示通过，否则是稳定错误码。
/// 不允许"自动改判成另一种 kind"——F-36 就是构造这个场景。
std::string validate_comparison_plan(const ComparisonPlan &plan);

} // namespace application
} // namespace dva
