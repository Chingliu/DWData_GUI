// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `PlotTheme` → Qwt 的落地点（P6-S2，设计 §10.3）
//
// **全仓只有这里把主题落到 Qwt**（`GATE-P6-06` 的判据之一）。12 个配色点逐点设，
// 因为 Qwt 的画布/网格/轴线是自绘的，不吃调色板：
//   - 画布 → `setCanvasBackground`
//   - 网格 → `QwtPlotGrid` 的两支 pen
//   - 轴线与刻度文字 → `axisWidget()->setPalette()`（S0 实测：6.3.0 没有
//     `setScalePen()`，`QwtScaleDraw` 也没有 `setPen()`，只有 `setPenWidthF()`）
//   - 图标题/轴标题 → `QwtText` 自带 color+font（QwtText 不吃 QSS）

#pragma once

#include "dva/ui/PlotTheme.h"

class QwtPlot;

namespace dva {
namespace ui {

/// 把主题套到一个 `QwtPlot` 上。可重复调用（换主题时重设）。
void apply_theme(QwtPlot *plot, const PlotTheme &theme, bool draw_title);

} // namespace ui
} // namespace dva
