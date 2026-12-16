// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `PipelineRunner` 的实现（S2）。四段：取样本 → 建上下文 → 执行 → 组装。

#include "pipeline_runner.h"

#include "dva/domain/AnalysisTask.h"
#include "dva/domain/Channel.h"

#include <algorithm>
#include <utility>

namespace dva {
namespace app {

namespace {

application::RunnerOutcome fail(const char *code, std::string message)
{
    application::RunnerOutcome out;
    out.ok = false;
    out.error_code = code;
    out.message = std::move(message);
    return out;
}

} // namespace

PipelineRunner::PipelineRunner(Deps deps) : s_(deps) { }

application::RunnerOutcome PipelineRunner::run(const application::ExecutionTask &task)
{
    // `ITaskRunner` 允许抛（Scheduler 会兜成 `internal_error`），但这里**选择不抛**：
    // 抛出后终态原因只剩 `internal_error`，与"依赖没装配""目录里没这个算子"
    // 混成一个，现场无法区分。捕获并带上 `what()` 才有可诊断性。
    try {
        return run_impl(task);
    } catch (const std::exception &e) {
        return fail("runner_exception", e.what());
    } catch (...) {
        return fail("runner_exception", "未识别的异常");
    }
}

application::RunnerOutcome PipelineRunner::run_impl(const application::ExecutionTask &task)
{
    if (s_.catalog == nullptr || s_.runs == nullptr || s_.assembler == nullptr
        || s_.store == nullptr) {
        return fail("not_assembled", "执行器依赖未装配");
    }

    const auto entry = s_.catalog->find(task.op_id);
    if (!entry.has_value()) {
        return fail("op_not_found", "算子不在目录里：" + task.op_id);
    }
    const OpMeta *meta = s_.catalog->meta(task.op_id);
    const std::uint32_t output_count = static_cast<std::uint32_t>(entry->outputs.size());
    if (output_count == 0) {
        return fail("op_not_found", "目录没有声明输出：" + task.op_id);
    }

    // ---- 1) 按 input_refs 取样本 + 解析区间 ----
    if (task.input_refs.empty()) {
        return fail("no_input", "任务没有输入引用");
    }
    const application::ParsedRun *run = s_.runs->find_parsed(task.input_refs.front().run);
    if (run == nullptr) {
        return fail("run_not_found", "数据集不在仓库里（已被释放？）");
    }

    std::vector<std::vector<double>> inputs;
    std::vector<application::InputRange> ranges;
    inputs.reserve(task.input_refs.size());
    ranges.reserve(task.input_refs.size());
    for (const application::InputRef &ref : task.input_refs) {
        const auto it = run->samples.find(ref.channel);
        if (it == run->samples.end() || it->second.empty()) {
            return fail("channel_not_found", "通道 " + std::to_string(ref.channel) + " 没有样本");
        }
        const std::vector<double> &all = it->second;
        const application::RangeResolution rr =
                application::resolve_range(ref.start, ref.count, all.size());
        if (!rr.ok) {
            return fail("invalid_range",
                        rr.error_message_zh.empty() ? rr.error_code : rr.error_message_zh);
        }
        application::InputRange ir;
        ir.start = rr.start;
        ir.count = ref.count;
        ir.requested_span = rr.span;
        ir.original_count = all.size();
        ir.analysed_count = rr.span;
        ir.policy = application::InputPolicy::kRejectIfExceeds;
        ir.policy_source = "catalog";
        ir.decision = "as_requested";
        ranges.push_back(ir);
        inputs.emplace_back(all.begin() + static_cast<std::ptrdiff_t>(rr.start),
                            all.begin() + static_cast<std::ptrdiff_t>(rr.start + rr.span));
    }

    // ---- 2) 执行上下文（只装事实）----
    application::ExecutionTask exec = task;
    exec.inputs = inputs;
    exec.expected_output_count = output_count;

    application::ValidationContext ctx;
    ctx.tid = task.tid;
    ctx.test_run_id = task.input_refs.front().run;
    ctx.channel_id = task.input_refs.front().channel;
    ctx.input_source =
            "run:" + std::to_string(ctx.test_run_id) + "/ch:" + std::to_string(ctx.channel_id);
    ctx.input_fingerprint =
            run->identity.has_content_hash() ? run->identity.content.value : std::string("nohash");
    // 业务归属（设计 §6.1）：从 Run（= ParsedRun）**继承**，不由 UI/Store 提供。
    // 在线与离线两条链在这里汇合成同一个冻结点——`ParsedRun` 的上下文由
    // 来源（PipelineHost 的会话 / OfflineWorkflow 的导入批次）在入仓前写好。
    ctx.test_item_id = run->test_item_id;
    ctx.test_item_name = run->test_item_name;
    ctx.test_item_snapshot_id = run->test_item_snapshot_id;
    ctx.ranges = ranges;
    ctx.op_id = task.op_id;
    ctx.op_version = entry->algorithm_version;
    ctx.engine_id = task.engine_id;
    // 缓存键由提交侧算好，这里**只搬运不解释**（见 `ExecutionTask::cache_key`）。
    ctx.cache_key = task.cache_key;
    // 参数同理：提交侧冻结在 `ExecutionTask.parameters`，组装器只搬运。
    // 以前漏了这一行 → 所有落库结果的 parameters 都是 `{}`，feature_id 恒 NULL。
    ctx.parameters = exec.parameters;
    ctx.engine_version = "unknown";
    if (s_.caps != nullptr) {
        if (const EngineCapabilities::Info *info = s_.caps->info(task.engine_id)) {
            if (!info->engine_version.empty()) {
                ctx.engine_version = info->engine_version;
            }
        }
    }
    ctx.expected_output_count = output_count;
    ctx.plan_elements.assign(output_count, 0);
    ctx.output_units.clear();
    ctx.output_names.clear();
    for (const application::OutputUnit &u : entry->outputs) {
        ctx.output_units.push_back(u.unit);
        // 名字给 M11 的形状回填写（T-APP-043）：矩阵输出的 dims 要靠
        // `<name>_rows`/`<name>_cols` 标量按名字配对才能重建。
        ctx.output_names.push_back(u.name);
    }
    // 输出轴只登记**第一个输入通道**的轴：两路输入不改变"这些输出由哪一路派生"。
    const auto ch_it =
            std::find_if(run->run.channels.begin(), run->run.channels.end(),
                         [&](const domain::Channel &c) { return c.id == ctx.channel_id; });
    if (ch_it != run->run.channels.end()) {
        ctx.output_axes = { ch_it->axis };
    }
    ctx.engine_declared_quality = application::QualityLevel::kExact;
    // 请求级诊断（例如"路由回退：你选的引擎没有这个算子"）先并入，位置在
    // "容量猜测"这类执行期诊断之前——时间顺序上它发生在提交时。
    for (const domain::Diagnostic &d : task.diagnostics) {
        ctx.diagnostics.push_back(d);
    }

    // ---- 3) 输出容量：问 `engine.plan`，问不到才按输入点数兜底并留痕 ----
    std::map<std::string, double> plan_params;
    plan_params["n"] = static_cast<double>(ranges.front().analysed_count);
    for (const auto &kv : exec.parameters) {
        if (kv.second.kind == domain::ParamValue::Kind::f64) {
            plan_params[kv.first] = kv.second.scalar;
        }
    }
    std::string plan_error;
    std::vector<std::uint64_t> caps;
    if (s_.engine != nullptr) {
        caps = s_.engine->plan_capacity(task.engine_id, task.op_id, plan_params, &plan_error);
    }
    if (caps.size() != output_count) {
        caps.assign(output_count, 0);
        if (plan_error.empty()) {
            plan_error = "engine.plan 给的路数与目录不一致";
        }
    }
    std::size_t guessed = 0;
    for (std::size_t i = 0; i < caps.size(); ++i) {
        if (caps[i] != 0) {
            continue;
        }
        const bool is_text =
                meta != nullptr && i < meta->output_is_text.size() && meta->output_is_text[i];
        if (is_text) {
            continue; // 文本输出由适配器按 max_bytes 分配
        }
        caps[i] = ranges.front().analysed_count;
        ++guessed;
    }
    if (guessed > 0) {
        domain::Diagnostic note;
        note.code = "output_capacity_guessed";
        note.message = (plan_error.empty() ? std::string("engine.plan 未给出部分输出形状")
                                           : "engine.plan 不可用（" + plan_error + "）")
                + "，" + std::to_string(guessed) + " 路输出按输入点数作容量提示";
        ctx.diagnostics.push_back(std::move(note));
    }

    // ---- 4) 执行 + 组装 ----
    domain::OpSpecView spec;
    spec.op_id = task.op_id;
    spec.output_count = output_count;
    // 起止时间由 ResultAssembler 在 M10 前后用注入的墙上时钟写入
    // （它才看得见执行边界）；耗时则由 ExecutionBackend 用单调时钟实测。
    const application::AssembleOutcome asm_out = s_.assembler->run(exec, spec, ctx, caps);
    if (!asm_out.ok) {
        application::RunnerOutcome out =
                fail(asm_out.reason.empty() ? "assemble_failed" : asm_out.reason.c_str(),
                     asm_out.exec_failure.message);
        return out;
    }

    application::AnalysisResult produced;
    if (!s_.store->query(asm_out.result_id, &produced)) {
        return fail("result_missing", "结果取不回来（store 未持有该 id）");
    }
    application::RunnerOutcome out;
    out.ok = true;
    out.result = std::move(produced);
    return out;
}

} // namespace app
} // namespace dva
