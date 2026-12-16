// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
#pragma once

// dva::bridge —— 能力、可用性与数值验证状态（P2-S5）。
// REQ-BRG-005（覆盖链见 dva/docs/specs/REQ-BRG-005.md）。
//
// 为什么必须拆成独立维度：一个 `enabled` 或 `trusted` 布尔值无法同时表达
//   "这个插件现在能调" / "这个算子在这个平台上可用" / "它的输出数值可信吗" /
//   "它是实验阶段还是正式支持"。
// 把它们揉在一起，最典型的后果是 UI 把"自检通过"显示成"已验证"，
// 于是用户以为算法结果可信——这正是 QUALITY-STATUS 要防的事。
//
// 词汇来源唯一：`dva/docs/architecture/QUALITY-STATUS.md`（DVA-QUALITY-STATUS-001）。
// 本文件的枚举名必须与那份文档逐字一致，由 `tools/check_quality_vocab.py` 强制。
// 新增状态必须先改规范，再改这里——反过来就是第二事实源。

#include "dva/bridge/PluginHost.h"

#include <cstdint>
#include <string>
#include <vector>

namespace dva {
namespace bridge {

// ---------------------------------------------------------------- 四个独立维度

// 维度 1：运行时可用性（QUALITY-STATUS §1.1）。
// 注意 LOADED 与 READY 分开：库加载成功不等于"能调"（初始化/自检可能没过）。
enum class availability : std::uint32_t {
    not_discovered = 0,
    loaded = 1,
    ready = 2,
    op_available = 3,
    op_unavailable = 4,
};

// 维度 2：验证结论（QUALITY-STATUS §2）。**不是**成熟度，也**不是**可用性。
enum class validation_verdict : std::uint32_t {
    not_validated = 0,
    pass = 1,
    degraded = 2,
    incomparable = 3,
    fail = 4,
};

// 维度 3：验证执行状态（QUALITY-STATUS §3）。工具错误不等于算法失败。
enum class execution_status : std::uint32_t {
    not_run = 0,
    running = 1,
    completed = 2,
    tool_error = 3,
    artifact_missing = 4,
};

// 维度 4：成熟度（QUALITY-STATUS §4）。不是验证结论。
enum class maturity : std::uint32_t {
    experimental = 0,
    preview = 1,
    supported = 2,
};

const char *availability_name(availability value) noexcept;
const char *validation_verdict_name(validation_verdict value) noexcept;
const char *execution_status_name(execution_status value) noexcept;
const char *maturity_name(maturity value) noexcept;

// ---------------------------------------------------------------- 操作级能力

// 能力必须挂在**具体操作**上：插件级声明"支持取消"不能推出每个算子都可取消；
// 一个算子线程安全也不能推出整个插件可并发调用（设计 §9.3）。
struct op_capability
{
    std::string op_id;
    bool supports_cancel = false;
    bool supports_progress = false;
    bool thread_safe = false; // 同一实例可并发调用
    std::uint64_t max_samples = 0; // 0 = 未声明上限（不等于无限，见 evaluate_op）
    std::string required_runtime; // 空 = 无额外运行时要求
    std::string input_constraint; // 人类可读；不参与判定
    std::string output_shape; // 人类可读；不参与判定
    std::string known_limits; // 已知限制，必须能显示给用户
};

// 调用方本次要什么。缺省全 false / 0，表示"不要求"。
struct op_requirement
{
    std::string op_id;
    bool require_cancel = false;
    bool require_progress = false;
    bool require_thread_safety = false;
    std::uint64_t sample_count = 0;
    std::string runtime; // 本次需要的运行时（可空）
};

// 插件侧声明（P2 由夹具/测试提供；P4 起由算子目录提供）。
struct capability_declaration
{
    std::vector<op_capability> ops;
    std::vector<std::string> available_runtimes; // 当前环境实际可用的运行时
};

enum class op_decision : std::uint32_t {
    allow = 0, // 全部满足
    degrade = 1, // 缺的是**可选**能力：可以跑，但必须报告缺失
    reject = 2, // 缺的是**必需**能力：不许跑，且要说明原因
};

const char *op_decision_name(op_decision decision) noexcept;

struct op_evaluation
{
    op_decision decision = op_decision::reject;
    availability state = availability::op_unavailable;
    std::string reason; // 拒绝/降级都必须有原因（不得静默跳过）
    std::vector<std::string> degradations; // 逐条列出缺了什么
};

// 判定一次操作请求。规则（设计 §9.4）：
//   - 插件未就绪 → reject；
//   - 未声明的操作 → reject（**未知能力不得当作支持**）；
//   - 缺必需能力 → reject；缺可选能力 → degrade + 逐条原因；
//   - 所需运行时不在可用清单里 → op_unavailable；必需则 reject；
//   - 请求规模超过声明上限 → reject（规模不能"降级"成悄悄截断）。
op_evaluation evaluate_op(const plugin_ref &plugin, const capability_declaration &declaration,
                          const op_requirement &requirement);

// ---------------------------------------------------------------- 报告

// 一份验证记录（来自金样工具/人工评审）。范围必填——没有范围的"已验证"会被
// 误读为"全平台全输入可信"（QUALITY-STATUS §5）。
struct validation_record
{
    validation_verdict verdict = validation_verdict::not_validated;
    execution_status execution = execution_status::not_run;
    maturity level = maturity::experimental;
    std::string scope; // 平台/工具链/夹具/参数范围
    std::string evidence_id; // 证据路径或报告 ID
};

struct capability_report
{
    std::string plugin_id;
    std::string plugin_version;
    availability state = availability::not_discovered;
    load_stage stage = load_stage::none;
    validation_verdict verdict = validation_verdict::not_validated;
    execution_status execution = execution_status::not_run;
    maturity level = maturity::experimental;
    std::string scope;
    std::string evidence_id;
    std::vector<op_capability> ops;
};

capability_report build_report(const plugin_ref &plugin, const capability_declaration &declaration,
                               const validation_record &validation);

// 数值可信的**唯一**判据：验证结论为 PASS 或 DEGRADED，且执行状态为 COMPLETED。
// 明确把 NOT_VALIDATED / INCOMPARABLE / TOOL_ERROR / ARTIFACT_MISSING 排除在外——
// "没验证过"和"验证工具挂了"都不等于"可信"，也不等于"算法错了"。
bool is_numerically_trusted(const capability_report &report) noexcept;

// 供 UI 直接展示的一句话结论（不得把不可信说成可信）。
std::string summarize(const capability_report &report);

} // namespace bridge
} // namespace dva
