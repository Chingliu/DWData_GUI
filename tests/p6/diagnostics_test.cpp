// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// P6-S5 诊断矩阵（设计 §4.3 码表 × §12 情形，GATE-P6-08）
//
// ## 这张表是"码 → 触发条件 → 级别"的唯一清单
//
// 门禁 `p6_gates --only diagnostics` 会**从源码里 grep 出所有 `make("码")`**，
// 与这张表比对：源码发出但表里没有 = 有人加了码没登记；表里有但源码没有 = 码被删了。
// 这样"码表"和"实现"不会各走各的。
//
// ## 为什么每条都要断言"级别"
//
// §4.3 有一列"可降级（是/否）"。级别不是装饰：`error` 拒绝渲染、`warn` 画+角标、
// `info` 只记账。**级别写错的后果比没有码更糟**——用户看到图了，以为没问题。

#include "dva/domain/PlotSpec.h"

#include <cmath>
#include <cstdio>
#include <limits>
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

/// 一条"合法"的基线：单面板、单系列、频率轴、单位一致、有追溯锚点。
struct Fixture
{
    PlotSpecHeader header;
    PlotPayload payload;
    std::vector<double> y{ 0.0, -3.0, -6.0 };
    std::vector<double> x{ 1.0, 2.0, 3.0 };

    Fixture()
    {
        SeriesSpec s;
        s.label = "幅值";
        s.role = SeriesRole::kLine;
        s.unit = "dB";
        header.series.push_back(s);

        PanelSpec p;
        p.title = "幅值";
        p.x_axis = AxisSpec::make_frequency(FrequencyAxis{});
        p.x_pres.label = "频率";
        p.x_pres.unit = "Hz";
        AxisPresentation ya;
        ya.label = "幅值";
        ya.unit = "dB";
        p.y_axes.push_back(ya);
        p.series_index.push_back(0);
        header.panels.push_back(p);

        header.spec_id = "1:mag";
        header.kind = PlotKind::kBode;
        header.form = RenderForm::kLine;
        header.title = "伯德图";
        header.trace.result_id = 1;
        header.trace.quality = QualityLevel::kExact;

        SeriesData sd;
        sd.y = y.data();
        sd.count = y.size();
        sd.x = x.data();
        payload.series.push_back(sd);
    }
};

std::vector<PlotDiagnostic> run(const Fixture &f)
{
    return validate_spec(f.header, f.payload);
}

bool has(const std::vector<PlotDiagnostic> &d, const char *code, DiagLevel level)
{
    for (const PlotDiagnostic &x : d) {
        if (x.code == code && x.level == level) {
            return true;
        }
    }
    return false;
}

bool has_any(const std::vector<PlotDiagnostic> &d, const char *code)
{
    for (const PlotDiagnostic &x : d) {
        if (x.code == code) {
            return true;
        }
    }
    return false;
}

} // namespace

