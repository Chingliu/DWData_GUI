// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 主题值对象的三个内置主题（P6-S2，设计 §10.2/§10.3）
//
// 12 个配色点逐点给值，**不靠 QPalette 的角色推导**：Qwt 的画布、网格、轴线
// 都是自绘的，不吃调色板（S0 探针实测：`QwtScaleWidget` 只读 `QPalette::Text`，
// 画布与网格完全由自己的 pen 决定）。

#include "dva/ui/PlotTheme.h"

namespace dva {
namespace ui {

PlotTheme PlotTheme::light()
{
    PlotTheme t;
    t.canvas = QColor(0xff, 0xff, 0xff);
    t.grid_major = QColor(0xd0, 0xd0, 0xd0);
    t.grid_minor = QColor(0xe8, 0xe8, 0xe8);
    t.axis = QColor(0x30, 0x30, 0x30);
    t.tick_text = QColor(0x30, 0x30, 0x30);
    t.axis_title = QColor(0x20, 0x20, 0x20);
    t.title = QColor(0x10, 0x10, 0x10);
    t.legend_bg = QColor(0xff, 0xff, 0xff, 0xE6);
    t.legend_text = QColor(0x20, 0x20, 0x20);
    // 亮色主题的 8 槽色板。**橙与粉在原 d3 配色里对白底的对比度只有
    // 2.53 / 2.73**（WCAG 要求图形 ≥ 3.0），所以换成同色相的深一档
    // （#b05400 = 5.10、#b03a8c = 5.48）。这不是"好看"，是可测。
    t.series = { QColor(0x1f, 0x77, 0xb4), QColor(0xd6, 0x27, 0x28), QColor(0x2c, 0xa0, 0x2c),
                 QColor(0xb0, 0x54, 0x00), QColor(0x94, 0x67, 0xbd), QColor(0x8c, 0x56, 0x4b),
                 QColor(0xb0, 0x3a, 0x8c), QColor(0x7f, 0x7f, 0x7f) };
    t.marker = QColor(0x80, 0x80, 0x80);
    t.cursor = QColor(0x00, 0x00, 0x00, 0xB0);
    t.font = QFont(QStringLiteral("Microsoft YaHei"), 9);
    t.title_pt = 11;
    t.axis_pt = 9;
    t.dark = false;
    t.id = "light";
    return t;
}

PlotTheme PlotTheme::dark_theme()
{
    PlotTheme t = light();
    t.canvas = QColor(0x20, 0x20, 0x20);
    t.grid_major = QColor(0x50, 0x50, 0x50);
    t.grid_minor = QColor(0x38, 0x38, 0x38);
    t.axis = QColor(0xc8, 0xc8, 0xc8);
    t.tick_text = QColor(0xc8, 0xc8, 0xc8);
    t.axis_title = QColor(0xe8, 0xe8, 0xe8);
    t.title = QColor(0xf0, 0xf0, 0xf0);
    t.legend_bg = QColor(0x20, 0x20, 0x20, 0xE6);
    t.legend_text = QColor(0xe8, 0xe8, 0xe8);
    t.series = { QColor(0x4f, 0xa3, 0xd9), QColor(0xe6, 0x6b, 0x6b), QColor(0x6a, 0xc9, 0x6a),
                 QColor(0xff, 0xa5, 0x4a), QColor(0xb5, 0x8f, 0xd6), QColor(0xc0, 0x8a, 0x7e),
                 QColor(0xf0, 0x9a, 0xd0), QColor(0xa8, 0xa8, 0xa8) };
    t.marker = QColor(0xa0, 0xa0, 0xa0);
    t.cursor = QColor(0xff, 0xff, 0xff, 0xB0);
    t.dark = true;
    t.id = "dark";
    return t;
}

PlotTheme PlotTheme::high_contrast()
{
    PlotTheme t = light();
    t.grid_major = QColor(0x80, 0x80, 0x80);
    t.grid_minor = QColor(0xc0, 0xc0, 0xc0);
    t.axis = QColor(0x00, 0x00, 0x00);
    t.tick_text = QColor(0x00, 0x00, 0x00);
    t.series = { QColor(0x00, 0x00, 0x00), QColor(0xd5, 0x5e, 0x00), QColor(0x00, 0x00, 0xd5),
                 QColor(0x00, 0x80, 0x00), QColor(0xa0, 0x00, 0xa0), QColor(0x00, 0x80, 0x80),
                 QColor(0x80, 0x00, 0x00), QColor(0x60, 0x60, 0x60) };
    t.marker = QColor(0x00, 0x00, 0x00);
    t.cursor = QColor(0x00, 0x00, 0x00);
    t.id = "high_contrast";
    return t;
}

PlotTheme PlotTheme::from_palette(const QPalette &palette)
{
    // 兜底：P9 只要把 QApplication 的调色板设成暗色，图就跟着暗。
    const QColor window = palette.color(QPalette::Window);
    const bool dark = window.lightness() < 128;
    PlotTheme t = dark ? dark_theme() : light();
    t.canvas = palette.color(QPalette::Base);
    t.tick_text = palette.color(QPalette::Text);
    t.axis = palette.color(QPalette::Text);
    t.axis_title = palette.color(QPalette::Text);
    t.title = palette.color(QPalette::Text);
    t.legend_text = palette.color(QPalette::Text);
    t.legend_bg = palette.color(QPalette::Base);
    t.id = "from_palette";
    return t;
}

PlotTheme PlotTheme::by_name(const char *name, bool *known)
{
    const QString n = QString::fromUtf8(name == nullptr ? "" : name).trimmed().toLower();
    if (known != nullptr) {
        *known = true;
    }
    if (n.isEmpty() || n == QStringLiteral("light")) {
        return light();
    }
    if (n == QStringLiteral("dark")) {
        return dark_theme();
    }
    if (n == QStringLiteral("high_contrast")) {
        return high_contrast();
    }
    if (known != nullptr) {
        *known = false; // 未知名字回落到 light，但调用方必须知道
    }
    return light();
}

} // namespace ui
} // namespace dva
