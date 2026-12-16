// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 用户头像（P7-B3）
//
// ## 为什么是生成的，而不是一张图
//
// 仓库里没有头像素材，而 Ela 的默认头像属于**原型作者**——显示它等于告诉用户
// "你叫 Ela Tool"。生成一个首字母头像至少不会撒谎，而且同一个用户名每次进来
// 颜色一致（底色由用户名散列决定），不同用户一眼能分开。
//
// ## 为什么单独一个文件
//
// 导航栏用户卡与设置页用户卡都要它。写在 `DvaMainWindow.cpp` 里会让设置页
// 要么复制一份（必然漂移），要么反向依赖主窗口（分层错）。

#pragma once

#include <QString>

class QPixmap;

namespace dva {
namespace ui {
namespace shell {

/// 48×48 的圆形头像：用户名首字符 + 由用户名决定的稳定底色。
QPixmap user_avatar(const QString &username, int size = 48);

} // namespace shell
} // namespace ui
} // namespace dva
