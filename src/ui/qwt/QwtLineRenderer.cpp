// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu

#include "QwtLineRenderer.h"

#include "QwtPlotHost.h"

#include "dva/ui/PlotRendererRegistry.h" // make_polar_renderer()

#if defined(DVA_HAVE_QWT3D)
#include "Qwt3DWaterfallRenderer.h"
#endif

namespace dva {
namespace ui {

bool QwtLineRenderer::can_render(const PlotSpecHeader &header) const
{
    if (header.form != form_) {
        return false;
    }
    // 角色必须在形态的兼容矩阵内（与 `validate_spec` 的 I-10 同一条判据，
    // 这里再判一次是因为注册表可能被直接查询，而 Header 未必来自 Builder）。
    for (const domain::SeriesSpec &s : header.series) {
        if (!domain::role_allowed(s.role, form_)) {
            return false;
        }
    }
    if (form_ == domain::RenderForm::kLine && header.panels.size() > 1) {
        return false; // 单面板形态不接多面板的图——那是 kMultiPanelLine 的事
    }
    return true;
}

std::unique_ptr<IPlotHost> QwtLineRenderer::create_host(QWidget *parent)
{
    return std::make_unique<QwtPlotHost>(parent);
}

bool QwtLineRenderer::render_offscreen(const PlotSpec &spec, const PlotTheme &theme, QImage *out,
                                       QString *err)
{
    // **与交互路径共用同一份装配代码**：建 host → set_spec → render_to。
    // 不共用的话，导出的图和屏幕上的图迟早不一样（旧系统的老毛病）。
    QwtPlotHost host(nullptr);
    host.set_theme(theme);
    const PlotUpdateResult r = host.set_spec(spec, 1);
    if (r.status != UpdateStatus::kApplied) {
        if (err != nullptr) {
            *err = QStringLiteral("装配失败：%1").arg(static_cast<int>(r.status));
        }
        return false;
    }
    return host.render_to(out, theme, err);
}

std::unique_ptr<IPlotHost> QwtHeatmapRenderer::create_host(QWidget *parent)
{
    return std::make_unique<QwtPlotHost>(parent);
}

bool QwtHeatmapRenderer::render_offscreen(const PlotSpec &spec, const PlotTheme &theme, QImage *out,
                                          QString *err)
{
    QwtPlotHost host(nullptr);
    host.set_theme(theme);
    const PlotUpdateResult r = host.set_spec(spec, 1);
    if (r.status != UpdateStatus::kApplied) {
        if (err != nullptr) {
            *err = QStringLiteral("装配失败：%1").arg(static_cast<int>(r.status));
        }
        return false;
    }
    return host.render_to(out, theme, err);
}

std::vector<std::unique_ptr<IPlotRenderer>> make_builtin_renderers()
{
    std::vector<std::unique_ptr<IPlotRenderer>> out;
    out.push_back(std::make_unique<QwtLineRenderer>(domain::RenderForm::kLine));
    out.push_back(std::make_unique<QwtLineRenderer>(domain::RenderForm::kMultiPanelLine));
#if defined(DVA_HAVE_QWT3D)
    // 分支 `feat/qwt7-3d-waterfall`：`kHeatmap` 改由 3D 瀑布画。
    // 形态仍是 `kHeatmap`（契约不变），只换 `IPlotRenderer` 的实现。
    out.push_back(std::make_unique<Qwt3DWaterfallRenderer>());
#else
    out.push_back(std::make_unique<QwtHeatmapRenderer>());
#endif
    // 参数曲线与柱状都复用同一个宿主（装配差异在 host 里按 form 分支）
    out.push_back(std::make_unique<QwtLineRenderer>(domain::RenderForm::kParametric));
    out.push_back(std::make_unique<QwtLineRenderer>(domain::RenderForm::kBar));
    out.push_back(make_polar_renderer());
    return out;
}

} // namespace ui
} // namespace dva
