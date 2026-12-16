// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 对比请求校验（P5-S0-10，对应 P5 详细设计 §3.6 / F-36）
//
// 校验路径按 kind 分岔，**不允许"一套校验糊过去"**，也不允许把 kind 自动改判成
// 另一种（F-36 断言的就是"必须 InvalidRequest，不得自动改判"）。

#include "dva/application/Comparison.h"

namespace dva {
namespace application {

std::string validate_comparison_plan(const ComparisonPlan &plan)
{
    switch (plan.kind) {
    case ComparisonKind::kAcrossRuns:
        // 文件对比：两侧必须来自不同 TestRun。同一个 run 说"跨 run"是请求自相矛盾。
        if (plan.left.input.run == plan.right.input.run) {
            return submit_code::kInvalidRequest;
        }
        if (plan.alignment_policy.empty()) {
            return submit_code::kAlignmentPolicyMissing;
        }
        return {};

    case ComparisonKind::kAcrossChannels:
        // 通道对比/轴心轨迹：同一 run 的两个不同通道，且必须是**单任务多输入**。
        if (plan.left.input.run != plan.right.input.run) {
            return submit_code::kInvalidRequest;
        }
        if (plan.left.input.channel == plan.right.input.channel) {
            return submit_code::kInvalidRequest;
        }
        // 单任务多输入只有**一套**参数。某一侧填了覆盖就说明调用方以为
        // "两侧各算各的"——那是 `kAcrossRuns` / `kAcrossParameters` 的形态，
        // 不是这一种。静默忽略覆盖会让"我明明设了不同窗长"变成一句假话。
        if (!plan.left.params_override.empty() || !plan.right.params_override.empty()) {
            return submit_code::kInvalidRequest;
        }
        if (plan.alignment_policy.empty()) {
            return submit_code::kAlignmentPolicyMissing;
        }
        return {};

    case ComparisonKind::kAcrossParameters:
        // 同 run 同 channel、参数不同：对齐策略不需要（同一输入）。
        if (plan.left.input.run != plan.right.input.run
            || plan.left.input.channel != plan.right.input.channel) {
            return submit_code::kInvalidRequest;
        }
        return {};
    }
    return submit_code::kInvalidRequest;
}

} // namespace application
} // namespace dva
