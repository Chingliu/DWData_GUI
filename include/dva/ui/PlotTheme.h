// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 主题值对象（P6-S2，设计 §10.2，ADR-0032）
//
// **这是纯值对象**：没有 Fluent、没有 Qwt、没有 QSS。依赖方向是单向的：
//
//     Fluent-Qt（P9 的壳） → apps/theme 适配器 → PlotTheme → src/ui/qwt
//
// 为什么不让 `src/ui` 直接吃 Fluent：Fluent-Qt 要求 Qt 5.15+，而 DVA 的 Windows
// 基线是 5.14.2（ADR-0032）。值对象注入让 P6 在两种 Qt 上都成立，且换壳只改一个文件。
//
// `from_palette()` 是零成本兜底：P9 什么都不做、只要把 QApplication 的调色板设成
// 暗色，图也跟着暗——而不是"等 P9 把令牌映射表给我"。

#pragma once

#include <QColor>
#include <QFont>
#include <QPalette>

#include <array>
#include <cstdint>

namespace dva {
namespace ui {

/// 12 个配色点（设计 §10.3）。**逐点命名**，不用 `QPalette` 的角色代替——
/// Qwt 自绘的部分（画布、网格、轴线）根本不吃调色板。
struct PlotTheme
{
    QColor canvas; ///< 1 画布底
    QColor grid_major; ///< 2 主网格
    QColor grid_minor; ///< 3 次网格
    QColor axis; ///< 4 轴线与刻度（走调色板，见 S0 实测）
    QColor tick_text; ///< 5 刻度文字
    QColor axis_title; ///< 6 轴标题
    QColor title; ///< 7 图标题
    QColor legend_bg; ///< 8 图例底
    QColor legend_text; ///< 9 图例文字
    std::array<QColor, 8> series; ///< 10 系列色板（8 槽）
    QColor marker; ///< 11 标记线
    QColor cursor; ///< 12 交互笔（十字光标 / 框选）

    QFont font; ///< 基础字体；标题/轴标题由 pt 派生
    int title_pt = 11;
    int axis_pt = 9;
    bool dark = false;
    /// 主题标识（`"light"` / `"dark"` / `"high_contrast"` / `"from_palette"` /
    /// `"from_tokens_light"` / `"from_tokens_dark"`）。
    /// `header.theme_id` 与它不一致时记 `theme_id_mismatch`（§4.3）。
    /// **每个工厂都必须显式赋值**：默认值只是给"手工拼一个 PlotTheme"兜底，
    /// 任何具名工厂漏设，就会让"实际配色"与"追溯记录"悄悄对不上。
    const char *id = "light";

    /// 8 个系列槽的取色：`slot % 8`。
    QColor series_color(std::uint8_t slot) const
    {
        return series[static_cast<std::size_t>(slot) % series.size()];
    }

    static PlotTheme light();
    static PlotTheme dark_theme();
    static PlotTheme high_contrast();

    /// 从调色板兜底（P9 什么都没做时也能跟着系统走）。
    static PlotTheme from_palette(const QPalette &palette);

    /// 按名字取（`plot-bindings.json` / 结果元数据里的 `theme_id`）。
    /// 未知名字回落到 `light()` 并返回 false。
    static PlotTheme by_name(const char *name, bool *known);
};

} // namespace ui
} // namespace dva
