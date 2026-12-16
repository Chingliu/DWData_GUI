// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 3D 瀑布图渲染器（分支 `feat/qwt7-3d-waterfall` 的实验件）
//
// ## 它替换了什么
//
// `kHeatmap` 原本由 `QwtHeatmapRenderer` → `QwtPlotHost` 的矩阵分支画成
// **二维热力图**（`QwtPlotSpectrogram` + `QwtMatrixRasterData`）。
// 本渲染器把同一个 `MatrixData` 画成 **3D 瀑布**（`Qwt3DPlot` + `Qwt3DWaterfall`）。
//
// ## 为什么不加第 7 个 `RenderForm`
//
// `RenderForm` 是契约（`PlotSpec.h`、`role_allowed`、`all_forms`、`plot-bindings.json`、
// spec JSON digest、P6/P9 金样）。加一个枚举值会牵动这一整串，而本分支的目的只是
// **换一种画法**，不是新增一种图。所以形态仍是 `kHeatmap`，只把 `IPlotRenderer`
// 的实现换掉——这正是 ADR-0030 说的"换渲染库的成本压在 `src/ui/qwt/`"。
//
// ## 坐标映射（最容易搞反的一步）
//
// `MatrixData` 是行优先 `z[row * cols + col]`：
//   * `cols` 轴 = `x[]` = 时间 / 转速（二维热力图的横轴）
//   * `rows` 轴 = `y[]` = 频率 / 阶次（二维热力图的纵轴）
//
// `Qwt3DWaterfall` 的口径是 **x = bin 值，y = 深度（帧序），z = 幅值**。所以：
//   * 一条 trace = **一列** = 某一时刻的频谱
//   * `setBinValues(y[])` —— 深度轴承载时间，bin 轴承载频率
//   * `setTraceCapacity(cols)`，逐列 `pushTrace`
//
// 搞反的症状是"图能出来但轴对调"，而那种图看起来完全正常——所以这里不靠猜，
// 只按上面的映射写，并在 `set_spec` 里对 `rows/cols` 做下界检查。
//
// ## 上下两段：3D 瀑布 + 频率切面
//
// `IPlotHost::widget()` 返回的是一个 `QSplitter`（上 3D、下二维切面），不是
// `Qwt3DPlot` 本身。旧 WinForm 的「瀑布图」页就是这个形态：上面 3D 瀑布，下面
// 一条「切面在频率 = N Hz」的曲线（幅值 vs 时间）。**切面是读数的唯一入口**——
// 3D 上只能看形状，读不出数值。
//
// 切面由滑块选频率 bin，默认落在能量最大的那一行（主频）。它**不是**契约产物，
// 所以直接画 `QwtPlotCurve`，不重新拼 `PlotSpec`；主题复用
// `QwtThemeAdapter::apply_theme()`，与其它二维图完全一致。
//
// **导出只含 3D**：`render_offscreen()` / `export_image()` 取的是
// `Qwt3DPlot::grabFramebuffer()`，不包含切面。这是刻意的——离屏路径没有可见的
// 布局，抓不到一个可信的合成图；切面是屏幕上的联动视图。

#pragma once

#include "dva/ui/IPlotRenderer.h"

#include <memory>

namespace dva {
namespace ui {

/// 3D 瀑布渲染器：接管 `kHeatmap`。
///
/// 只有 `dva::qwt3d` 目标存在（`DVA_QWT_WITH_3D=ON`）时才编进来；
/// 否则 `make_builtin_renderers()` 继续用二维 `QwtHeatmapRenderer`。
class Qwt3DWaterfallRenderer final : public IPlotRenderer
{
public:
    domain::RenderForm form() const override { return domain::RenderForm::kHeatmap; }

    bool can_render(const PlotSpecHeader &header) const override;

    std::unique_ptr<IPlotHost> create_host(QWidget *parent) override;

    bool render_offscreen(const PlotSpec &spec, const PlotTheme &theme, QImage *out,
                          QString *err) override;
};

} // namespace ui
} // namespace dva
