// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu

#include "dva/ui/PlotThemeTokens.h"

namespace dva {
namespace ui {

PlotTheme theme_from_tokens(const ThemeTokens &tk, int *fallbacks)
{
    PlotTheme t = tk.dark ? PlotTheme::dark_theme() : PlotTheme::light();
    int miss = 0;

    const auto take = [&miss](const QColor &c, QColor *dst) {
        if (c.isValid()) {
            *dst = c;
        } else {
            ++miss;
        }
    };

    take(tk.canvas, &t.canvas);
    take(tk.surface, &t.legend_bg);
    take(tk.border, &t.grid_major);
    take(tk.border_subtle, &t.grid_minor);
    take(tk.stroke, &t.axis);
    take(tk.text_secondary, &t.tick_text);
    take(tk.text_primary, &t.axis_title);
    take(tk.text_heading, &t.title);
    take(tk.text_secondary, &t.legend_text);
    for (std::size_t i = 0; i < t.series.size(); ++i) {
        take(tk.accent[i], &t.series[i]);
    }
    take(tk.text_tertiary, &t.marker);
    take(tk.text_primary, &t.cursor);

    if (!tk.font.family().isEmpty()) {
        t.font = tk.font;
    } else {
        ++miss;
    }
    if (tk.title_pt > 0) {
        t.title_pt = tk.title_pt;
    }
    if (tk.axis_pt > 0) {
        t.axis_pt = tk.axis_pt;
    }
    t.dark = tk.dark;
    // **`id` 必须跟着改**：这个主题不是 `light()`/`dark_theme()` 造出来的，
    // 而是由令牌覆盖出来的第三种东西。留着继承来的 "light" 会让
    // `theme_id_mismatch` 判据自己失效——"实际用的是令牌主题、记的是 light"，
    // 正是那条码要抓的情形。
    t.id = tk.dark ? "from_tokens_dark" : "from_tokens_light";

    if (fallbacks != nullptr) {
        *fallbacks = miss;
    }
    return t;
}

} // namespace ui
} // namespace dva