int main()
{
    // ---------------------------------------------------------------- 基线
    {
        Fixture f;
        const auto d = run(f);
        check(!has_any(d, "empty_panel") && !has_any(d, "quality_degraded"),
              "基线：合法 spec 不产生 warn/info 噪声");
    }

    // ---------------------------------------------------------------- empty_panel（warn）
    {
        Fixture f;
        f.header.panels.clear();
        const auto d = run(f);
        check(has(d, "empty_panel", DiagLevel::kWarn), "empty_panel：无面板 → warn");
    }

    // ---------------------------------------------------------------- quality_degraded（warn）
    {
        Fixture f;
        f.header.trace.quality = QualityLevel::kDegraded;
        const auto d = run(f);
        check(has(d, "quality_degraded", DiagLevel::kWarn),
              "quality_degraded：DEGRADED → warn（**保留原始等级**，不改写成 EXACT）");
    }

    // ---------------------------------------------------------------- axis_spec_incomplete（warn）
    {
        Fixture f;
        f.header.panels[0].x_axis = AxisSpec::make_none();
        f.header.panels[0].x_pres.unit.clear();
        const auto d = run(f);
        check(has(d, "axis_spec_incomplete", DiagLevel::kWarn),
              "axis_spec_incomplete：kind=none 但有系列 → warn（横坐标退回下标）");
    }

    // ---------------------------------------------------------------- nonfinite_points（warn）
    {
        Fixture f;
        f.y[1] = std::numeric_limits<double>::quiet_NaN();
        const auto d = run(f);
        check(has(d, "nonfinite_points", DiagLevel::kWarn),
              "nonfinite_points：有 NaN → warn（该段断线，不丢整条）");
        // 关键：**不拒绝渲染**
        bool rejected = false;
        for (const PlotDiagnostic &x : d) {
            if (x.level == DiagLevel::kError) {
                rejected = true;
            }
        }
        check(!rejected, "nonfinite_points：不产生 error（有坏点 ≠ 整段没数据）");
    }

    // ---------------------------------------------------------------- source_incomplete（warn）
    {
        Fixture f;
        f.header.runtime.resize(1);
        f.header.runtime[0].source_complete = false;
        const auto d = run(f);
        check(has(d, "source_incomplete", DiagLevel::kWarn),
              "source_incomplete：源未完整驻留 → warn");
    }

    // ---------------------------------------------------------------- 既有码的级别复核
    {
        Fixture f;
        f.header.series[0].unit = "g"; // 与 y 轴 dB 不符
        check(has(run(f), "unit_conflict", DiagLevel::kError), "unit_conflict：error（拒绝渲染）");
    }
    // **axis_shape_mismatch 不在这里测**：它要比较 x 与 y 的**长度**，而
    // `validate_spec` 只拿到裸指针、拿不到 x 的长度——这个判据只能在 Builder
    // 里做（那里两个 vector 都在手）。在 validate 里"造一个长度不符"只会读到
    // 数组外（UB），得到一个看似通过、实则未定义行为的断言。
    {
        Fixture f;
        f.header.form = RenderForm::kHeatmap;
        f.header.series.clear();
        f.payload.series.clear();
        f.header.panels[0].series_index.clear();
        check(has(run(f), "matrix_shape_mismatch", DiagLevel::kError),
              "matrix_shape_mismatch：热力图无矩阵 → error（空白画布不许当正常）");
    }
    {
        Fixture f;
        f.header.trace.result_id = 0;
        check(has(run(f), "no_trace_anchor", DiagLevel::kError),
              "no_trace_anchor：无追溯锚点 → error（图说不清自己从哪来）");
    }
    {
        Fixture f;
        f.payload.series[0].y = nullptr;
        f.payload.series[0].count = 0;
        check(has(run(f), "empty_series", DiagLevel::kInfo),
              "empty_series：合法空 → **info**（不是 error，P3 允许零样本通道）");
    }
    {
        Fixture f;
        f.header.panels[0].x_pres.unit = "s";
        check(has(run(f), "axis_unit_mismatch", DiagLevel::kError),
              "axis_unit_mismatch：单位与 kind 不符 → error");
    }
    {
        Fixture f;
        f.header.series[0].role = SeriesRole::kHeat;
        check(has(run(f), "role_form_mismatch", DiagLevel::kError),
              "role_form_mismatch：角色×形态不合法 → error");
    }
    {
        Fixture f;
        f.x = { 4.0, 3.0, 2.0 };
        f.payload.series[0].x = f.x.data();
        check(has(run(f), "non_monotonic", DiagLevel::kWarn),
              "non_monotonic：频率轴 x 非递增 → warn（能画，要角标）");
    }
    {
        Fixture f;
        f.header.series[0].role = SeriesRole::kPhase;
        f.header.series[0].unit = "deg";
        f.header.panels[0].y_axes[0].unit = "deg";
        f.y = { -90.0, 10.0, 200.0 };
        f.payload.series[0].y = f.y.data();
        check(has(run(f), "phase_wrap_inconsistent", DiagLevel::kWarn),
              "phase_wrap_inconsistent：相位值域混用 → warn");
    }

    evidence.set_failures(failures);
    if (failures != 0) {
        std::printf("\n%d 条断言失败\n", failures);
        return 1;
    }
    std::printf("p6.diagnostics: PASS\n");
    return 0;
}
