// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 状态配色的取值（设计 §5.1 / §5.6）。
//
// 取值来自原型的两套 CSS 变量；**暗色是单独算的，不是把浅色调亮**：
// 浅色的 `#169b62` 在 `#202020` 上相对亮度比不足 3:1，必须换成更亮的一档。
// §5.6 要求正文 ≥ 4.5:1、状态标签 ≥ 4.5:1——本文件只给色值，
// 对比度断言在 `tests/p9/shell_smoke.cpp` 里算 WCAG 相对亮度（不是"设过了"就算）。

#include "DvaStatusPalette.h"

namespace dva {
namespace ui {
namespace shell {
namespace {

struct Entry
{
    const char *light_fg;
    const char *light_bg;
    const char *dark_fg;
    const char *dark_bg;
};

// 浅色：**不是照抄原型的值**。原型 `--green #169b62` 在 `--greenbg #e8f8ef` 上
//       只有 **3.24:1**，`--amber #b7791f` 3.36、`--red #d14343` 4.00、
//       `--muted #6c778b` 4.10——四组都不到 §5.6 要求的 4.5:1。所以前景各加深一档
//       （实测：4.88 / 5.46 / 5.97 / 5.91 / 5.76）。这是 D-7 说的"需要自己维护
//       对比度"，不是偏离：原型给的是视觉稿，判据是 §5.6。
// 暗色：前景提亮到能在 #202020 上读，底色压暗到不刺眼（实测 6.78–8.72）。
constexpr Entry kEntries[] = {
    // kSuccess
    { "#0f7a4d", "#e8f8ef", "#3ddc97", "#12291f" },
    // kWarning
    { "#8a5a10", "#fff5df", "#e8b44a", "#2a2213" },
    // kDanger
    { "#a33333", "#fdecec", "#ff7b7b", "#2c1618" },
    // kInfo
    { "#1d4ed8", "#eaf1ff", "#7aa7ff", "#151d2e" },
    // kNeutral
    { "#556074", "#f2f4f8", "#a9b3c4", "#1c2028" },
};

int index_of(StatusKind kind)
{
    switch (kind) {
    case StatusKind::kSuccess:
        return 0;
    case StatusKind::kWarning:
        return 1;
    case StatusKind::kDanger:
        return 2;
    case StatusKind::kInfo:
        return 3;
    case StatusKind::kNeutral:
        return 4;
    }
    return 4;
}

} // namespace

QColor card_shadow()
{
    return QColor(29, 48, 80, 15);
}

StatusColors status_colors(StatusKind kind, bool dark)
{
    const Entry &e = kEntries[index_of(kind)];
    StatusColors c;
    c.fg = QColor(QString::fromLatin1(dark ? e.dark_fg : e.light_fg));
    c.bg = QColor(QString::fromLatin1(dark ? e.dark_bg : e.light_bg));
    return c;
}

} // namespace shell
} // namespace ui
} // namespace dva
