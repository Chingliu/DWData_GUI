// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 能力/可用性/验证结论的判定实现。REQ-BRG-005（覆盖链见 dva/docs/specs/REQ-BRG-005.md）。
//
// 本文件只做**判定**，不做数据获取：操作能力由声明提供（P4 起是算子目录），
// 验证结论由金样工具/人工评审提供。bridge 不猜这两者。

#include "dva/bridge/Capability.h"

#include <algorithm>

namespace dva {
namespace bridge {

const char *availability_name(availability value) noexcept
{
    switch (value) {
    case availability::not_discovered:
        return "NOT_DISCOVERED";
    case availability::loaded:
        return "LOADED";
    case availability::ready:
        return "READY";
    case availability::op_available:
        return "OP_AVAILABLE";
    case availability::op_unavailable:
        return "OP_UNAVAILABLE";
    }
    return "<未知可用性状态>";
}

const char *validation_verdict_name(validation_verdict value) noexcept
{
    switch (value) {
    case validation_verdict::not_validated:
        return "NOT_VALIDATED";
    case validation_verdict::pass:
        return "PASS";
    case validation_verdict::degraded:
        return "DEGRADED";
    case validation_verdict::incomparable:
        return "INCOMPARABLE";
    case validation_verdict::fail:
        return "FAIL";
    }
    return "<未知验证结论>";
}

const char *execution_status_name(execution_status value) noexcept
{
    switch (value) {
    case execution_status::not_run:
        return "NOT_RUN";
    case execution_status::running:
        return "RUNNING";
    case execution_status::completed:
        return "COMPLETED";
    case execution_status::tool_error:
        return "TOOL_ERROR";
    case execution_status::artifact_missing:
        return "ARTIFACT_MISSING";
    }
    return "<未知执行状态>";
}

const char *maturity_name(maturity value) noexcept
{
    switch (value) {
    case maturity::experimental:
        return "EXPERIMENTAL";
    case maturity::preview:
        return "PREVIEW";
    case maturity::supported:
        return "SUPPORTED";
    }
    return "<未知成熟度>";
}

const char *op_decision_name(op_decision decision) noexcept
{
    switch (decision) {
    case op_decision::allow:
        return "ALLOW";
    case op_decision::degrade:
        return "DEGRADE";
    case op_decision::reject:
        return "REJECT";
    }
    return "<未知操作判定>";
}

namespace {

availability availability_from_state(lifecycle_state state) noexcept
{
    switch (state) {
    case lifecycle_state::discovered:
        return availability::not_discovered;
    case lifecycle_state::ready:
        return availability::ready;
    case lifecycle_state::draining:
    case lifecycle_state::unloaded:
    case lifecycle_state::rejected:
    case lifecycle_state::failed:
        // 这四种状态下插件都不可调用。区分它们要看 lifecycle_state 本身，
        // 不能靠 availability 一个字段表达——所以这里只报"不可用"。
        return availability::loaded;
    }
    return availability::not_discovered;
}

const op_capability *find_op(const capability_declaration &declaration, const std::string &op_id)
{
    for (const op_capability &capability : declaration.ops) {
        if (capability.op_id == op_id) {
            return &capability;
        }
    }
    return nullptr;
}

bool runtime_available(const capability_declaration &declaration, const std::string &runtime)
{
    if (runtime.empty()) {
        return true;
    }
    return std::find(declaration.available_runtimes.begin(), declaration.available_runtimes.end(),
                     runtime)
            != declaration.available_runtimes.end();
}

} // namespace

op_evaluation evaluate_op(const plugin_ref &plugin, const capability_declaration &declaration,
                          const op_requirement &requirement)
{
    op_evaluation result;

    // 1) 插件本身可用吗？不可用就不要谈操作能力。
    if (plugin.state() != lifecycle_state::ready) {
        result.decision = op_decision::reject;
        result.state = availability_from_state(plugin.state());
        result.reason = std::string("插件当前状态是 ") + lifecycle_state_name(plugin.state())
                + "，不可调用";
        return result;
    }
    result.state = availability::ready;
    // 默认放行：只有命中拒绝规则才改。若默认是 reject，下面"检查完 handle 之后
    // 看 decision 是否被改成 reject"的判断会永远成立——这是个很容易写错的坑。
    result.decision = op_decision::allow;

    // 2) 操作声明存在吗？**未知能力不得当作支持**（设计 §9.4）。
    const op_capability *capability = find_op(declaration, requirement.op_id);
    if (capability == nullptr) {
        result.decision = op_decision::reject;
        result.state = availability::op_unavailable;
        result.reason = "操作 \"" + requirement.op_id
                + "\" 没有能力声明；未知能力一律视为不支持（不得默认放行）";
        return result;
    }

    // 3) 运行时：缺必需 → 不可用；缺可选 → 降级但报告。
    if (!runtime_available(declaration, capability->required_runtime)) {
        result.state = availability::op_unavailable;
        result.decision = op_decision::reject;
        result.reason = "操作 \"" + requirement.op_id + "\" 需要运行时 \""
                + capability->required_runtime + "\"，当前环境不可用";
        return result;
    }
    if (!runtime_available(declaration, requirement.runtime)) {
        // 调用方希望用某个运行时，但环境里没有。这属于"缺可选能力"，可以降级。
        result.degradations.push_back("请求的运行时 \"" + requirement.runtime
                                      + "\" 不可用，将不使用它");
    }

    // 4) 规模上限：超过就拒绝，**不能**悄悄截断（那会把"少算了"当成功）。
    if (capability->max_samples != 0u && requirement.sample_count > capability->max_samples) {
        result.decision = op_decision::reject;
        result.state = availability::op_unavailable;
        result.reason = "请求样本数 " + std::to_string(requirement.sample_count) + " 超过操作 \""
                + requirement.op_id + "\" 的声明上限 " + std::to_string(capability->max_samples)
                + "；不允许静默截断，请分块调用";
        return result;
    }

    // 5) 声明与运行时事实的交叉核对：**以运行时事实为准**（设计 §9.4）。
    // 声明说"支持取消"、运行时却没有取消通道，说明这份声明已经漂移；
    // 此时既不能按声明放行，也不能静默忽略——要降级/拒绝并留下原因。
    const bool declared_cancel = capability->supports_cancel;
    const bool runtime_cancel = plugin.info().has_cancel_channel;
    const bool effective_cancel = declared_cancel && runtime_cancel;
    if (declared_cancel && !runtime_cancel) {
        result.degradations.push_back(
                "声明支持取消，但运行时没有取消通道（以运行时事实为准；声明需修正）");
    }

    // 6) 可选/必需能力。缺必需 → reject；缺可选 → degrade 并逐条记原因。
    auto handle = [&](bool supported, bool required, const char *label) {
        if (supported) {
            return;
        }
        if (required) {
            result.decision = op_decision::reject;
            result.reason =
                    std::string("操作 \"") + requirement.op_id + "\" 缺少必需能力：" + label;
            return;
        }
        result.degradations.push_back(std::string("缺少可选能力：") + label
                                      + "（将按不支持处理，不得对用户声称支持）");
    };

    handle(effective_cancel, requirement.require_cancel, "取消");
    if (result.decision == op_decision::reject) {
        result.state = availability::op_unavailable;
        return result;
    }
    handle(capability->supports_progress, requirement.require_progress, "进度报告");
    if (result.decision == op_decision::reject) {
        result.state = availability::op_unavailable;
        return result;
    }
    handle(capability->thread_safe, requirement.require_thread_safety, "并发调用（线程安全）");
    if (result.decision == op_decision::reject) {
        result.state = availability::op_unavailable;
        return result;
    }

    // 7) 结论：有降级项就是 DEGRADE（可跑但必须报告），否则 ALLOW。
    if (!result.degradations.empty()) {
        result.decision = op_decision::degrade;
        result.reason = "可执行，但存在 " + std::to_string(result.degradations.size())
                + " 项能力缺失（已逐条记录）";
    } else {
        result.decision = op_decision::allow;
        result.reason.clear();
    }
    result.state = availability::op_available;
    return result;
}

capability_report build_report(const plugin_ref &plugin, const capability_declaration &declaration,
                               const validation_record &validation)
{
    capability_report report;
    const plugin_info info = plugin.info();
    report.plugin_id = info.manifest_id.empty() ? info.module_id : info.manifest_id;
    report.plugin_version = info.module_version;
    report.stage = plugin.stage();
    report.state = availability_from_state(plugin.state());
    report.ops = declaration.ops;

    // 验证维度原样搬运，**不做任何"看起来更好"的加工**。
    report.verdict = validation.verdict;
    report.execution = validation.execution;
    report.level = validation.level;
    report.scope = validation.scope;
    report.evidence_id = validation.evidence_id;
    return report;
}

bool is_numerically_trusted(const capability_report &report) noexcept
{
    // 只有"跑过且通过（含批准的降级）"才算可信。
    // NOT_VALIDATED / INCOMPARABLE / FAIL / TOOL_ERROR / ARTIFACT_MISSING 全部排除。
    const bool verdict_ok = report.verdict == validation_verdict::pass
            || report.verdict == validation_verdict::degraded;
    return verdict_ok && report.execution == execution_status::completed;
}

std::string summarize(const capability_report &report)
{
    std::string text = report.plugin_id;
    if (!report.plugin_version.empty()) {
        text += " " + report.plugin_version;
    }
    text += "：可用性=";
    text += availability_name(report.state);
    text += "，验证=";
    text += validation_verdict_name(report.verdict);
    text += "（执行=";
    text += execution_status_name(report.execution);
    text += "），成熟度=";
    text += maturity_name(report.level);

    if (!is_numerically_trusted(report)) {
        // 这句是**必须**出现的：可用不等于可信。少写这一句，UI 就会把"能调"
        // 显示成"已验证"。
        text += "；数值未经验证，不得据此声称结果可信";
    } else if (!report.scope.empty()) {
        text += "；验证范围=" + report.scope;
    }
    return text;
}

} // namespace bridge
} // namespace dva
