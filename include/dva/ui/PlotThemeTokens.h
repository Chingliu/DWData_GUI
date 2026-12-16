// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 主题令牌契约（P6 T-VIEW-023）
//
// ## 只定契约，不引依赖
//
// P9 的壳会用 Fluent 风格库（要求 Qt 5.15+），而 P6 的 Windows 基线是 5.14.2
// （ADR-0032）。所以这里定义一组**中立的令牌名**，由 P9 的适配器从壳的主题里
// 填进来，再交给 `theme_from_tokens()` 变成 `PlotTheme`。
//
// **`src/ui` 里不出现任何 Fluent 类型**——`ThemeTokens` 是普通结构体
// （QColor + QFont），谁填它、从哪填，P6 不管。
//
// ## 令牌 → PlotTheme 字段的映射（12 个配色点）
//
// | 令牌 | PlotTheme 字段 | 语义 |
// |---|---|---|
// | canvas | canvas | 画布底 |
// | surface | legend_bg | 浮层/图例底 |
// | border | grid_major | 主网格/边框 |
// | border_subtle | grid_minor | 次网格 |
// | stroke | axis | 轴线 |
// | text_secondary | tick_text | 刻度文字 |
// | text_primary | axis_title | 轴标题 |
// | text_heading | title | 图标题 |
// | text_secondary | legend_text | 图例文字 |
// | accent[0..7] | series[0..7] | 系列色板 |
// | text_tertiary | marker | 标记线 |
// | text_primary | cursor | 交互笔 |
//
// 令牌缺失（颜色无效）时**逐项回落到内置主题**，并返回回落了几项——
// 静默回落会让"壳换了主题但图没变"变成无人发现的问题。

#pragma once

#include "dva/ui/PlotTheme.h"

#include <QColor>
#include <QFont>

#include <array>
#include <cstdint>

namespace dva {
namespace ui {

struct ThemeTokens
{
    QColor canvas;
    QColor surface;
    QColor border;
    QColor border_subtle;
    QColor stroke;
    QColor text_primary;
    QColor text_secondary;
    QColor text_tertiary;
    QColor text_heading;
    std::array<QColor, 8> accent{};
    QFont font;
    int title_pt = 0; ///< 0 = 用内置值
    int axis_pt = 0;
    bool dark = false;
};

/// 令牌 → PlotTheme。`*fallbacks` 返回因无效而回落的项数（0 = 全用令牌）。
PlotTheme theme_from_tokens(const ThemeTokens &tokens, int *fallbacks);

} // namespace ui
} // namespace dva
