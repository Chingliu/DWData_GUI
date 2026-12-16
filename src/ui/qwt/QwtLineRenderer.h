// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 线图渲染器（P6-S2）：`kLine` 与 `kMultiPanelLine` 共用一份实现。
//
// 两者的差别只有"面板数"：`kLine` 恒 1 个，`kMultiPanelLine` 按 header 的 panels 建 N 个
// 并共享 x 范围（Q1 裁决后伯德图属于后者）。分成两个类只会让装配代码抄两遍。

#pragma once

#include "dva/ui/IPlotRenderer.h"

#include <memory>
#include <vector>

namespace dva {
namespace ui {

class QwtLineRenderer final : public IPlotRenderer
{
public:
    explicit QwtLineRenderer(domain::RenderForm form) : form_(form) { }

    domain::RenderForm form() const override { return form_; }
    bool can_render(const PlotSpecHeader &header) const override;
    std::unique_ptr<IPlotHost> create_host(QWidget *parent) override;
    bool render_offscreen(const PlotSpec &spec, const PlotTheme &theme, QImage *out,
                          QString *err) override;

private:
    domain::RenderForm form_;
};

/// 热力图渲染器（S5，ADR-0035）。装配逻辑在 `QwtPlotHost::rebuild()` 的矩阵分支里，
/// 这里只做形态匹配与转调——**不为一个形态复制一份装配代码**。
class QwtHeatmapRenderer final : public IPlotRenderer
{
public:
    domain::RenderForm form() const override { return domain::RenderForm::kHeatmap; }
    bool can_render(const PlotSpecHeader &header) const override
    {
        return header.form == domain::RenderForm::kHeatmap;
    }
    std::unique_ptr<IPlotHost> create_host(QWidget *parent) override;
    bool render_offscreen(const PlotSpec &spec, const PlotTheme &theme, QImage *out,
                          QString *err) override;
};

/// 由 `PlotRendererRegistry.h` 声明、在这里定义（私有头不外泄）。
std::vector<std::unique_ptr<IPlotRenderer>> make_builtin_renderers();

} // namespace ui
} // namespace dva
