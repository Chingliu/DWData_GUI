// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ChiefLiu
//
// M11 结果组装（P5-S2-06，对应 §10.11、F-18/F-19/F-20/F-55、AUDIT-B2）
//
// ## F-55 的八条，逐条对上一个具体的假账
//
//   ① `output_count`         —— 目录要 2 路、后端回 1 路
//   ② `unit_missing`         —— 有数没单位，"8" 是 g 还是 m/s² 无从得知
//   ③ `axis_kind`            —— 轴类型越界 / `uniform_time` 但 fs=0（旧系统"阶次轴 Inf"）
//   ④ `dims_overflow`        —— dims 乘积溢出 uint64
//   ⑤ `nan_inf`              —— 策略 reject 却含 NaN
//   ⑥ `input_range_mismatch` —— 声明分析 50 点、实际喂入 100 点（**F-20 的靶子**）
//   ⑦ 任何一项失败 → `published` 为空（不产生可发布结果）
//   ⑧ 多输出时结果质量 = **最弱的那一路**（v2.2 取的是循环变量逃逸后的最后一个）
//
// F-19 单列：引擎声明 EXACT，但降采样 2× → 结果必须是 DEGRADED。
// 这一条与 ⑥ 的方向相反（⑥ 防抬高，F-19 要求主动下调），两条都要有。
//
// DVA_MUTATION：
//   * 把 ⑧ 的 `result_quality = weaker(result_quality, declared)` 改成
//     `result_quality = declared`（等价于 v2.2 的"最后一个"）→ ⑧ 变红；
//   * 把 ⑧ 的 `cand.fed_counts[i]` 改回 `ctx.ranges[i].analysed_count` → F-20/⑥ 变红；
//   * 把 `fact_cap` 恒设为 `kExperimental` 之外的值 / 去掉 `downsample_factor` 分支
//     → F-19 变红；
//   * 在 `run()` 的 `!valid.ok` 分支里加一句 `tasks_.stage(...)` → ⑦ 变红。
//   * 把 ④ 的 `unit_declared`（判据=下标存在）改回 `o.unit.empty()`（判据=字符串空）
//     → ②'' 变红（无量纲输出被误拒），这就是 G12 修掉的那个 bug。
//   * 把 `apply_catalog_units()` 的路数校验删掉 → ②'''' 的"路数不符"变红。

#include "dva/application/ResultAssembler.h"

#include "dva/application/ExecutionBackend.h"
#include "dva/application/InMemoryIdSource.h"
#include "dva/application/Result.h"
#include "dva/application/Scheduler.h"
#include "dva/application/TaskManager.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DiagnosticsSink.h"
#include "dva/application/ports/EngineFacade.h"
#include "dva/application/ports/ResultStore.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "evidence.h"

