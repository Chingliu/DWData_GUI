// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu

#include "dva/ui/PlotRendererRegistry.h"

namespace dva {
namespace ui {

const std::vector<domain::RenderForm> &PlotRendererRegistry::all_forms()
{
    static const std::vector<domain::RenderForm> forms = {
        domain::RenderForm::kLine,       domain::RenderForm::kMultiPanelLine,
        domain::RenderForm::kHeatmap,    domain::RenderForm::kPolar,
        domain::RenderForm::kParametric, domain::RenderForm::kBar,
    };
    return forms;
}

void PlotRendererRegistry::add(std::unique_ptr<IPlotRenderer> renderer)
{
    if (renderer != nullptr) {
        renderers_.push_back(std::move(renderer));
    }
}

IPlotRenderer *PlotRendererRegistry::find(domain::RenderForm form) const
{
    for (const auto &r : renderers_) {
        if (r->form() == form) {
            return r.get();
        }
    }
    return nullptr; // 不静默回落到别的形态：画错图比白屏更难查
}

std::vector<domain::RenderForm> PlotRendererRegistry::missing_forms() const
{
    std::vector<domain::RenderForm> missing;
    for (domain::RenderForm f : all_forms()) {
        if (find(f) == nullptr) {
            missing.push_back(f);
        }
    }
    return missing;
}

bool PlotRendererRegistry::render(const PlotSpec &spec, const PlotTheme &theme, QImage *out,
                                  std::vector<domain::PlotDiagnostic> *diags, QString *err)
{
    IPlotRenderer *r = find(spec.header.form);
    if (r == nullptr) {
        if (diags != nullptr) {
            domain::PlotDiagnostic d;
            d.code = "no_renderer_for_form";
            d.level = domain::DiagLevel::kError;
            d.stage = domain::DiagStage::kRender;
            d.subject = "header.form";
            d.detail = "注册表里没有该形态的渲染器（form="
                    + std::to_string(static_cast<int>(spec.header.form)) + "）";
            diags->push_back(d);
        }
        if (err != nullptr) {
            *err = QStringLiteral("没有该形态的渲染器");
        }
        return false;
    }
    return r->render_offscreen(spec, theme, out, err);
}

} // namespace ui
} // namespace dva
