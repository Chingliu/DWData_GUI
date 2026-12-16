// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 渲染器注册表（P6-S2，设计 §9.2）
//
// `missing_forms()` 是**启动自检**：6 种形态里没注册的必须能被查出来并上屏。
// 没有它，"某个形态没注册"的表现是"点开那一页白屏"，而不是一条明确的错误——
// 旧系统的空白面板就是这么来的。

#pragma once

#include "dva/ui/IPlotRenderer.h"
#include "dva/ui/PlotTheme.h"

#include <memory>
#include <vector>

namespace dva {
namespace ui {

class PlotRendererRegistry
{
public:
    /// 6 种形态的全集（顺序固定，便于门禁与测试比对）。
    static const std::vector<domain::RenderForm> &all_forms();

    void add(std::unique_ptr<IPlotRenderer> renderer);

    /// 找不到返回 nullptr（**不静默回落**到别的形态——那会画出错误的图）。
    IPlotRenderer *find(domain::RenderForm form) const;

    /// 没注册的形态（空 = 完整）。
    std::vector<domain::RenderForm> missing_forms() const;

    std::size_t size() const { return renderers_.size(); }

    /// 按 `header.form` 找渲染器并渲染。**找不到就记 `no_renderer_for_form`（error）**，
    /// 而不是让调用方各自 `find()` 后自己编一条诊断——那样每条调用路径都要重复一次。
    bool render(const PlotSpec &spec, const PlotTheme &theme, QImage *out,
                std::vector<domain::PlotDiagnostic> *diags, QString *err);

private:
    std::vector<std::unique_ptr<IPlotRenderer>> renderers_;
};

/// 内置渲染器（S2：`kLine` + `kMultiPanelLine`）。
///
/// 为什么用工厂而不是让调用方 include `src/ui/qwt/`：那是**私有头**，
/// `apps/` 不该认识具体实现（换渲染库只改 `src/ui/qwt/`，不动调用方）。
std::vector<std::unique_ptr<IPlotRenderer>> make_builtin_renderers();

/// 极坐标单独一个工厂：它用 `QwtPolarPlot`（另一个绘图类），装配路径与
/// `QwtPlot` 系不共享，放在自己的 TU 里。
std::unique_ptr<IPlotRenderer> make_polar_renderer();

} // namespace ui
} // namespace dva
