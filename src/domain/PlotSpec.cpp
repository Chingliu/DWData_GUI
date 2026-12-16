// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `PlotSpec` 的不变量校验（P6-S1，设计 §3.3/§3.7）
//
// 纯函数：不抛异常、不碰全局状态、不改入参。照 P5 `ResultAssembler::validate()`
// 的做法——纯函数才测得动（F-55 的六种非法输出就是靠这一点逐条构造的）。
//
// ## 诊断码从哪来
//
// 全部来自设计 §4.3 的码表，**不在这里发明新码**。码表与情形矩阵的恒等式
// （26 条码 − 21 条情形 = 5 条子码）由 `GATE-P6-08` 守；在实现里加一个
// 表外的码，那条恒等式就破了，而门禁不会知道。

#include "dva/domain/PlotSpec.h"

#include <cmath>
#include <string>

namespace dva {
namespace domain {

namespace {

PlotDiagnostic make(const char *code, DiagLevel level, std::string subject, std::string detail)
{
    PlotDiagnostic d;
    d.code = code;
    d.level = level;
    d.stage = DiagStage::kBuild;
    d.subject = std::move(subject);
    d.detail = std::move(detail);
    return d;
}

/// §3.3 的单位词表。**封闭词表**：绑定表与门禁共用同一份（这里实现，门禁读它）。
const char *unit_for(AxisSpec::Kind kind)
{
    switch (kind) {
    case AxisSpec::Kind::uniform_time:
    case AxisSpec::Kind::timestamped:
        return "s";
    case AxisSpec::Kind::frequency:
        return "Hz";
    case AxisSpec::Kind::order:
        return "order";
    case AxisSpec::Kind::rpm:
        return "rpm";
    case AxisSpec::Kind::angle:
        return "deg";
    case AxisSpec::Kind::none:
        return "";
    }
    return nullptr;
}

/// §3.3 规则 2：哪些 kind 允许隐式推导 x。
bool allows_implicit_x(AxisSpec::Kind kind)
{
    return kind == AxisSpec::Kind::uniform_time || kind == AxisSpec::Kind::frequency;
}

/// 相位值域：**三种合法约定**，混用才报警。
///
/// 1. 包络到 [-180,180]（常见于单频相位）；
/// 2. 包络到 [0,360]；
/// 3. **展开相位**（unwrapped）——范围可以远超 360。
///
/// 第 3 条是 2026-10-29 用**真实数据**补上的：旧算法（m2c）的 bode 相位实测
/// 跨 `-3541.7 … 13339.7` 度（`data_m2c/bode.phase.qbin`），旧系统那张伯德图
/// 的相位轴也是 `-10000…10000`。原来只认前两种，于是**每一张真实伯德图都会
/// 报 phase_wrap_inconsistent**——那不是数据错，是判据错。
bool phase_range_consistent(const double *y, std::size_t n)
{
    double lo = y[0];
    double hi = y[0];
    for (std::size_t i = 1; i < n; ++i) {
        lo = (y[i] < lo) ? y[i] : lo;
        hi = (y[i] > hi) ? y[i] : hi;
    }
    // 展开相位：跨度超过一整圈，说明它本来就不打算包络。
    if (hi - lo > 360.0) {
        return true;
    }
    bool all_signed = true;
    bool all_unsigned = true;
    for (std::size_t i = 0; i < n; ++i) {
        if (y[i] < -180.0 || y[i] > 180.0) {
            all_signed = false;
        }
        if (y[i] < 0.0 || y[i] > 360.0) {
            all_unsigned = false;
        }
    }
    return all_signed || all_unsigned;
}

} // namespace

bool role_allowed(SeriesRole role, RenderForm form)
{
    switch (role) {
    case SeriesRole::kLine:
        // 极坐标曲线就是一条折线（极坐标下的一串点），所以 kLine 也允许 kPolar。
        //
        // **这是对设计 §3.7.1 的一处修正**：那张矩阵里 `kPolar` 整列是 ❌，
        // 意味着 `plot.polar` 无论给什么角色都过不了 I-10——极坐标**永远画不出来**。
        // 实现到 S5 才发现（矩阵是判据，所以它直接让整张图不合法）。
        return form == RenderForm::kLine || form == RenderForm::kMultiPanelLine
                || form == RenderForm::kPolar;
    case SeriesRole::kBand:
    case SeriesRole::kPhase:
        // 相位在首批是"独立面板上的系列"（Q1：伯德图上下双面板），
        // 所以 kLine 与 kMultiPanelLine 都允许。
        return form == RenderForm::kLine || form == RenderForm::kMultiPanelLine;
    case SeriesRole::kHeat:
    case SeriesRole::kMatrix:
        return form == RenderForm::kHeatmap;
    case SeriesRole::kBar:
        return form == RenderForm::kBar;
    case SeriesRole::kParametric:
        return form == RenderForm::kParametric;
    }
    return false;
}

std::vector<PlotDiagnostic> validate_spec(const PlotSpecHeader &header, const PlotPayload &payload)
{
    std::vector<PlotDiagnostic> diags;

    // ---- I-1：载荷与元数据的系列数必须相等 ----
    if (payload.series.size() != header.series.size()) {
        diags.push_back(make("series_contract_violation", DiagLevel::kError, "payload",
                             "载荷 " + std::to_string(payload.series.size()) + " 路，元数据 "
                                     + std::to_string(header.series.size()) + " 路"));
        // 数量不等时后面的下标校验没有意义，直接返回，避免刷屏式的次生诊断。
        return diags;
    }

    // ---- empty_panel：没有面板（§4.3，warn）----
    if (header.panels.empty()) {
        diags.push_back(
                make("empty_panel", DiagLevel::kWarn, "header", "没有任何面板：画不出任何东西"));
    }

    // ---- quality_degraded：结果不是 kExact（§4.3，warn）----
    //
    // **保留原始等级**，只是加一条诊断——把 DEGRADED 改成 EXACT 才是罪。
    if (header.trace.quality != QualityLevel::kExact) {
        diags.push_back(make("quality_degraded", DiagLevel::kWarn, "trace.quality",
                             std::string("结果质量为 ") + to_string(header.trace.quality)
                                     + "，读数需谨慎"));
    }

    // ---- I-2：面板的 series_index 必须在范围内且不重复 ----
    for (std::size_t pi = 0; pi < header.panels.size(); ++pi) {
        const PanelSpec &panel = header.panels[pi];
        bool bad = false;
        std::string detail;
        for (std::size_t i = 0; i < panel.series_index.size(); ++i) {
            const std::size_t idx = panel.series_index[i];
            if (idx >= header.series.size()) {
                bad = true;
                detail = "series_index[" + std::to_string(i) + "]=" + std::to_string(idx)
                        + " 越界（共 " + std::to_string(header.series.size()) + " 路）";
                break;
            }
            for (std::size_t j = 0; j < i; ++j) {
                if (panel.series_index[j] == idx) {
                    bad = true;
                    detail = "series_index 重复引用 " + std::to_string(idx);
                    break;
                }
            }
            if (bad) {
                break;
            }
        }
        if (bad) {
            diags.push_back(make("series_contract_violation", DiagLevel::kError,
                                 "panel[" + std::to_string(pi) + "]", detail));
        }
    }

    // ---- I-3a / I-3b：系列载荷的结构性合法/非法 ----
    for (std::size_t i = 0; i < payload.series.size(); ++i) {
        const SeriesData &sd = payload.series[i];
        const std::string where = "series[" + std::to_string(i) + "]";
        if (sd.count == 0) {
            // 合法空：P3 明文允许零样本通道（ChannelQuality::Empty）。
            // **不是错误**——画空坐标系 + 一条 info 诊断。
            diags.push_back(make("empty_series", DiagLevel::kInfo, where, "上游声明成功但无点"));
            continue;
        }
        if (sd.y == nullptr) {
            diags.push_back(make("series_contract_violation", DiagLevel::kError, where,
                                 "声称 " + std::to_string(sd.count) + " 点但 y 为空"));
        }
    }

    // ---- nonfinite_points：存在 NaN/Inf（§4.3，render 阶段，warn）----
    //
    // 不拒绝渲染：该段断线、其余照画。整条丢弃等于把"有一个坏点"变成"整段没数据"。
    for (std::size_t i = 0; i < payload.series.size(); ++i) {
        const SeriesData &sd = payload.series[i];
        if (sd.y == nullptr || sd.count == 0) {
            continue;
        }
        std::size_t bad = 0;
        for (std::size_t k = 0; k < sd.count; ++k) {
            if (!std::isfinite(sd.y[k])) {
                ++bad;
            }
        }
        if (bad > 0) {
            diags.push_back(make("nonfinite_points", DiagLevel::kWarn,
                                 "series[" + std::to_string(i) + "]",
                                 std::to_string(bad) + " 个 NaN/Inf，该段断线"));
        }
    }

    // ---- I-4 / I-5：轴语义与单位 ----
    for (std::size_t pi = 0; pi < header.panels.size(); ++pi) {
        const PanelSpec &panel = header.panels[pi];
        const std::string where = "panel[" + std::to_string(pi) + "]";
        const AxisSpec::Kind kind = panel.x_axis.kind;

        // I-5：单位必须在词表里且与 kind 匹配。
        const char *expected = unit_for(kind);
        if (expected != nullptr && panel.x_pres.unit != expected) {
            diags.push_back(make("axis_unit_mismatch", DiagLevel::kError, where,
                                 std::string("x 轴 kind 要求单位 \"") + expected + "\"，实际 \""
                                         + panel.x_pres.unit + "\""));
        }
        // axis_spec_incomplete：面板有系列但 x 轴 kind 是 none（§4.3，warn）
        if (kind == AxisSpec::Kind::none && !panel.series_index.empty()) {
            diags.push_back(make("axis_spec_incomplete", DiagLevel::kWarn, where,
                                 "x 轴 kind=none 但有系列：横坐标只能退回下标"));
        }

        // I-5 附加：log_scale 只允许 frequency 轴（旧系统给时间轴套对数的翻版）。
        if (panel.x_pres.log_scale && kind != AxisSpec::Kind::frequency) {
            diags.push_back(make("axis_unit_mismatch", DiagLevel::kError, where,
                                 "log_scale 只允许 frequency 轴"));
        }

        // I-4：不给显式 x 时，kind 必须能隐式推导。
        if (!allows_implicit_x(kind)) {
            for (std::size_t idx : panel.series_index) {
                if (idx < payload.series.size() && payload.series[idx].count > 0
                    && payload.series[idx].x == nullptr) {
                    diags.push_back(make("axis_needs_explicit_x", DiagLevel::kError,
                                         "series[" + std::to_string(idx) + "]",
                                         "该 kind 必须显式给 x"));
                }
            }
        }
    }

    // ---- I-6：x 单调性（只对给了显式 x 的系列判） ----
    for (std::size_t i = 0; i < payload.series.size(); ++i) {
        const SeriesData &sd = payload.series[i];
        // y 已经结构性非法（I-3b）的系列**不再出质量诊断**：它被拒绝渲染，
        // 角标无从挂起——与上面 nonfinite_points 段对 y 空的跳过同一口径。
        // 2026-11-02 CI 的 ASan 抓到：I-3b 夹具（y=nullptr，count 超出 x 实际
        // 长度）让这里按 count 走 x 越界读。guard 不看 y 就是有洞。
        if (sd.x == nullptr || sd.y == nullptr || sd.count < 2) {
            continue;
        }
        // 找出这条系列挂在哪个面板上，才知道轴 kind。
        AxisSpec::Kind kind = AxisSpec::Kind::none;
        bool found = false;
        for (const PanelSpec &panel : header.panels) {
            for (std::size_t idx : panel.series_index) {
                if (idx == i) {
                    kind = panel.x_axis.kind;
                    found = true;
                    break;
                }
            }
            if (found) {
                break;
            }
        }
        if (kind != AxisSpec::Kind::frequency && kind != AxisSpec::Kind::timestamped) {
            continue;
        }
        bool increasing = true;
        for (std::size_t k = 1; k < sd.count; ++k) {
            if (!(sd.x[k] > sd.x[k - 1])) {
                increasing = false;
                break;
            }
        }
        if (!increasing) {
            // 级别按 §4.3 的码表（warn）：能画，但要角标。
            diags.push_back(make("non_monotonic", DiagLevel::kWarn,
                                 "series[" + std::to_string(i) + "]",
                                 kind == AxisSpec::Kind::frequency ? "frequency 轴 x 非严格递增"
                                                                   : "时间戳非严格单调"));
        }
    }

    // ---- I-7：相位值域 ----
    for (std::size_t i = 0; i < header.series.size() && i < payload.series.size(); ++i) {
        if (header.series[i].role != SeriesRole::kPhase) {
            continue;
        }
        const SeriesData &sd = payload.series[i];
        if (sd.y == nullptr || sd.count == 0) {
            continue;
        }
        if (!phase_range_consistent(sd.y, sd.count)) {
            diags.push_back(make("phase_wrap_inconsistent", DiagLevel::kWarn,
                                 "series[" + std::to_string(i) + "]",
                                 "相位混用 [-180,180] 与 [0,360]"));
        }
    }

    // ---- I-9：系列单位 == 所属 y 轴单位 ----
    for (std::size_t pi = 0; pi < header.panels.size(); ++pi) {
        const PanelSpec &panel = header.panels[pi];
        for (std::size_t idx : panel.series_index) {
            if (idx >= header.series.size()) {
                continue; // I-2 已经报过
            }
            const SeriesSpec &s = header.series[idx];
            if (s.y_axis >= panel.y_axes.size()) {
                diags.push_back(make("unit_conflict", DiagLevel::kError,
                                     "series[" + std::to_string(idx) + "]",
                                     "y_axis=" + std::to_string(s.y_axis) + " 越界（面板有 "
                                             + std::to_string(panel.y_axes.size()) + " 个 y 轴）"));
                continue;
            }
            if (s.unit != panel.y_axes[s.y_axis].unit) {
                diags.push_back(make("unit_conflict", DiagLevel::kError,
                                     "series[" + std::to_string(idx) + "]",
                                     "系列单位 \"" + s.unit + "\" 与 y 轴单位 \""
                                             + panel.y_axes[s.y_axis].unit + "\" 不一致"));
            }
        }
    }

    // ---- I-10：角色与形态的兼容矩阵 ----
    for (std::size_t i = 0; i < header.series.size(); ++i) {
        if (!role_allowed(header.series[i].role, header.form)) {
            diags.push_back(make("role_form_mismatch", DiagLevel::kError,
                                 "series[" + std::to_string(i) + "]",
                                 "该角色不被当前渲染形态支持"));
        }
    }

    // ---- I-12：热力图必须带矩阵（ADR-0035）----
    //
    // 没有矩阵的热力图会画出一张空白画布——而"空白"看起来像"这段没有能量"，
    // 是最容易被当成正常结果的一种错误。
    if (header.form == RenderForm::kHeatmap) {
        const MatrixData &m = payload.matrix;
        if (m.z == nullptr || m.rows == 0 || m.cols == 0) {
            diags.push_back(make("matrix_shape_mismatch", DiagLevel::kError, "payload.matrix",
                                 "热力图没有矩阵载荷（z 为空或 rows/cols 为 0）"));
        }
    }

    // ---- source_incomplete：源数据未完整驻留（§4.3，warn）----
    for (std::size_t i = 0; i < header.runtime.size(); ++i) {
        if (!header.runtime[i].source_complete) {
            diags.push_back(make("source_incomplete", DiagLevel::kWarn,
                                 "runtime[" + std::to_string(i) + "]",
                                 "源数据未完整驻留（缩略图或已释放）"));
        }
    }

    // ---- I-11：追溯锚点 ----
    if (header.trace.result_id == 0 && !header.trace.channel_ref.valid()) {
        diags.push_back(make("no_trace_anchor", DiagLevel::kError, "trace",
                             "result_id=0 且 channel_ref 无效：图说不清自己从哪来"));
    }

    return diags;
}

} // namespace domain
} // namespace dva
