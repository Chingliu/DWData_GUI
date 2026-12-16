// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 状态配色（设计 §5.1 的偏离 D-7）：Ela 的 `ThemeColor` 实测 43 项里**没有**
// success / warning，只有 `StatusDanger`。所以 DVA 自建 5 个语义 × 明暗两套。
//
// **本文件与 `DvaBrandMark.cpp` 是全仓唯一允许出现颜色字面量的地方**
// （`p9_gates --only colors` 的判据）。暗色必须单独给值：原型的 `body.dark`
// 只改了底色没改 `--green`/`--amber` 前景，那是原型的缺陷——`#169b62` 在
// `#202020` 上对比度不足。

#pragma once

#include <QColor>

namespace dva {
namespace ui {
namespace shell {

enum class StatusKind {
    kSuccess,
    kWarning,
    kDanger,
    kInfo,
    kNeutral,
};

struct StatusColors
{
    QColor fg;
    QColor bg;
};

/// 唯一入口。`dark == true` 时返回暗色那一套。
StatusColors status_colors(StatusKind kind, bool dark);

/// 统计卡阴影色（原型 `rgba(29,48,80,.06)`）。
/// **放在这里而不是 `DvaWidgets.cpp`**：颜色字面量只允许出现在本文件与
/// `DvaBrandMark.cpp`（GATE-P9-09）。阴影也是颜色，不因为它是"效果"就例外。
QColor card_shadow();

} // namespace shell
} // namespace ui
} // namespace dva