namespace {

using namespace dva::application;
namespace domain = dva::domain;

int failures = 0;

// id 源（P7-A2.5-1 起由外部注入）。判的是四段流程，不判号段，故共用一条序列。
InMemoryIdSource g_ids;

dva::test::Evidence evidence(DVA_TEST_ID);

void check(bool ok, const char *what)
{
    // 断言计数必须进证据：run.json 的 assertions 字段原先恒为 0，
    // 读者会以为"一条断言都没做"（N-03/A-1 要抓的正是这个形态）。
    evidence.add_assertions(1);
    if (!ok) {
        std::printf("[FAIL] %s\n", what);
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

// ---------------------------------------------------------------- 假引擎

/// 回一个**完全可配置**的 EngineReply，让 6 种非法输出都能逐项构造。
class ConfigurableLease final : public IEngineLease
{
public:
    explicit ConfigurableLease(EngineReply r) : reply_(std::move(r)) { }

    EngineReply invoke(const OperatorId &, const ParameterSet &,
                       const std::vector<std::vector<double>> &inputs,
                       const std::vector<std::uint64_t> &) override
    {
        // 默认让 `written` 与真实入参长度一致——"正常"样本不该被 ⑧ 误杀。
        if (reply_.written.empty() && !inputs.empty()) {
            reply_.written.push_back(static_cast<std::uint64_t>(inputs[0].size()));
        }
        return reply_;
    }
    bool held() const noexcept override { return true; }

private:
    EngineReply reply_;
};

class ConfigurableFacade final : public IEngineFacade
{
public:
    explicit ConfigurableFacade(EngineReply r) : reply_(std::move(r)) { }

    std::unique_ptr<IEngineLease> acquire(const std::string &, std::string *) override
    {
        return std::unique_ptr<IEngineLease>(new ConfigurableLease(reply_));
    }
    bool available(const std::string &, std::string *) const override { return true; }

private:
    EngineReply reply_;
};

// ---------------------------------------------------------------- 夹具

/// 一个长度 `n`、单位与轴都合法的输出。
OutputDesc make_output(std::uint64_t n, std::string unit = "g")
{
    OutputDesc o;
    o.output_id = "out";
    o.dims = { n };
    o.unit = std::move(unit);
    domain::UniformTimeAxis axis;
    axis.sample_rate_hz = 25600.0;
    o.axis = domain::AxisSpec::make_uniform_time(axis);
    o.dim_labels = { "samples" };
    o.data.assign(static_cast<std::size_t>(n), 0.5);
    return o;
}

InputRange make_range(std::uint64_t analysed, std::string decision = "as_requested")
{
    InputRange r;
    r.start = 0;
    r.count = analysed;
    r.requested_span = analysed;
    r.original_count = analysed;
    r.analysed_count = analysed;
    r.decision = std::move(decision);
    return r;
}

ValidationContext make_ctx(std::uint32_t outputs = 1, std::uint64_t analysed = 100)
{
    ValidationContext ctx;
    ctx.tid = 1;
    ctx.test_run_id = 1;
    ctx.channel_id = 0;
    ctx.input_source = "run:1/ch:0";
    ctx.ranges.push_back(make_range(analysed));
    ctx.op_id = "fft.spectrum";
    ctx.op_version = "1.0.0";
    ctx.engine_id = "engine.m2c";
    ctx.engine_version = "0.1.0";
    ctx.expected_output_count = outputs;
    ctx.plan_elements.assign(outputs, analysed);
    // 单位与轴来自**目录契约**（ABI 没有单位通道，见 ResultAssembler.h）。
    ctx.output_units.assign(outputs, "g");
    domain::UniformTimeAxis axis;
    axis.sample_rate_hz = 25600.0;
    ctx.output_axes.assign(outputs, domain::AxisSpec::make_uniform_time(axis));
    ctx.engine_declared_quality = QualityLevel::kExact;
    return ctx;
}

Candidate make_candidate(std::uint64_t n, std::uint64_t fed)
{
    Candidate c;
    c.outputs.push_back(make_output(n));
    c.fed_counts.push_back(fed);
    return c;
}

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    // ================= 质量排序的基座 =================
    {
        check(quality_rank(QualityLevel::kExact) == 0, "质量：kExact 秩 0");
        check(quality_rank(QualityLevel::kExperimental) == 3, "质量：kExperimental 秩 3");
        check(weaker(QualityLevel::kExact, QualityLevel::kDegraded) == QualityLevel::kDegraded,
              "质量：weaker 取更不可信的那个");
        check(weaker(QualityLevel::kExperimental, QualityLevel::kExact)
                      == QualityLevel::kExperimental,
              "质量：weaker 与顺序无关");
    }

    // ================= 六类非法输出：reason 逐值可区分 =================
    //
    // 用一个真正装配好的 assembler 只跑 `validate()`（纯函数），
    // 这样既不需要任务，也不需要账本。
    {
        ConfigurableFacade facade(EngineReply{});
        ResourceLedger ledger(1ULL << 30);
        ManualClock clock;
        InMemoryResultStore store;
        TaskManager tasks(ledger, clock, store);
        ExecutionBackend backend(facade);
        RecordingDiagnosticsSink diag;
        ResultAssembler asm_(backend, tasks, clock, g_ids, &diag);

        // 基线：完全合法 → 通过。这一步红了，后面每条拒绝都没有意义。
        {
            const Candidate cand = make_candidate(100, 100);
            const ValidationContext ctx = make_ctx(1, 100);
            const ValidationOutcome v = asm_.validate(cand, ctx);
            check(v.ok, "基线：合法候选通过校验");
            check(v.result.outputs.size() == 1, "基线：结果带一路输出");
            check(v.result.quality == QualityLevel::kExact,
                  "基线：质量 kExact（引擎声明且无降级事实）");
            check(v.result.terminal_state == TaskState::kSucceeded, "基线：终态 Succeeded");
        }

        // S4：axis=none 是常态降级（info），且 detail 必须能定位到具体输出，
        // 否则三路输出同码时分不清是哪一路缺轴。
        {
            Candidate cand = make_candidate(100, 100);
            ValidationContext ctx = make_ctx(1, 100);
            // `validate()` 里 `stamped[i].axis = ctx.output_axes[i]`（ResultAssembler.cpp:275），
            // 改 candidate 的 axis 会被目录轴覆盖，必须改 ctx 才能触发 kind=none 分支。
            ctx.output_axes[0] = domain::AxisSpec::make_none();
            const std::size_t before = diag.entries().size();
            const ValidationOutcome v = asm_.validate(cand, ctx);
            // `entries()` 返回的是**拷贝**：必须先落到局部变量。直接写
            // `const auto &e = diag.entries()[k]` 会把引用绑到临时 vector 的元素上，
            // 语句结束即悬空（第一版就是这样，诊断明明产生了却读到空 code）。
            const auto entries = diag.entries();
            int seen_axis = 0;
            bool level_ok = false;
            bool detail_ok = false;
            for (std::size_t k = before; k < entries.size(); ++k) {
                const auto &e = entries[k];
                if (e.code != "axis_spec_incomplete") {
                    continue;
                }
                ++seen_axis;
                level_ok = e.level == dva::domain::DiagLevel::kInfo;
                detail_ok = e.detail.find("output[") != std::string::npos;
            }
            check(v.ok, "S4：axis=none 仍通过校验（只是降级诊断）");
            check(seen_axis == 1, "S4：产生且仅产生 1 条 axis_spec_incomplete");
            check(level_ok, "S4：axis_spec_incomplete 级别为 info");
            check(detail_ok, "S4：axis_spec_incomplete detail 带输出名");
        }

        // ① output_count
        {
            const Candidate cand = make_candidate(100, 100);
            const ValidationContext ctx = make_ctx(2, 100); // 要 2 路，只给 1 路
            const ValidationOutcome v = asm_.validate(cand, ctx);
            check(!v.ok, "F-55①：路数不符 → 拒绝");
            check(v.invalid.reason == "output_count", "F-55①：reason = output_count");
        }

        // ② unit_missing —— **目录没声明**单位（G12 之后判据是"下标不存在"，
        //    不是"字符串为空"：空串是合法的"无量纲"声明，见 ②''）
        {
            Candidate cand = make_candidate(100, 100);
            cand.outputs[0].unit.clear();
            ValidationContext ctx = make_ctx(1, 100);
            ctx.output_units.clear(); // 目录一路都没声明
            const ValidationOutcome v = asm_.validate(cand, ctx);
            check(!v.ok, "F-55②：目录没声明单位 → 拒绝");
            check(v.invalid.reason == "unit_missing", "F-55②：reason = unit_missing");
        }
        // ②'' 目录声明"无量纲"（空串）→ 合法，不得判 unit_missing。
        //    G12 之前这里会被误拒：`_rows`/`_cols` 这类输出永远过不了校验。
        {
            Candidate cand = make_candidate(100, 100);
            cand.outputs[0].unit.clear();
            ValidationContext ctx = make_ctx(1, 100);
            ctx.output_units[0].clear(); // 目录明确声明：无量纲
            const ValidationOutcome v = asm_.validate(cand, ctx);
            check(v.ok, "F-55②''：目录声明无量纲 → 通过");
            check(v.ok && v.result.outputs[0].unit.empty(), "F-55②''：无量纲输出单位为空");
        }
        // ②''' 目录声明"量纲未定" → 放行，但**必须留诊断**（不静默）
        {
            Candidate cand = make_candidate(100, 100);
            cand.outputs[0].unit.clear();
            ValidationContext ctx = make_ctx(1, 100);
            ctx.output_units[0].clear();
            ctx.unit_unknown.assign(1, 1);
            const std::size_t before = diag.count_of("unit_unknown");
            const ValidationOutcome v = asm_.validate(cand, ctx);
            check(v.ok, "F-55②'''：目录声明量纲未定 → 通过");
            check(v.ok && v.result.outputs[0].unit.empty(), "F-55②'''：未定输出单位为空");
            check(v.ok && v.result.outputs[0].unit_unknown,
                  "F-55②'''：结果带 unit_unknown 标志（下游不必猜「空串是什么意思」）");
            check(diag.count_of("unit_unknown") == before + 1,
                  "F-55②'''：留了 unit_unknown 诊断（放行不等于静默）");
        }
        // ②' 目录有单位、候选没带 → 盖章后通过（引擎不说单位是正常的）
        {
            Candidate cand = make_candidate(100, 100);
            cand.outputs[0].unit.clear();
            const ValidationOutcome v = asm_.validate(cand, make_ctx(1, 100));
            check(v.ok, "F-55②'：目录声明了单位 → 候选不带也算有");
            check(v.ok && v.result.outputs[0].unit == "g", "F-55②'：结果里的单位是目录值");
        }

        // ②'''' G12 接线点：目录声明 → ctx（apply_catalog_units）
        {
            std::vector<OutputUnit> outs(2);
            outs[0].name = "freq";
            outs[0].unit = "Hz";
            outs[1].name = "mag_db";
            outs[1].unit = "dB";

            ValidationContext ok_ctx = make_ctx(2, 100);
            check(apply_catalog_units(ok_ctx, outs), "G12：路数一致 → 填充成功");
            check(ok_ctx.output_units.size() == 2 && ok_ctx.output_units[1] == "dB",
                  "G12：单位按输出顺序填入");
            check(ok_ctx.unit_unknown.size() == 2 && ok_ctx.unit_unknown[1] == 0,
                  "G12：未定标志与单位等长且默认为 0");

            // 路数不符 → **不填半套**（否则 unit_missing 会在运行期随机出现）
            ValidationContext bad_ctx = make_ctx(3, 100);
            check(!apply_catalog_units(bad_ctx, outs), "G12：路数不符 → 返回 false");
            check(bad_ctx.output_units.size() == 3 && bad_ctx.output_units[2] == "g",
                  "G12：路数不符时不动原 ctx");

            // 含"量纲未定"项：unit 清空 + 置标志（note 不得被当成单位）
            outs[1].unit.clear();
            outs[1].unknown = true;
            outs[1].note = "R10 未定";
            ValidationContext unk_ctx = make_ctx(2, 100);
            check(apply_catalog_units(unk_ctx, outs), "G12：含未定项仍填充成功");
            check(unk_ctx.unit_unknown[1] == 1 && unk_ctx.output_units[1].empty(),
                  "G12：未定项 unit 为空 + 标志为 1");
        }

        // ③ axis_kind（两种：枚举越界 / fs = 0）。轴来自目录契约，所以改 ctx。
        {
            ValidationContext ctx = make_ctx(1, 100);
            ctx.output_axes[0].kind = static_cast<domain::AxisSpec::Kind>(99);
            const Candidate cand = make_candidate(100, 100);
            const ValidationOutcome v = asm_.validate(cand, ctx);
            check(!v.ok, "F-55③：轴类型越界 → 拒绝");
            check(v.invalid.reason == "axis_kind", "F-55③：reason = axis_kind");
        }
        {
            ValidationContext ctx = make_ctx(1, 100);
            domain::UniformTimeAxis bad;
            bad.sample_rate_hz = 0.0; // 旧系统"阶次轴 Inf"的根源
            ctx.output_axes[0] = domain::AxisSpec::make_uniform_time(bad);
            const Candidate cand = make_candidate(100, 100);
            const ValidationOutcome v = asm_.validate(cand, ctx);
            check(!v.ok, "F-55③：fs=0 → 拒绝（kind 对不代表轴有效）");
            check(v.invalid.reason == "axis_kind", "F-55③：fs=0 的 reason 仍是 axis_kind");
        }

        // ④ dims_overflow
        {
            Candidate cand = make_candidate(100, 100);
            cand.outputs[0].dims = { std::uint64_t{ 1 } << 40, std::uint64_t{ 1 } << 40 };
            cand.outputs[0].data.assign(100, 0.5);
            const ValidationOutcome v = asm_.validate(cand, make_ctx(1, 100));
            check(!v.ok, "F-55④：dims 乘积溢出 → 拒绝");
            check(v.invalid.reason == "dims_overflow", "F-55④：reason = dims_overflow");
        }

        // ④' count_dims：dims 与载荷长度不一致
        {
            Candidate cand = make_candidate(100, 100);
            cand.outputs[0].dims = { 50 }; // 载荷 100
            const ValidationOutcome v = asm_.validate(cand, make_ctx(1, 100));
            check(!v.ok, "F-55④'：dims 乘积 != 载荷长度 → 拒绝");
            check(v.invalid.reason == "count_dims", "F-55④'：reason = count_dims");
        }

        // ⑤ nan_inf
        {
            Candidate cand = make_candidate(100, 100);
            cand.outputs[0].data[3] = std::nan("");
            const ValidationOutcome v = asm_.validate(cand, make_ctx(1, 100));
            check(!v.ok, "F-55⑤：含 NaN 且策略 reject → 拒绝");
            check(v.invalid.reason == "nan_inf", "F-55⑤：reason = nan_inf");
        }
        {
            Candidate cand = make_candidate(100, 100);
            cand.outputs[0].data[3] = std::nan("");
            ValidationContext ctx = make_ctx(1, 100);
            ctx.nan_policy = NanInfPolicy::kAllow;
            const ValidationOutcome v = asm_.validate(cand, ctx);
            check(v.ok, "F-55⑤：策略 allow 时放行");
            check(diag.has("nan_inf_present"), "F-55⑤：放行时必须留 nan_inf_present 诊断");
        }

        // ⑥ / F-20：声明分析 50 点，实际喂入 100 点
        {
            Candidate cand = make_candidate(100, /*fed=*/100);
            ValidationContext ctx = make_ctx(1, /*analysed=*/50);
            ctx.plan_elements = { 100 }; // 让形状校验先通过，把问题留给 ⑧
            const ValidationOutcome v = asm_.validate(cand, ctx);
            check(!v.ok, "F-20：声明分析 50 点、实际喂入 100 点 → 拒绝");
            check(v.invalid.reason == "input_range_mismatch",
                  "F-20：reason = input_range_mismatch（静默截断的最后防线）");
        }

        // ⑥' 段数不一致
        {
            Candidate cand = make_candidate(100, 100);
            ValidationContext ctx = make_ctx(1, 100);
            ctx.ranges.push_back(make_range(100)); // 声明 2 段，实测 1 段
            const ValidationOutcome v = asm_.validate(cand, ctx);
            check(!v.ok, "F-55⑥'：区间段数与实测段数不一致 → 拒绝");
            check(v.invalid.reason == "input_range_mismatch",
                  "F-55⑥'：reason = input_range_mismatch");
        }

        // 六个 reason 必须两两不同（"逐值可区分"的字面含义）
        {
            std::vector<std::string> reasons;
            {
                Candidate c = make_candidate(100, 100);
                ValidationContext x = make_ctx(2, 100);
                reasons.push_back(asm_.validate(c, x).invalid.reason);
            }
            {
                Candidate c = make_candidate(100, 100);
                c.outputs[0].unit.clear();
                ValidationContext x = make_ctx(1, 100);
                x.output_units[0].clear();
                reasons.push_back(asm_.validate(c, x).invalid.reason);
            }
            {
                Candidate c = make_candidate(100, 100);
                ValidationContext x = make_ctx(1, 100);
                x.output_axes[0].kind = static_cast<domain::AxisSpec::Kind>(99);
                reasons.push_back(asm_.validate(c, x).invalid.reason);
            }
            {
                Candidate c = make_candidate(100, 100);
                c.outputs[0].dims = { std::uint64_t{ 1 } << 40, std::uint64_t{ 1 } << 40 };
                reasons.push_back(asm_.validate(c, make_ctx(1, 100)).invalid.reason);
            }
            {
                Candidate c = make_candidate(100, 100);
                c.outputs[0].data[0] = std::nan("");
                reasons.push_back(asm_.validate(c, make_ctx(1, 100)).invalid.reason);
            }
            {
                Candidate c = make_candidate(100, 100);
                ValidationContext x = make_ctx(1, 50);
                x.plan_elements = { 100 };
                reasons.push_back(asm_.validate(c, x).invalid.reason);
            }
            bool all_distinct = true;
            for (std::size_t i = 0; i < reasons.size(); ++i) {
                for (std::size_t j = i + 1; j < reasons.size(); ++j) {
                    if (reasons[i] == reasons[j]) {
                        all_distinct = false;
                    }
                }
            }
            check(reasons.size() == 6 && all_distinct, "F-55：六个 reason 两两不同（逐值可区分）");
        }
    }

    // ================= F-19：引擎说 EXACT，实际降采样 =================
    {
        ConfigurableFacade facade(EngineReply{});
        ResourceLedger ledger(1ULL << 30);
        ManualClock clock;
        InMemoryResultStore store;
        TaskManager tasks(ledger, clock, store);
        ExecutionBackend backend(facade);
        ResultAssembler asm_(backend, tasks, clock, g_ids, nullptr);

        Candidate cand = make_candidate(100, 100);
        cand.outputs[0].quality = QualityLevel::kExact; // 引擎**声明** EXACT
        ValidationContext ctx = make_ctx(1, 100);
        ctx.engine_declared_quality = QualityLevel::kExact;
        ctx.downsample_factor = 2; // 但事实是降采样 2×

        const ValidationOutcome v = asm_.validate(cand, ctx);
        check(v.ok, "F-19：声明 EXACT + 降采样 2× → 仍然通过（不是拒绝）");
        check(v.result.quality == QualityLevel::kDegraded,
              "F-19：质量被**下调**为 DEGRADED（不得被抬高）");
        check(quality_rank(v.result.quality) > quality_rank(QualityLevel::kExact),
              "F-19：is_numerically_trusted 的判据成立（秩不再是 0）");
        check(v.result.quality_note.find("降采样") != std::string::npos,
              "F-19：quality_note 说明降级原因");
    }

    // ---- 引擎把每路输出都声明成 EXACT，但降采样了 → 仍然 DEGRADED ----
    {
        ConfigurableFacade facade(EngineReply{});
        ResourceLedger ledger(1ULL << 30);
        ManualClock clock;
        InMemoryResultStore store;
        TaskManager tasks(ledger, clock, store);
        ExecutionBackend backend(facade);
        ResultAssembler asm_(backend, tasks, clock, g_ids, nullptr);

        Candidate cand = make_candidate(100, 100);
        cand.outputs[0].quality = QualityLevel::kExact;
        ValidationContext ctx = make_ctx(1, 100);
        ctx.downsample_factor = 4;
        const ValidationOutcome v = asm_.validate(cand, ctx);
        check(v.ok && v.result.quality == QualityLevel::kDegraded,
              "F-19：事实推导压过每路声明（两道都声明 EXACT 也不行）");
    }

    // ---- 抬高必须被拒：降采样时某路仍声明 EXACT 也不算"抬高"（声明值合法），
    //      但若某路声明的等级**高于引擎声明**，就是 quality_inflated ----
    {
        ConfigurableFacade facade(EngineReply{});
        ResourceLedger ledger(1ULL << 30);
        ManualClock clock;
        InMemoryResultStore store;
        TaskManager tasks(ledger, clock, store);
        ExecutionBackend backend(facade);
        ResultAssembler asm_(backend, tasks, clock, g_ids, nullptr);

        Candidate cand = make_candidate(100, 100);
        cand.outputs[0].quality = QualityLevel::kExact;
        ValidationContext ctx = make_ctx(1, 100);
        ctx.engine_declared_quality = QualityLevel::kDegraded; // 引擎自己只说 DEGRADED
        const ValidationOutcome v = asm_.validate(cand, ctx);
        check(!v.ok, "质量：某路声明高于引擎声明 → 拒绝");
        check(v.invalid.reason == "quality_inflated", "质量：reason = quality_inflated");
    }

    // ================= F-55 ⑧：多输出取最弱 =================
    {
        ConfigurableFacade facade(EngineReply{});
        ResourceLedger ledger(1ULL << 30);
        ManualClock clock;
        InMemoryResultStore store;
        TaskManager tasks(ledger, clock, store);
        ExecutionBackend backend(facade);
        ResultAssembler asm_(backend, tasks, clock, g_ids, nullptr);

        Candidate cand;
        // 三路：EXACT / EXPERIMENTAL / TOLERATED。最弱的是中间那个（不是最后一个）。
        const QualityLevel levels[3] = { QualityLevel::kExact, QualityLevel::kExperimental,
                                         QualityLevel::kTolerated };
        for (int i = 0; i < 3; ++i) {
            OutputDesc o = make_output(100);
            o.output_id = "out" + std::to_string(i);
            o.quality = levels[i];
            cand.outputs.push_back(std::move(o));
        }
        cand.fed_counts.push_back(100);

        ValidationContext ctx = make_ctx(3, 100);
        // 引擎声明最好的一档，三路输出各自声明不同等级——这样"取最弱"才有判别力：
        // 若引擎只声明 EXPERIMENTAL，那么声明 EXACT 的那一路会先被 ⑥ 判成抬高。
        ctx.engine_declared_quality = QualityLevel::kExact;

        const ValidationOutcome v = asm_.validate(cand, ctx);
        check(v.ok, "F-55⑧：三路输出通过校验");
        check(v.result.quality == QualityLevel::kExperimental,
              "F-55⑧：结果质量 = **最弱**的那一路（EXPERIMENTAL，不是最后一个 TOLERATED）");
    }

    // ================= 四段链路：成功路径 =================
    {
        EngineReply reply;
        reply.status = kEngineStatusOk;
        reply.outputs = { std::vector<double>(100, 0.5) };
        reply.written = { 100 };
        ConfigurableFacade facade(reply);

        ResourceLedger ledger(1ULL << 30);
        ManualClock clock;
        InMemoryResultStore store;
        TaskManager tasks(ledger, clock, store);
        ExecutionBackend backend(facade);
        RecordingDiagnosticsSink diag;
        ResultAssembler asm_(backend, tasks, clock, g_ids, &diag);

        const TaskId tid =
                tasks.create(AnalysisRequest{}, TaskClass::kInteractive, std::nullopt, 0);
        tasks.enqueue(tid);
        tasks.start(tid);

        ExecutionTask task;
        task.tid = tid;
        task.op_id = "fft.spectrum";
        task.engine_id = "engine.m2c";
        task.expected_output_count = 1;
        task.inputs.push_back(std::vector<double>(100, 0.5));

        domain::OpSpecView spec;
        spec.op_id = "fft.spectrum";
        spec.output_count = 1;

        ValidationContext ctx = make_ctx(1, 100);
        ctx.tid = tid;

        const AssembleOutcome out = asm_.run(task, spec, ctx, { std::uint64_t{ 100 } });
        check(out.ok, "四段：成功走完全程");
        check(out.reached == AssembleStage::kCommit, "四段：停在 commit");
        check(out.terminal == TaskState::kSucceeded, "四段：终态 Succeeded");
        check(out.result_id != 0, "四段：有 ResultId");
        check(store.size() == 1, "四段：结果已发布（store 里 1 条）");

        AnalysisResult got;
        check(store.query(out.result_id, &got), "四段：可按 ResultId 查回");
        check(got.task_id == tid, "四段：结果里的 task_id 对得上");
        check(got.outputs.size() == 1 && got.outputs[0].data.size() == 100,
              "四段：结果带 100 点载荷");
        check(got.quality == QualityLevel::kExact, "四段：质量 kExact");
        check(tasks.state_of(tid) == TaskState::kSucceeded, "四段：任务状态也是 Succeeded");
    }

    // ================= F-55 ⑦：任何一项失败 → 不产生可发布结果 =================
    {
        EngineReply reply;
        reply.status = kEngineStatusOk;
        reply.outputs = { std::vector<double>(100, 0.5) };
        reply.written = { 100 };
        ConfigurableFacade facade(reply);

        ResourceLedger ledger(1ULL << 30);
        ManualClock clock;
        InMemoryResultStore store;
        TaskManager tasks(ledger, clock, store);
        ExecutionBackend backend(facade);
        RecordingDiagnosticsSink diag;
        ResultAssembler asm_(backend, tasks, clock, g_ids, &diag);

        const TaskId tid =
                tasks.create(AnalysisRequest{}, TaskClass::kInteractive, std::nullopt, 0);
        tasks.enqueue(tid);
        tasks.start(tid);

        ExecutionTask task;
        task.tid = tid;
        task.op_id = "fft.spectrum";
        task.engine_id = "engine.m2c";
        task.expected_output_count = 1;
        task.inputs.push_back(std::vector<double>(100, 0.5));

        domain::OpSpecView spec;
        spec.op_id = "fft.spectrum";
        spec.output_count = 1;

        // 让校验失败：声明分析 50 点、实际喂入 100 点（F-20 的场景）。
        ValidationContext ctx = make_ctx(1, 50);
        ctx.tid = tid;
        ctx.plan_elements = { 100 };

        const AssembleOutcome out = asm_.run(task, spec, ctx, { std::uint64_t{ 100 } });
        check(!out.ok, "F-55⑦：校验失败 → 整体失败");
        check(out.reached == AssembleStage::kValidate, "F-55⑦：停在 validate 段");
        check(out.reason == "input_range_mismatch", "F-55⑦：原因是 input_range_mismatch");
        check(out.terminal == TaskState::kFailed, "F-55⑦：终态是 Failed（不是 Succeeded）");
        check(store.size() == 0, "F-55⑦：**published 为空**（一条结果都没有）");
        check(tasks.staged_bytes() == 0, "F-55⑦：暂存区为空（没有 stage 过）");
        check(diag.has_error("output_invalid"), "F-55⑦：按 error 级记 output_invalid");
        check(tasks.state_of(tid) == TaskState::kFailed, "F-55⑦：任务状态是 Failed");
    }

    // ---- M10 失败也要走完 commit（任务不能停在 Running） ----
    {
        EngineReply reply;
        reply.status = kEngineStatusInternalError;
        reply.error = "引擎炸了";
        ConfigurableFacade facade(reply);

        ResourceLedger ledger(1ULL << 30);
        ManualClock clock;
        InMemoryResultStore store;
        TaskManager tasks(ledger, clock, store);
        ExecutionBackend backend(facade);
        ResultAssembler asm_(backend, tasks, clock, g_ids, nullptr);

        const TaskId tid =
                tasks.create(AnalysisRequest{}, TaskClass::kInteractive, std::nullopt, 0);
        tasks.enqueue(tid);
        tasks.start(tid);

        ExecutionTask task;
        task.tid = tid;
        task.op_id = "fft.spectrum";
        task.engine_id = "engine.m2c";
        task.expected_output_count = 1;
        task.inputs.push_back(std::vector<double>(100, 0.5));
        domain::OpSpecView spec;
        spec.op_id = "fft.spectrum";
        spec.output_count = 1;
        ValidationContext ctx = make_ctx(1, 100);
        ctx.tid = tid;

        const AssembleOutcome out = asm_.run(task, spec, ctx, { std::uint64_t{ 100 } });
        check(!out.ok, "M10 失败：整体失败");
        check(out.reached == AssembleStage::kExec, "M10 失败：停在 exec 段");
        check(out.reason == "internal_error", "M10 失败：原因是 internal_error");
        check(out.terminal == TaskState::kFailed, "M10 失败：终态 Failed");
        check(store.size() == 0, "M10 失败：没有结果发布");
        check(tasks.state_of(tid) == TaskState::kFailed,
              "M10 失败：任务**离开了 Running**（否则关闭流程会一直等它）");
    }

    // ---- store 的 id 撞车必须**报失败**，不能静默保留旧载荷 ----
    //
    // 这条不是 M11 的断言，而是它依赖的那块地基：`promote_locked` 把
    // `store.commit()` 的返回值当成"结果已可见"。如果撞车时返回 true 却
    // 保留旧对象，任务会报 `Succeeded` 而 UI 按 result_id 查到**别人那份数据**
    // ——正是 §8.7 要消除的窗口，而且没有任何诊断。
    {
        InMemoryResultStore s;
        AnalysisResult a;
        a.result_id = 7;
        a.task_id = 100;
        a.channel_id = 1;
        AnalysisResult b = a;
        b.task_id = 200; // 同 id、不同任务 = 撞车
        b.channel_id = 2;

        std::string err;
        check(s.commit(a, &err), "store：首次提交成功");
        check(s.commit(a, &err), "store：同 id + 同 task 幂等（重复提交仍成功）");
        check(!s.commit(b, &err), "store：同 id + 不同 task 必须失败（撞车不得静默）");
        check(err == "result_id_collision", "store：撞车原因是 result_id_collision");

        AnalysisResult got;
        check(s.query(7, &got), "store：撞车后旧结果仍可查");
        check(got.task_id == 100, "store：撞车**没有**把旧结果覆盖成新任务的");
        check(s.size() == 1, "store：撞车没有多出一条记录");
    }

    // G1（P6 的 S2 前置）：acquire() 交出共享句柄，且**句柄比 erase 活得长**。
    //
    // 这条不是"再测一遍 query"：query 是拷贝，erase 之后拷贝当然还有效，
    // 那个断言永远绿。真正要证的是"存储里存的是共享对象"，所以必须：
    // ① acquire 拿句柄 → ② erase 把它从可查询集合摘掉 → ③ 句柄仍能读出原值，
    // 同时 ④ query 已经查不到。
    {
        InMemoryResultStore s;
        AnalysisResult r;
        r.result_id = 7001;
        r.task_id = 70;
        r.channel_id = 3;
        std::string err;
        check(s.commit(r, &err), "G1：提交成功");

        auto handle = s.acquire(7001);
        check(handle != nullptr, "G1：acquire 能取到已提交的结果");
        check(handle != nullptr && handle->channel_id == 3, "G1：句柄内容正确");
        check(s.acquire(9999) == nullptr, "G1：不存在的 id 返回空指针（不是抛异常）");

        // query 仍按值工作（兼容包装，P5 已冻结的调用点不改）
        AnalysisResult copy;
        check(s.query(7001, &copy) && copy.result_id == 7001, "G1：query 仍按值可用");

        check(s.erase(7001, &err), "G1：erase 成功");
        AnalysisResult gone;
        check(!s.query(7001, &gone), "G1：erase 之后 query 查不到");

        // 关键断言：句柄仍然有效，且值没被破坏。
        check(handle != nullptr && handle->result_id == 7001 && handle->channel_id == 3,
              "G1：erase 之后已发出的句柄仍然有效（P6 缩放时源数据还在）");
        check(handle.use_count() == 1, "G1：erase 之后只剩调用方这一个持有者");
    }

    // ================= P7-A2.5-1：result 号来自注入的端口 =================
    //
    // 断言写成"号**等于**源给的那个号"。只断言 `result_id != 0` 是不够的——
    // 计数器也非零，那样"改回 next_result_id_++"这条仍然绿。
    {
        struct FixedResultIds final : IResultIdSource
        {
            ResultId next_result() override { return 9002; }
        };

        EngineReply reply;
        reply.status = kEngineStatusOk;
        reply.outputs = { std::vector<double>(100, 0.5) };
        reply.written = { 100 };
        ConfigurableFacade facade(reply);

        ResourceLedger ledger(1ULL << 30);
        ManualClock clock;
        InMemoryResultStore store;
        TaskManager tasks(ledger, clock, store);
        ExecutionBackend backend(facade);

        FixedResultIds fixed;
        ResultAssembler asm_(backend, tasks, clock, fixed);

        const TaskId tid =
                tasks.create(AnalysisRequest{}, TaskClass::kInteractive, std::nullopt, 0);
        tasks.enqueue(tid);
        tasks.start(tid);

        ExecutionTask task;
        task.tid = tid;
        task.op_id = "fft.spectrum";
        task.engine_id = "engine.m2c";
        task.expected_output_count = 1;
        task.inputs.push_back(std::vector<double>(100, 0.5));

        domain::OpSpecView spec;
        spec.op_id = "fft.spectrum";
        spec.output_count = 1;

        ValidationContext ctx = make_ctx(1, 100);
        ctx.tid = tid;

        const AssembleOutcome out = asm_.run(task, spec, ctx, { std::uint64_t{ 100 } });
        check(out.ok, "A2.5：注入定值源时四段仍成功");
        check(out.result_id == 9002,
              "A2.5：result_id 必须取自注入的源（改回 next_result_id_++ 这条会红）");
        check(store.size() == 1, "A2.5：结果已按注入的号发布");
    }

    evidence.set_failures(failures);
    if (failures != 0) {
        std::printf("\n%d 条断言失败\n", failures);
        return 1;
    }
    std::printf("\n全部通过\n");
    return 0;
}
