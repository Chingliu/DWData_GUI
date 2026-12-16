// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// P6-S1 契约测试：`PlotSpec` 的不变量 I-1…I-7、I-9…I-11（设计 §3.7）
//
// ## 为什么先写这个文件
//
// 计划 §附录 B 写明：先写 I-5（单位与 kind 匹配）的断言，再写 `validate_spec()`。
// 顺序反了就会变成"实现完再补测试"，而那样补出来的测试**永远绿**——它测的是
// 实现已经做到的事，不是契约要求的事。
//
// ## 每条断言都必须能红
//
// 每个 `check` 对应一条不变量；`DVA_MUTATION` 段列出"改哪里会让哪条红"，
// 变异验证在提交前跑过（见提交信息）。
//
// ## 不测 I-8
//
// `spec_digest` 要规范化序列化，S2 才有；这里连类型都没有，不假装测了。

#include "dva/domain/PlotSpec.h"

#include <cstdio>
#include <string>
#include <vector>

#include "evidence.h"

namespace {

using namespace dva::domain;

int failures = 0;

dva::test::Evidence evidence(DVA_TEST_ID);

void check(bool ok, const char *what)
{
    evidence.add_assertions(1);
    if (!ok) {
        std::printf("[FAIL] %s\n", what);
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

/// 找某个码的诊断条数。
std::size_t count_code(const std::vector<PlotDiagnostic> &diags, const char *code)
{
    std::size_t n = 0;
    for (const PlotDiagnostic &d : diags) {
        if (d.code == code) {
            ++n;
        }
    }
    return n;
}

bool has_error(const std::vector<PlotDiagnostic> &diags)
{
    for (const PlotDiagnostic &d : diags) {
        if (d.level == DiagLevel::kError) {
            return true;
        }
    }
    return false;
}

/// 一条"合法"的基准：单面板、单系列、频率轴、单位一致、有追溯锚点。
struct Fixture
{
    PlotSpecHeader header;
    PlotPayload payload;
    std::vector<double> y;
    std::vector<double> x;

    Fixture()
    {
        y = { 0.0, -3.0, -6.0, -9.0 };
        x = { 1.0, 2.0, 3.0, 4.0 };

        SeriesSpec s;
        s.label = "幅值";
        s.role = SeriesRole::kLine;
        s.unit = "dB";
        s.y_axis = 0;
        header.series.push_back(s);

        PanelSpec p;
        p.title = "幅值";
        p.x_axis = AxisSpec::make_frequency(FrequencyAxis{});
        p.x_pres.label = "频率";
        p.x_pres.unit = "Hz";
        p.x_pres.value_kind = AxisValueKind::kDimensionless;
        AxisPresentation y_ax;
        y_ax.label = "幅值";
        y_ax.unit = "dB";
        y_ax.value_kind = AxisValueKind::kAmplitude;
        p.y_axes.push_back(y_ax);
        p.series_index.push_back(0);
        header.panels.push_back(p);

        header.spec_id = "1:mag_db";
        header.kind = PlotKind::kBode;
        header.form = RenderForm::kLine;
        header.title = "伯德图";
        header.trace.result_id = 1;
        header.trace.op_id = "spectrum.bode";
        header.trace.quality = QualityLevel::kExact;

        SeriesData sd;
        sd.y = y.data();
        sd.count = y.size();
        sd.x = x.data();
        payload.series.push_back(sd);
    }
};

} // namespace

int main()
{
    // ---------------------------------------------------------------- 基线
    {
        Fixture f;
        const auto diags = validate_spec(f.header, f.payload);
        check(!has_error(diags), "基线：合法 spec 无 error 级诊断");
    }

    // ---------------------------------------------------------------- I-1
    {
        Fixture f;
        f.payload.series.push_back(f.payload.series[0]); // 2 路载荷，1 路元数据
        const auto diags = validate_spec(f.header, f.payload);
        check(has_error(diags) && count_code(diags, "series_contract_violation") == 1,
              "I-1：payload 与 header 的系列数不等 → series_contract_violation（error）");
    }

    // ---------------------------------------------------------------- I-2
    {
        Fixture f;
        f.header.panels[0].series_index.push_back(0); // 同一系列画两次
        const auto diags = validate_spec(f.header, f.payload);
        check(count_code(diags, "series_contract_violation") == 1,
              "I-2：series_index 重复 → series_contract_violation");
    }
    {
        Fixture f;
        f.header.panels[0].series_index[0] = 9; // 越界
        const auto diags = validate_spec(f.header, f.payload);
        check(count_code(diags, "series_contract_violation") == 1,
              "I-2：series_index 越界 → series_contract_violation");
    }

    // ---------------------------------------------------------------- I-3a（合法空）
    {
        Fixture f;
        f.payload.series[0].y = nullptr;
        f.payload.series[0].count = 0;
        const auto diags = validate_spec(f.header, f.payload);
        check(!has_error(diags), "I-3a：合法空序列**不是错误**（P3 允许零样本通道）");
        check(count_code(diags, "empty_series") == 1,
              "I-3a：合法空序列留 empty_series 诊断（info，画空坐标系）");
    }

    // ---------------------------------------------------------------- I-3b（结构性非法）
    {
        Fixture f;
        f.payload.series[0].x = nullptr;
        f.payload.series[0].y = nullptr;
        f.payload.series[0].count = 5; // 说有 5 点却没有指针
        // x 也一并置空：夹具只破坏 y 这一件事（x 留着真指针而 count 超长，
        // 是生产里不存在的状态——而且会让下游按 count 走 x 的检查越界，
        // CI 的 ASan 2026-11-02 抓过一次）。
        const auto diags = validate_spec(f.header, f.payload);
        check(count_code(diags, "series_contract_violation") == 1,
              "I-3b：count > 0 但 y 为空 → series_contract_violation（拒绝渲染）");
    }

    // ---------------------------------------------------------------- I-4
    {
        Fixture f;
        f.header.panels[0].x_axis = AxisSpec::make_none(); // 无轴
        f.header.panels[0].x_pres.unit.clear();
        f.payload.series[0].x = nullptr; // 又不给显式 x
        const auto diags = validate_spec(f.header, f.payload);
        check(count_code(diags, "axis_needs_explicit_x") == 1,
              "I-4：kind=none 且没给显式 x → axis_needs_explicit_x");
    }
    {
        Fixture f;
        f.payload.series[0].x = nullptr; // frequency 轴可隐式推导
        const auto diags = validate_spec(f.header, f.payload);
        check(count_code(diags, "axis_needs_explicit_x") == 0,
              "I-4：frequency 轴允许隐式 x（用 resolution_hz）");
    }
    {
        Fixture f; // 阶次轴：**禁止**隐式 x（v1.1 裁决）
        f.header.panels[0].x_axis.kind = AxisSpec::Kind::order;
        f.header.panels[0].x_pres.unit = "order";
        f.payload.series[0].x = nullptr;
        const auto diags = validate_spec(f.header, f.payload);
        check(count_code(diags, "axis_needs_explicit_x") == 1,
              "I-4：order 轴禁止隐式 x → axis_needs_explicit_x");
    }

    // ---------------------------------------------------------------- I-5（单位与 kind）
    {
        Fixture f;
        f.header.panels[0].x_pres.unit = "s"; // frequency 轴却写秒
        const auto diags = validate_spec(f.header, f.payload);
        check(count_code(diags, "axis_unit_mismatch") == 1,
              "I-5：frequency 轴的单位写成 s → axis_unit_mismatch（拒绝渲染）");
    }
    {
        Fixture f;
        f.header.panels[0].x_axis = AxisSpec::make_none();
        f.header.panels[0].x_pres.unit = "g"; // none 轴必须空串
        const auto diags = validate_spec(f.header, f.payload);
        check(count_code(diags, "axis_unit_mismatch") == 1,
              "I-5：none 轴的单位必须为空串 → 写 g 即 axis_unit_mismatch");
    }
    {
        Fixture f;
        f.header.panels[0].x_axis.kind = AxisSpec::Kind::order;
        f.header.panels[0].x_pres.unit.clear(); // 空串 = 无量纲，与 order 混淆
        const auto diags = validate_spec(f.header, f.payload);
        check(count_code(diags, "axis_unit_mismatch") == 1,
              "I-5：order 轴必须显式写 order，空串判红");
    }
    {
        Fixture f; // log_scale 只允许 frequency
        f.header.panels[0].x_axis = AxisSpec::make_uniform_time(UniformTimeAxis{});
        f.header.panels[0].x_pres.unit = "s";
        f.header.panels[0].x_pres.log_scale = true;
        const auto diags = validate_spec(f.header, f.payload);
        check(count_code(diags, "axis_unit_mismatch") == 1,
              "I-5：log_scale 只允许 frequency 轴 → 时间轴开对数即红");
    }

    // ---------------------------------------------------------------- I-6
    {
        Fixture f;
        f.x = { 4.0, 3.0, 2.0, 1.0 }; // 频率轴倒序
        f.payload.series[0].x = f.x.data();
        const auto diags = validate_spec(f.header, f.payload);
        check(count_code(diags, "non_monotonic") == 1,
              "I-6：frequency 轴 x 非递增 → non_monotonic");
    }
    {
        Fixture f;
        f.header.panels[0].x_axis = AxisSpec::make_timestamped(TimestampedAxis{});
        f.header.panels[0].x_pres.unit = "s";
        f.x = { 0.0, 1.0, 1.0, 2.0 }; // 时间戳不严格单调
        f.payload.series[0].x = f.x.data();
        const auto diags = validate_spec(f.header, f.payload);
        check(count_code(diags, "non_monotonic") == 1,
              "I-6：timestamped 轴非严格单调 → non_monotonic（warn，可继续画）");
    }

    // ---------------------------------------------------------------- I-7
    {
        Fixture f;
        f.header.series[0].role = SeriesRole::kPhase;
        f.header.series[0].unit = "deg";
        f.header.panels[0].y_axes[0].unit = "deg";
        f.header.panels[0].y_axes[0].value_kind = AxisValueKind::kPhase;
        f.y = { -90.0, 10.0, 200.0, 30.0 }; // 混用 [-180,180] 与 [0,360]
        f.payload.series[0].y = f.y.data();
        const auto diags = validate_spec(f.header, f.payload);
        check(count_code(diags, "phase_wrap_inconsistent") == 1,
              "I-7：相位值域混用 → phase_wrap_inconsistent（warn）");
    }
    {
        Fixture f;
        f.header.series[0].role = SeriesRole::kPhase;
        f.header.series[0].unit = "deg";
        f.header.panels[0].y_axes[0].unit = "deg";
        f.y = { 0.0, 90.0, 180.0, 270.0 }; // 全部落在 [0,360]
        f.payload.series[0].y = f.y.data();
        const auto diags = validate_spec(f.header, f.payload);
        check(count_code(diags, "phase_wrap_inconsistent") == 0,
              "I-7：相位整体落在 [0,360] → 不报警（整条系列一致即可）");
    }

    {
        Fixture f; // 展开相位（真实 bode 就是这个形态，见 data_m2c/bode.phase.qbin）
        f.header.series[0].role = SeriesRole::kPhase;
        f.header.series[0].unit = "deg";
        f.header.panels[0].y_axes[0].unit = "deg";
        f.y = { -3541.7, -1000.0, 2000.0, 13339.7 };
        f.payload.series[0].y = f.y.data();
        const auto diags = validate_spec(f.header, f.payload);
        check(count_code(diags, "phase_wrap_inconsistent") == 0,
              "I-7：展开相位（跨度 > 360°）是合法约定 → 不报警");
    }

    // ---------------------------------------------------------------- I-9
    {
        Fixture f;
        f.header.series[0].unit = "g"; // 系列说 g，y 轴说 dB
        const auto diags = validate_spec(f.header, f.payload);
        check(count_code(diags, "unit_conflict") == 1,
              "I-9：系列单位与 y 轴单位不一致 → unit_conflict（拒绝渲染）");
    }
    {
        Fixture f;
        f.header.series[0].y_axis = 3; // 没有第 4 个 y 轴
        const auto diags = validate_spec(f.header, f.payload);
        check(count_code(diags, "unit_conflict") == 1, "I-9：y_axis 下标越界 → unit_conflict");
    }

    // ---------------------------------------------------------------- I-10
    {
        Fixture f;
        f.header.series[0].role = SeriesRole::kHeat; // 热力角色配线图形态
        const auto diags = validate_spec(f.header, f.payload);
        check(count_code(diags, "role_form_mismatch") == 1,
              "I-10：role=kHeat 配 form=kLine → role_form_mismatch");
    }

    // ---------------------------------------------------------------- I-11
    {
        Fixture f;
        f.header.trace.result_id = 0; // 没有结果锚点
        const auto diags = validate_spec(f.header, f.payload);
        check(count_code(diags, "no_trace_anchor") == 1,
              "I-11：result_id=0 且无 channel_ref → no_trace_anchor（图来源不明）");
    }
    {
        Fixture f; // 源信号图：没有 result_id，但有通道锚点（Q7）
        f.header.trace.result_id = 0;
        f.header.trace.channel_ref.test_run_id = 7;
        f.header.trace.channel_ref.channel_id = 2;
        f.header.trace.channel_ref.input_fingerprint = "blake3-256:abc";
        const auto diags = validate_spec(f.header, f.payload);
        check(count_code(diags, "no_trace_anchor") == 0,
              "I-11：源信号图有 channel_ref → 允许 result_id=0");
    }

    // ---------------------------------------------------------------- I-12（ADR-0035）
    {
        Fixture f;
        f.header.form = RenderForm::kHeatmap;
        f.header.series.clear();
        f.payload.series.clear();
        f.header.panels[0].series_index.clear();
        const auto diags = validate_spec(f.header, f.payload);
        check(count_code(diags, "matrix_shape_mismatch") == 1,
              "I-12：热力图没有矩阵载荷 → matrix_shape_mismatch（空白画布不许当正常结果）");
    }
    {
        Fixture f; // 给了矩阵就该过
        f.header.form = RenderForm::kHeatmap;
        f.header.series.clear();
        f.payload.series.clear();
        f.header.panels[0].series_index.clear();
        static std::vector<double> z(6, 1.0);
        f.payload.matrix.z = z.data();
        f.payload.matrix.rows = 2;
        f.payload.matrix.cols = 3;
        const auto diags = validate_spec(f.header, f.payload);
        check(count_code(diags, "matrix_shape_mismatch") == 0, "I-12：带矩阵的热力图通过");
    }

    // ---------------------------------------------------------------- 兼容矩阵
    {
        check(role_allowed(SeriesRole::kLine, RenderForm::kLine), "§3.7.1：kLine × kLine 允许");
        check(role_allowed(SeriesRole::kHeat, RenderForm::kHeatmap),
              "§3.7.1：kHeat × kHeatmap 允许");
        check(!role_allowed(SeriesRole::kHeat, RenderForm::kLine), "§3.7.1：kHeat × kLine 不允许");
        check(role_allowed(SeriesRole::kPhase, RenderForm::kMultiPanelLine),
              "§3.7.1：kPhase × kMultiPanelLine 允许（伯德图双面板，Q1）");
        check(role_allowed(SeriesRole::kMatrix, RenderForm::kHeatmap),
              "§3.7.1：kMatrix × kHeatmap 允许");
        check(!role_allowed(SeriesRole::kBar, RenderForm::kLine), "§3.7.1：kBar × kLine 不允许");
        check(role_allowed(SeriesRole::kParametric, RenderForm::kParametric),
              "§3.7.1：kParametric × kParametric 允许");
    }

    evidence.set_failures(failures);
    if (failures != 0) {
        std::printf("\n%d 条断言失败\n", failures);
        return 1;
    }
    std::printf("p6.plot_spec: PASS\n");
    return 0;
}
