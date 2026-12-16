// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// M1：结果 + 绑定表 → PlotSpec（P6-S2，设计 §5.2）
//
// 纯函数：不建 widget、不碰 Qt、不读文件。输入 `shared_ptr<const AnalysisResult>`
// 与一条 `PlotBinding`，输出 Header + Payload + 诊断。
//
// ## 为什么用共享句柄而不是 const&
//
// Payload 里的指针指向结果内部的数组，`keep_alive` 必须持有它。若签名是
// `const AnalysisResult&`，Builder 拿不到所有权，只能拷一份（92 MB 量级）或
// 假设调用方活得比图长——后者就是"悬空指针，缩放一次就崩"（ADR-0029）。

#include "dva/ui/PlotSpecBuilder.h"

#include <algorithm>
#include <cstddef>

namespace dva {
namespace ui {

namespace {

domain::PlotDiagnostic make(const char *code, domain::DiagLevel level, std::string subject,
                            std::string detail)
{
    domain::PlotDiagnostic d;
    d.code = code;
    d.level = level;
    d.stage = domain::DiagStage::kBuild;
    d.subject = std::move(subject);
    d.detail = std::move(detail);
    return d;
}

const application::OutputDesc *output_at(const application::AnalysisResult &r, std::size_t idx)
{
    if (idx >= r.outputs.size()) {
        return nullptr;
    }
    return &r.outputs[idx];
}

const char *kind_name(domain::PlotKind kind)
{
    switch (kind) {
    case domain::PlotKind::kTimeSeries:
        return "时域波形";
    case domain::PlotKind::kBode:
        return "伯德图";
    case domain::PlotKind::kEnvelope:
        return "包络谱";
    case domain::PlotKind::kOrderSpectrum:
        return "阶次谱";
    case domain::PlotKind::kOrderTrack:
        return "阶次追踪";
    case domain::PlotKind::kOrderRpm:
        return "阶次-转速";
    case domain::PlotKind::kFreqRpm:
        return "频率-转速";
    case domain::PlotKind::kFreqTime:
        return "频率-时间";
    case domain::PlotKind::kWaterfall:
        return "瀑布图";
    case domain::PlotKind::kPolar:
        return "极坐标图";
    case domain::PlotKind::kOrbit:
        return "轴心轨迹";
    case domain::PlotKind::kDecomposition:
        return "信号分解";
    case domain::PlotKind::kMorphology:
        return "形态学滤波";
    case domain::PlotKind::kLttb:
        return "LTTB 抽样对照";
    case domain::PlotKind::kFeature:
        return "特征参数";
    case domain::PlotKind::kTrend:
        return "趋势预测";
    case domain::PlotKind::kOther:
        return "图谱";
    }
    return "图谱";
}

domain::AxisValueKind value_kind_for(const std::string &role, const std::string &unit)
{
    if (role == "phase" || unit == "deg") {
        return domain::AxisValueKind::kPhase;
    }
    if (unit == "rpm") {
        return domain::AxisValueKind::kRpm;
    }
    if (unit.empty()) {
        return domain::AxisValueKind::kDimensionless;
    }
    return domain::AxisValueKind::kAmplitude;
}

} // namespace

BuildResult build_plot_spec(std::shared_ptr<const application::AnalysisResult> result,
                            const PlotBinding &binding)
{
    BuildResult out;
    if (result == nullptr) {
        out.diagnostics.push_back(make("no_binding", domain::DiagLevel::kError, "result",
                                       "结果句柄为空（应先 acquire()）"));
        return out;
    }

    domain::PlotSpecHeader &h = out.spec.header;
    domain::PlotPayload &p = out.spec.payload;

    h.kind = binding.kind;
    h.form = binding.form;
    h.title = kind_name(binding.kind); // 上屏给人看，不是 op_id
    h.spec_id = std::to_string(result->result_id) + ":" + binding.op_id;

    // ---- B 区：追溯（原样搬运，不改写上游诊断）----
    h.trace.result_id = result->result_id;
    h.trace.task_id = result->task_id;
    h.trace.op_id = result->op_id.empty() ? binding.op_id : result->op_id;
    h.trace.op_version = result->op_version;
    h.trace.engine_id = result->engine_id;
    h.trace.engine_version = result->engine_version;
    h.trace.input_fingerprint = result->input_fingerprint;
    h.trace.quality = result->quality;
    h.trace.diagnostics = result->diagnostics;
    h.trace.produced_unix_ms = result->finished_unix_ms;
    for (const application::InputRange &r : result->input_ranges) {
        // 用**样本下标**而不是秒：秒要采样率，而区间本身是样本区间。
        domain::PlotRangeRef ref;
        ref.start = static_cast<double>(r.start);
        ref.length = static_cast<double>(r.analysed_count);
        ref.unit = "samples";
        h.trace.ranges.push_back(ref);
    }
    // 源信号图之外的图都有 result_id，channel_ref 留空是合法的（I-11 满足）。

    // ---- A 区：先按 claim 建面板骨架 ----
    // 面板数 = max(非 expand 的 y claim 的 panel)+1（没有非 expand 的 y claim 时是 1 个，
    // 若全部 y claim 都带 `expand:"rows"` 则留 0 个——它们各自 push 面板）。
    //
    // **expand 型 claim 不占骨架槽位**（2026-11-13 修）：骨架原先把 expand claim 的
    // `panel` 也算进来，于是 decomp（imf panel 0 / mag panel 1，两者都 expand）
    // 会先留出 2 个**永远填不满**的空面板——它们被画在整张图最前面，而渲染器
    // 对空面板一律写"数据长度不一致，无法绘制"，用户看到的就是两个假故障。
    // expand 型 claim 每行 push 一张自己的面板（见下方），不缺槽位。
    std::uint8_t max_panel = 0;
    bool any_y = false;
    bool any_expand = false;
    std::uint8_t max_logical_panel = 0;
    for (const BindingClaim &c : binding.claims) {
        if (c.role != "y") {
            continue;
        }
        max_logical_panel = std::max(max_logical_panel, c.panel);
        if (c.expand == "rows") {
            any_expand = true;
            continue;
        }
        max_panel = std::max(max_panel, c.panel);
        any_y = true;
    }
    h.panels.resize(any_y ? static_cast<std::size_t>(max_panel) + 1 : 1);
    if (!any_y && any_expand) {
        h.panels.clear(); // 由 expand 分支逐行创建
    }
    h.layout.rows = static_cast<std::uint8_t>(h.panels.size());
    h.layout.cols = 1;

    // ---- 热力图：矩阵载荷（ADR-0035）----
    if (binding.matrix.present) {
        // `matrix.values/rows/cols` **不是 claim**（它们是矩阵字段），所以不能
        // 只查 claims——必须走 `output_index` 表。第一版就是只查 claims，
        // 结果 z 永远填不进去，报 matrix_shape_mismatch。
        const auto idx_of = [&binding](const std::string &name) -> std::size_t {
            const auto it = binding.output_index.find(name);
            return (it == binding.output_index.end()) ? static_cast<std::size_t>(-1) : it->second;
        };
        const std::size_t zi = idx_of(binding.matrix.values);
        const std::size_t ri = idx_of(binding.matrix.rows);
        const std::size_t ci = idx_of(binding.matrix.cols);
        const application::OutputDesc *z =
                (zi == static_cast<std::size_t>(-1)) ? nullptr : output_at(*result, zi);
        const application::OutputDesc *rows =
                (ri == static_cast<std::size_t>(-1)) ? nullptr : output_at(*result, ri);
        const application::OutputDesc *cols =
                (ci == static_cast<std::size_t>(-1)) ? nullptr : output_at(*result, ci);
        if (z == nullptr || rows == nullptr || cols == nullptr || rows->data.empty()
            || cols->data.empty()) {
            out.diagnostics.push_back(make("matrix_shape_mismatch", domain::DiagLevel::kError,
                                           "matrix", "矩阵的输出缺失（values/rows/cols）"));
        } else {
            p.matrix.z = z->data.data();
            p.matrix.rows = static_cast<std::uint32_t>(rows->data[0]);
            p.matrix.cols = static_cast<std::uint32_t>(cols->data[0]);
            p.matrix.keep_alive = result;
            // 轴值数组（可选）：给了就用来定轴范围，没给就让渲染器用下标
            // **长度必须与 rows/cols 对上才挂**：`MatrixData` 里没有长度字段，
            // 渲染器按 `x[cols-1]` / `y[rows-1]` 取值。fretime 的 x 是时间（96 点）
            // 而 cols 是 2049——直接挂上去就是**越界读**，而且读到的值是脏的，
            // 表现为"同一页每次渲染像素略有不同"（实测 Windows L1=0.0132、
            // 麒麟直接超阈值）。这种 bug 只在跨平台重跑时才暴露。
            for (const BindingClaim &c : binding.claims) {
                if (c.role == "x_axis_values") {
                    const application::OutputDesc *o = output_at(*result, c.output_index);
                    if (o != nullptr && o->data.size() == p.matrix.cols) {
                        p.matrix.x = o->data.data();
                    } else if (o != nullptr && !o->data.empty()) {
                        out.diagnostics.push_back(make(
                                "axis_shape_mismatch", domain::DiagLevel::kWarn, "matrix.col_axis",
                                "列轴值有 " + std::to_string(o->data.size()) + " 个，矩阵有 "
                                        + std::to_string(p.matrix.cols) + " 列；退回下标"));
                    }
                } else if (c.role == "y_axis_values") {
                    const application::OutputDesc *o = output_at(*result, c.output_index);
                    if (o != nullptr && o->data.size() == p.matrix.rows) {
                        p.matrix.y = o->data.data();
                    } else if (o != nullptr && !o->data.empty()) {
                        out.diagnostics.push_back(make(
                                "axis_shape_mismatch", domain::DiagLevel::kWarn, "matrix.row_axis",
                                "行轴值有 " + std::to_string(o->data.size()) + " 个，矩阵有 "
                                        + std::to_string(p.matrix.rows) + " 行；退回下标"));
                    }
                }
            }
            // 面板：热力图只有一个面板。**X 轴 kind 从绑定表的 `matrix.col_axis` 读**——
            // 不从 claim 猜：claim 只给单位，kind 决定"这是频率还是时间"，
            // 猜错的表现是轴标签对、刻度全错。
            h.panels[0].title = kind_name(binding.kind);
            domain::AxisSpec::Kind col_kind = domain::AxisSpec::Kind::none;
            if (!domain::axis_kind_from_name(binding.matrix.col_axis, &col_kind)) {
                out.diagnostics.push_back(
                        make("no_binding", domain::DiagLevel::kWarn, "matrix",
                             "matrix.col_axis 不认识：" + binding.matrix.col_axis));
            }
            h.panels[0].x_axis.kind = col_kind;
            for (const BindingClaim &c : binding.claims) {
                if (c.role == "x_axis_values") {
                    h.panels[0].x_pres.label = c.label;
                    h.panels[0].x_pres.unit = c.unit;
                    h.panels[0].x_pres.value_kind = domain::AxisValueKind::kDimensionless;
                } else if (c.role == "y_axis_values") {
                    domain::AxisPresentation ax;
                    ax.label = c.label;
                    ax.unit = c.unit;
                    ax.value_kind = value_kind_for(c.role, c.unit);
                    h.panels[0].y_axes.push_back(ax);
                }
            }
        }
    }

    // ---- x 轴：绑定表里 role=="x" 的 claim（按面板解析，§3.1/§3.2/§4.3）----
    //
    // D1 之前只有"一条 x"（取第一个 role==x），于是 5 面板的 order.track 只能把
    // t_theta（3386 点）当 y 曲线、把 t_vib（12000 点）当全体横轴——长度全对不上，
    // 5 个面板全空。现在：带 `panel` 的 x claim 只服务那一面板，不带的仍是全面板默认。
    //
    // 解析表：`x_default` 是第一条"无 panel"的 x（今天的行为，逐位不变）；
    // `x_by_panel[panel]` 是那条"显式 panel" 的 x。两者都存 claim 指针，输出按下标现取。
    const BindingClaim *x_default = nullptr;
    // 尺寸按**逻辑面板号**（含 expand claim 的 panel），不按骨架面板数——
    // decomp 的骨架此时可能是 0，但 mag 的 panel:1 仍要能查到它的专属 x（freq）。
    std::vector<const BindingClaim *> x_by_panel(static_cast<std::size_t>(max_logical_panel) + 1,
                                                 nullptr);
    for (const BindingClaim &c : binding.claims) {
        if (c.role != "x") {
            continue;
        }
        if (c.panel_explicit) {
            if (c.panel < x_by_panel.size() && x_by_panel[c.panel] == nullptr) {
                x_by_panel[c.panel] = &c;
            }
        } else if (x_default == nullptr) {
            x_default = &c;
        }
    }

    // x claim 的输出下标必须在范围内：越界 → `no_binding` error（不静默跳过）。
    for (const BindingClaim &c : binding.claims) {
        if (c.role == "x" && output_at(*result, c.output_index) == nullptr) {
            out.diagnostics.push_back(make("no_binding", domain::DiagLevel::kError,
                                           "claim:" + c.output, "x 输出下标越界"));
        }
    }

    // 取某个面板**实际用的** x claim：专属优先，否则默认。
    auto x_claim_for_panel = [&x_by_panel, x_default](std::uint8_t panel) -> const BindingClaim * {
        if (panel < x_by_panel.size() && x_by_panel[panel] != nullptr) {
            return x_by_panel[panel];
        }
        return x_default;
    };

    // ---- 每个 y claim 一路系列 ----
    std::size_t series_i = 0;
    for (const BindingClaim &c : binding.claims) {
        if (c.role != "y") {
            continue;
        }
        const application::OutputDesc *y_out = output_at(*result, c.output_index);
        if (y_out == nullptr) {
            out.diagnostics.push_back(make("no_binding", domain::DiagLevel::kError,
                                           "claim:" + c.output, "y 输出下标越界"));
            continue;
        }

        // **expand:"rows"**（ADR-0036）：一个输出多行 → 每行一条序列 + 一个独立面板。
        // 分解的 9 个 IMF 是"9 个子图"，不是"一个图里 9 条线"——P0 的 emd.png
        // 就是 9 个子图。把它画成 9 条叠在一起的线，等于把分解图变成一团。
        if (c.expand == "rows") {
            const std::uint64_t rows = (y_out->dims.size() >= 2) ? y_out->dims[0] : 1;
            const std::uint64_t cols =
                    (y_out->dims.size() >= 2) ? y_out->dims[1] : y_out->data.size();
            if (rows < 1 || cols == 0) {
                out.diagnostics.push_back(make("series_contract_violation",
                                               domain::DiagLevel::kError,
                                               "series[" + std::to_string(series_i) + "]",
                                               "expand:rows 但该输出不是二维"));
                continue;
            }
            for (std::uint64_t r = 0; r < rows; ++r) {
                domain::SeriesSpec rs;
                rs.label = (c.label.empty() ? c.output : c.label) + "#" + std::to_string(r + 1);
                rs.role = domain::SeriesRole::kLine;
                rs.unit = y_out->unit;
                rs.y_axis = 0;
                rs.style.color_slot = static_cast<std::uint8_t>(r % 8);
                rs.display.mode = binding.display;
                h.series.push_back(rs);

                domain::SeriesData rsd;
                rsd.y = y_out->data.data() + r * cols;
                rsd.count = static_cast<std::size_t>(cols);
                // **按面板取 x**：展开到 c.panel 的那张图用该面板的横轴，不用全局第一条。
                const BindingClaim *xc = x_claim_for_panel(c.panel);
                const application::OutputDesc *x_out =
                        (xc != nullptr) ? output_at(*result, xc->output_index) : nullptr;
                if (x_out != nullptr && x_out->data.size() == rsd.count) {
                    rsd.x = x_out->data.data();
                }
                rsd.keep_alive = result;
                p.series.push_back(rsd);

                domain::PanelSpec panel;
                panel.title = rs.label;
                domain::AxisPresentation ax;
                ax.label = rs.label;
                ax.unit = rs.unit;
                ax.value_kind = value_kind_for(c.role, rs.unit);
                panel.y_axes.push_back(ax);
                if (xc != nullptr) {
                    panel.x_pres.label = xc->label;
                    panel.x_pres.unit = xc->unit;
                    panel.x_axis.kind = domain::AxisSpec::Kind::none;
                    domain::AxisSpec::Kind k = domain::AxisSpec::Kind::none;
                    if (domain::axis_kind_from_name(xc->axis, &k)) {
                        panel.x_axis.kind = k;
                    }
                }
                panel.series_index.push_back(h.series.size() - 1);
                h.panels.push_back(panel);
                ++series_i;
            }
            continue;
        }

        // **unit_from_binding**：结果里没带单位、用绑定表的期望值补上。
        // 补了要留痕——否则"单位其实是猜的"和"单位来自目录"在界面上长得一样。
        if (y_out->unit.empty() && !c.unit.empty()) {
            out.diagnostics.push_back(make("unit_from_binding", domain::DiagLevel::kWarn,
                                           "series[" + std::to_string(series_i) + "]",
                                           "结果未带单位，取绑定表期望值 \"" + c.unit + "\""));
        }

        domain::SeriesSpec s;
        s.label = c.label.empty() ? c.output : c.label;
        // 角色按**形态**定，不只看单位：极坐标里 deg 是极角，不是相位；
        // 参数曲线两条边都是坐标。只看单位会把 polar 判成 kPhase → I-10 直接红。
        if (binding.form == domain::RenderForm::kParametric) {
            s.role = domain::SeriesRole::kParametric;
        } else if (binding.form == domain::RenderForm::kPolar) {
            s.role = domain::SeriesRole::kLine;
        } else if (binding.form == domain::RenderForm::kBar) {
            s.role = domain::SeriesRole::kBar;
        } else {
            s.role = (c.unit == "deg") ? domain::SeriesRole::kPhase : domain::SeriesRole::kLine;
        }
        s.unit = y_out->unit;
        s.y_axis = c.y_axis;
        s.style.color_slot = static_cast<std::uint8_t>(series_i % 8);
        s.display.mode = binding.display;

        domain::SeriesData sd;
        sd.y = y_out->data.data();
        sd.count = y_out->data.size();
        sd.keep_alive = result; // 保活：句柄活着，指针就有效

        // ---- 横轴解析（§3.2 四步，C3 收紧成"要么能画、要么剔除"）----
        //
        // 第 1 步：该面板有专属 x（panel_explicit）→ 用它。
        // 第 2 步：无专属，用默认 x（长度相符才用）。
        // 第 3 步：有 x 但长度不符、且轴可隐式推导（uniform_time 有 fs / frequency
        //          有范围）→ 留空交给渲染器隐式合成，记 warn。
        // 第 4 步：都不成立 → **剔除该 series + error**（不整窗拒绝，其余面板照常）。
        //
        // 关键不变量（D4）：**payload.series 里的每条 series 要么有 x、要么根本不在
        // 这里**——绝不出现"挂着但 0 点"的空曲线（那正是 38 个空面板的机制）。
        const BindingClaim *xc = x_claim_for_panel(c.panel);
        const application::OutputDesc *x_out =
                (xc != nullptr) ? output_at(*result, xc->output_index) : nullptr;
        bool can_implicit = false;
        if (xc != nullptr) {
            domain::AxisSpec::Kind k = domain::AxisSpec::Kind::none;
            if (domain::axis_kind_from_name(xc->axis, &k)) {
                // Builder 手里没有 fs / 频率范围（它们在 result->parameters 里，且
                // 契约未统一），所以"隐式可推导"在这里保守判为 false——凡是走到
                // 长度不符的都按第 4 步剔除。渲染器侧的 implicit_x 仍是纵深防御。
                can_implicit = false;
            }
        }
        if (x_out != nullptr && x_out->data.size() == sd.count) {
            sd.x = x_out->data.data();
        } else if (x_out != nullptr && !x_out->data.empty() && x_out->data.size() != sd.count
                   && can_implicit) {
            // 第 3 步（当前不可达，保留给将来补上 fs 后的隐式合成）。
            out.diagnostics.push_back(
                    make("axis_shape_mismatch", domain::DiagLevel::kWarn,
                         "series[" + std::to_string(series_i) + "]",
                         "该系列 " + std::to_string(sd.count) + " 点，与面板 x 的 "
                                 + std::to_string(x_out->data.size()) + " 点不同长；改用隐式横轴"));
        } else if (x_out != nullptr && sd.count > 0 && x_out->data.size() != sd.count) {
            // 第 4 步：长度不符且不可隐式推导 → 剔除 + error。
            out.diagnostics.push_back(make("axis_shape_mismatch", domain::DiagLevel::kError,
                                           "series[" + std::to_string(series_i) + "]",
                                           "该系列 " + std::to_string(sd.count) + " 点，与面板横轴 "
                                                   + std::to_string(x_out->data.size())
                                                   + " 点不同长，无法绘制；已剔除"));
            continue; // 不 push、不 ++series_i：保持 series 下标与 payload 一致
        }
        h.series.push_back(s);
        p.series.push_back(sd);

        // 面板与 y 轴
        domain::PanelSpec &panel = h.panels[c.panel];
        // **同面板不同单位要开第二个 y 轴**：阶次追踪的 panel 1 里既有时间（s）
        // 又有角度域振动（g），共用一根 y 轴会让 I-9 判 unit_conflict——
        // 那不是数据错，是"一个面板只能有一个单位"的假设错了。
        if (!panel.y_axes.empty()) {
            bool matched = false;
            for (std::uint8_t ai = 0; ai < panel.y_axes.size(); ++ai) {
                if (panel.y_axes[ai].unit == s.unit) {
                    s.y_axis = ai;
                    matched = true;
                    break;
                }
            }
            if (!matched) {
                domain::AxisPresentation extra;
                extra.label = s.label;
                extra.unit = s.unit;
                extra.value_kind = value_kind_for(c.role, s.unit);
                panel.y_axes.push_back(extra);
                s.y_axis = static_cast<std::uint8_t>(panel.y_axes.size() - 1);
            }
            h.series.back().y_axis = s.y_axis; // 已 push 进 header.series
        }
        // 该面板的横轴 kind / 呈现：从**这张面板解析出的 x claim** 写，
        // 不再用全局第一条 x（那正是 5 面板全空的根因）。
        if (xc != nullptr) {
            panel.x_pres.label = xc->label;
            panel.x_pres.unit = xc->unit;
            panel.x_pres.value_kind = domain::AxisValueKind::kDimensionless;
            panel.x_axis = domain::AxisSpec::make_none();
            domain::AxisSpec::Kind kind = domain::AxisSpec::Kind::none;
            if (!domain::axis_kind_from_name(xc->axis, &kind)) {
                out.diagnostics.push_back(make("no_binding", domain::DiagLevel::kError,
                                               "claim:" + xc->output,
                                               "绑定表的 axis=\"" + xc->axis + "\" 不认识"));
            }
            panel.x_axis.kind = kind;
            if (kind == domain::AxisSpec::Kind::frequency && sd.x != nullptr && sd.count >= 2) {
                // 频率轴：给了显式 x 就用它定范围，否则留给渲染器用 resolution_hz 隐式推导。
                panel.x_axis = domain::AxisSpec::make_frequency(
                        domain::FrequencyAxis{ sd.x[0], sd.x[1] - sd.x[0] });
            }
        }
        if (panel.y_axes.empty()) {
            domain::AxisPresentation ax;
            ax.label = s.label;
            ax.unit = s.unit;
            ax.value_kind = value_kind_for(c.role, s.unit);
            panel.y_axes.push_back(ax);
        }
        panel.title = s.label;
        panel.series_index.push_back(series_i);
        ++series_i;
    }

    // ---- 校验：不变量在 Builder 里就要过一遍，不要等到渲染器 ----
    std::vector<domain::PlotDiagnostic> invariants = domain::validate_spec(h, p);
    out.diagnostics.insert(out.diagnostics.end(), invariants.begin(), invariants.end());

    // 多面板展开时用 **2 列网格**（P0 的 emd.png 就是 2 列）：
    // 9 个 IMF 竖排是 9 屏高的长条，2 列才看得完。
    //
    // `rows` **必须按最终面板数重算**：expand 型 claim 的面板是在上面逐行 push 的，
    // 骨架阶段算出来的行数对它们已经过时（≤4 面板时以前会漏掉这一步）。
    if (h.panels.size() > 4) {
        h.layout.cols = 2;
    }
    const std::size_t rows =
            std::max<std::size_t>(1, (h.panels.size() + h.layout.cols - 1) / h.layout.cols);
    h.layout.rows = static_cast<std::uint8_t>(rows);

    bool has_error = false;
    for (const domain::PlotDiagnostic &d : out.diagnostics) {
        if (d.level == domain::DiagLevel::kError) {
            has_error = true;
            break;
        }
    }
    h.trace.plot_diagnostics = out.diagnostics;
    out.ok = !has_error;
    return out;
}

} // namespace ui
} // namespace dva
