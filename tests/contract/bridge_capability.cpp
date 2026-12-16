// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 能力、可用性与数值验证状态的契约测试（P2-S5，T-PLG-017..022）。
// REQ-BRG-005 的 SCN-BRG-401..408。
//
// 这份测试要证伪的是一句话：**"加载成功"不等于"数值可信"**。
// 所以每个用例都同时检查"可用性怎么说"和"验证结论怎么说"，任何一处把它们合并，
// 都会有断言失败。
//
// 用法：dva_bridge_capability <v1.1插件> <v1.0模拟插件>

#include "dva/bridge/Capability.h"
#include "dva/bridge/PluginHost.h"

#include <cstdio>
#include <fstream>
#include <string>

#ifndef DVA_TEST_TMP_DIR
#  define DVA_TEST_TMP_DIR "."
#endif

#if defined(DVA_OS_WINDOWS)
#  define DVA_PLUGIN_SUFFIX ".dll"
#  include <direct.h>
#else
#  define DVA_PLUGIN_SUFFIX ".so"
#  include <sys/stat.h>
#endif

namespace {

using namespace dva::bridge;

int failures = 0;

void check(bool ok, const char *what)
{
    if (!ok) {
        std::printf("[FAIL] %s\n", what);
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

std::string join(const std::string &dir, const std::string &name)
{
    return dir + "/" + name;
}

bool copy_file(const char *from, const std::string &to)
{
    std::ifstream in(from, std::ios::binary);
    if (!in) {
        return false;
    }
    std::ofstream out(to, std::ios::binary);
    if (!out) {
        return false;
    }
    out << in.rdbuf();
    return static_cast<bool>(out);
}

op_capability make_op(const std::string &id)
{
    op_capability capability;
    capability.op_id = id;
    capability.supports_cancel = true;
    capability.supports_progress = true;
    capability.thread_safe = true;
    capability.max_samples = 1000u;
    capability.required_runtime = "matlab-9.9";
    capability.known_limits = "仅支持等间隔采样";
    return capability;
}

capability_declaration make_declaration()
{
    capability_declaration declaration;
    declaration.ops.push_back(make_op("test.longrun"));
    declaration.available_runtimes = { "matlab-9.9" };
    return declaration;
}

} // namespace

int run(int argc, char **argv)
{
    if (argc < 3) {
        std::fprintf(stderr, "%s\n", "用法: dva_bridge_capability <v1.1插件> <v1.0模拟插件>");
        return 2;
    }
    const std::string dir = std::string(DVA_TEST_TMP_DIR) + "/bridge_capability";
#if defined(DVA_OS_WINDOWS)
    _mkdir(dir.c_str());
#else
    mkdir(dir.c_str(), 0755);
#endif
    const std::string modern_path = join(dir, "dva_echo" DVA_PLUGIN_SUFFIX);
    const std::string legacy_path = join(dir, "dva_echo_v10" DVA_PLUGIN_SUFFIX);
    if (!copy_file(argv[1], modern_path) || !copy_file(argv[2], legacy_path)) {
        std::fprintf(stderr, "%s\n", "[FAIL] 夹具复制失败，CMake 注入的路径不可读");
        return 2;
    }

    // ------------------------------------------------------------ 词汇
    {
        check(std::string(validation_verdict_name(validation_verdict::not_validated))
                      == "NOT_VALIDATED",
              "vocab：NOT_VALIDATED 名称与规范一致");
        check(std::string(validation_verdict_name(validation_verdict::incomparable))
                      == "INCOMPARABLE",
              "vocab：INCOMPARABLE 名称与规范一致");
        check(std::string(execution_status_name(execution_status::tool_error)) == "TOOL_ERROR",
              "vocab：TOOL_ERROR 名称与规范一致");
        check(std::string(maturity_name(maturity::experimental)) == "EXPERIMENTAL",
              "vocab：EXPERIMENTAL 名称与规范一致");
        check(std::string(availability_name(availability::op_available)) == "OP_AVAILABLE",
              "vocab：OP_AVAILABLE 名称与规范一致");
    }

    dva::bridge::plugin_host host;
    check(host.load(modern_path).ok, "setup：v1.2 插件加载成功");
    const plugin_ref p = host.plugins().at(0);
    const capability_declaration declaration = make_declaration();

    // ------------------------------------------------------------ 加载 ≠ 可信
    {
        check(p.stage() == load_stage::self_tested, "report：基础自检阶段已通过");
        validation_record validation; // 默认 NOT_VALIDATED / NOT_RUN
        const capability_report report = build_report(p, declaration, validation);
        check(report.state == availability::ready, "report：可用性 = READY");
        check(report.verdict == validation_verdict::not_validated,
              "report：验证结论仍是 NOT_VALIDATED（自检通过不会顺手改成 PASS）");
        check(!is_numerically_trusted(report), "report：READY + 自检通过 ≠ 数值可信");
        const std::string text = summarize(report);
        check(text.find("数值未经验证") != std::string::npos, "report：摘要明确写出'数值未经验证'");
    }
    {
        // 验证工具挂了：不能算通过，也不能算算法失败。
        validation_record validation;
        validation.verdict = validation_verdict::pass;
        validation.execution = execution_status::tool_error;
        const capability_report report = build_report(p, declaration, validation);
        check(!is_numerically_trusted(report), "verdict：PASS + TOOL_ERROR 不算可信");
        check(std::string(execution_status_name(report.execution)) == "TOOL_ERROR",
              "verdict：执行状态原样保留（没有伪装成算法结论）");
    }
    {
        validation_record validation;
        validation.verdict = validation_verdict::incomparable;
        validation.execution = execution_status::completed;
        const capability_report report = build_report(p, declaration, validation);
        check(!is_numerically_trusted(report), "verdict：INCOMPARABLE 不等于通过");
    }
    {
        validation_record validation;
        validation.verdict = validation_verdict::degraded;
        validation.execution = execution_status::completed;
        validation.scope = "Windows/MSVC19.29/105.mat";
        const capability_report report = build_report(p, declaration, validation);
        check(is_numerically_trusted(report), "verdict：DEGRADED + COMPLETED 才算可信");
        check(summarize(report).find("Windows/MSVC19.29/105.mat") != std::string::npos,
              "verdict：可信时摘要必须带验证范围");
    }

    // ------------------------------------------------------------ 操作级能力
    {
        op_requirement requirement;
        requirement.op_id = "test.longrun";
        requirement.sample_count = 500u;
        const op_evaluation evaluation = evaluate_op(p, declaration, requirement);
        check(evaluation.decision == op_decision::allow, "op：全部满足时放行");
        check(evaluation.degradations.empty(), "op：放行时没有降级项");
    }
    {
        // 未知操作：不得默认放行。
        op_requirement requirement;
        requirement.op_id = "test.mystery";
        const op_evaluation evaluation = evaluate_op(p, declaration, requirement);
        check(evaluation.decision == op_decision::reject, "op：未声明的操作被拒绝");
        check(evaluation.state == availability::op_unavailable, "op：状态为 OP_UNAVAILABLE");
        check(evaluation.reason.find("未知") != std::string::npos,
              "op：原因写明'未知能力视为不支持'");
    }
    {
        // 缺可选能力 → 降级，但必须逐条报告。
        capability_declaration weak = make_declaration();
        weak.ops[0].supports_cancel = false;
        op_requirement requirement;
        requirement.op_id = "test.longrun";
        const op_evaluation evaluation = evaluate_op(p, weak, requirement);
        check(evaluation.decision == op_decision::degrade, "op：缺可选能力时降级");
        check(evaluation.degradations.size() == 1u, "op：降级原因被记录");
        check(evaluation.reason.find("能力缺失") != std::string::npos,
              "op：降级也有原因（不得静默跳过）");
    }
    {
        // 缺必需能力 → 拒绝。
        capability_declaration weak = make_declaration();
        weak.ops[0].supports_progress = false;
        op_requirement requirement;
        requirement.op_id = "test.longrun";
        requirement.require_progress = true;
        const op_evaluation evaluation = evaluate_op(p, weak, requirement);
        check(evaluation.decision == op_decision::reject, "op：缺必需能力时拒绝");
        check(evaluation.reason.find("进度") != std::string::npos,
              "op：拒绝原因指名缺的是哪项能力");
    }
    {
        // 规模超限 → 拒绝，不得静默截断。
        op_requirement requirement;
        requirement.op_id = "test.longrun";
        requirement.sample_count = 5000u;
        const op_evaluation evaluation = evaluate_op(p, declaration, requirement);
        check(evaluation.decision == op_decision::reject, "op：超过声明规模上限时拒绝");
        check(evaluation.reason.find("分块") != std::string::npos,
              "op：原因建议分块调用（而不是悄悄少算）");
    }
    {
        // 必需运行时缺失 → 操作不可用。
        capability_declaration no_runtime = make_declaration();
        no_runtime.available_runtimes.clear();
        op_requirement requirement;
        requirement.op_id = "test.longrun";
        const op_evaluation evaluation = evaluate_op(p, no_runtime, requirement);
        check(evaluation.decision == op_decision::reject, "op：缺必需运行时被拒绝");
        check(evaluation.state == availability::op_unavailable,
              "op：缺运行时是'操作不可用'，不是'插件损坏'");
    }
    {
        // 调用方希望的运行时缺失 → 降级（可选）。
        op_requirement requirement;
        requirement.op_id = "test.longrun";
        requirement.runtime = "matlab-9.13";
        const op_evaluation evaluation = evaluate_op(p, declaration, requirement);
        check(evaluation.decision == op_decision::degrade,
              "op：请求的可选运行时缺失时降级而不是拒绝");
        check(evaluation.degradations.size() == 1u, "op：该降级被记录");
    }

    // ------------------------------------------------------------ 旧插件缺能力时安全回退
    {
        dva::bridge::plugin_host legacy_host;
        check(legacy_host.load(legacy_path, 0u).ok, "legacy：v1.0 插件加载成功");
        const plugin_ref old = legacy_host.plugins().at(0);

        // 声明里写了"支持取消"，但插件实际没有取消通道（运行时事实）。
        // 能力声明与运行时事实冲突时，**不得**把声明当成事实。
        capability_declaration optimistic = make_declaration();
        op_requirement requirement;
        requirement.op_id = "test.longrun";
        requirement.require_cancel = true;

        const op_evaluation evaluation = evaluate_op(old, optimistic, requirement);
        // 声明说支持、运行时说不支持：宿主以**运行时事实**为准（has_cancel_channel）。
        check(!old.info().has_cancel_channel, "legacy：运行时事实是没有取消通道");
        check(evaluation.decision == op_decision::reject,
              "legacy：声明与运行时冲突时按运行时判，要求取消即拒绝");
        bool conflict_reported = false;
        for (const std::string &reason : evaluation.degradations) {
            if (reason.find("声明支持取消") != std::string::npos) {
                conflict_reported = true;
            }
        }
        check(conflict_reported, "legacy：冲突本身被记录（声明需修正）");

        // 不要求取消时：可安全回退（allow 或 degrade），且必须报告缺了什么。
        op_requirement relaxed;
        relaxed.op_id = "test.longrun";
        const op_evaluation relaxed_evaluation = evaluate_op(old, optimistic, relaxed);
        check(relaxed_evaluation.decision == op_decision::degrade,
              "legacy：旧插件缺可选能力时降级而非拒绝");
        check(!relaxed_evaluation.degradations.empty(), "legacy：降级必须带原因（不得静默跳过）");

        // 如实声明（supports_cancel=false）时，缺必需能力必须拒绝。
        op_requirement strict;
        strict.op_id = "test.longrun";
        strict.require_cancel = true;
        capability_declaration honest = make_declaration();
        honest.ops[0].supports_cancel = false;
        const op_evaluation honest_evaluation = evaluate_op(old, honest, strict);
        check(honest_evaluation.decision == op_decision::reject,
              "legacy：必需能力缺失时明确拒绝（不静默模拟成功）");
    }

    std::printf("\nbridge.capability: %s (%d failure(s))\n", failures == 0 ? "PASS" : "FAIL",
                failures);
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    try {
        return run(argc, argv);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "%s\n", "[FAIL] 未预期的异常：");
        std::fprintf(stderr, "%s\n", e.what());
        return 2;
    } catch (...) {
        std::fprintf(stderr, "%s\n", "[FAIL] 未识别的异常");
        return 2;
    }
}
