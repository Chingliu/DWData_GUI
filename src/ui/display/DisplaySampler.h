// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 显示采样器（P6-S3，设计 §6.2–§6.5）
//
// 纯函数式：输入"源视图 + 视口 + 像素宽"，输出 `DisplaySeries`。
// 不碰 Qt、不碰 Qwt、不碰 widget——所以它能被逐桶断言（B-1…B-4），
// 而不是"跑起来看图对不对"。

#pragma once

#include "DisplaySeries.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace dva {
namespace ui {

struct SampleRequest
{
    const double *x = nullptr; ///< 可为空（由调用方按轴推导后传入）
    const double *y = nullptr;
    std::size_t count = 0; ///< 源序列总点数
    std::size_t first = 0; ///< 视口覆盖的源区间 [first, last]
    std::size_t last = 0;
    std::size_t px_width = 800; ///< 画布像素宽
    domain::DisplayMode mode = domain::DisplayMode::kMinMaxBucket;
};

/// 采样。**保证**（设计 §6.5）：
///   A-1 首点 x == 视口内源序列首点 x
///   A-2 末点 x == 视口内源序列末点 x
///   A-3 显示序列 x 严格递增
///   A-4（仅 `kMinMaxBucket`）全局峰值位置差 ≤ 1 像素
///   B-1…B-4（仅 `kMinMaxBucket`）逐桶：值逐位相等、索引落在桶内、顺序与 x 一致、min==max 时去重
///
/// `kFull` 的判据：`n <= 2 * px_width`（此时降采样无意义，且 `src_index` 恒等）。
DisplaySeries sample(const SampleRequest &req, std::vector<std::string> *diags);

} // namespace ui
} // namespace dva
