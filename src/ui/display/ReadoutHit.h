// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 读数命中（P6-S4，设计 §8.3，T-VIEW-016）
//
// **在显示序列上找最近点，再映射回源下标**。不用 `QwtPlotCurve::closestPoint()`：
// 它也是 O(n)，但 n 是**源序列**的 7.68M——每次鼠标移动扫 22 ms（S0 实测），
// 而显示序列 ≤ 2×像素宽（约 2400 点），线性扫描是微秒级。
//
// 纯函数，不依赖 Qt/Qwt：命中逻辑错了要能被单测抓到，而不是"拖一下鼠标看看"。

#pragma once

#include "DisplaySeries.h"

#include <cstddef>
#include <cstdint>

namespace dva {
namespace ui {

struct HitResult
{
    bool found = false;
    std::size_t display_index = 0; ///< 显示序列下标
    std::uint64_t src_index = 0; ///< **源**下标（读数与区间都用它）
    double x = 0.0;
    double y = 0.0;
    /// 读数取自显示点而非回源。正常情况下应为 false——
    /// min-max 桶的代表点与 LTTB 的选中点**都是源样本**（A-4 的副产品）。
    bool from_display_point = false;
};

/// 按数据坐标 x 找最近的显示点。
///
/// `src_alive=false`（源已释放）时 `from_display_point=true`，UI 应提示
/// 「显示采样点（原始数据已释放）」——**不静默当精确值**（设计 §6.7）。
HitResult hit_test(const DisplaySeries &display, double x_data, bool src_alive);

} // namespace ui
} // namespace dva
