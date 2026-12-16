// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 显示序列（P6-S3，设计 §6.1/§6.3）
//
// **这个头不在 `include/dva/` 下**——这是反污染的第二道锁（L2）：
// `application` / `domain` 的 `may_include` 不含 `ui`，而本头连公开头都不是，
// 所以"把显示降采样结果喂给算子"在**编译期**不成立（`GATE-P6-03` 的 grep 判据）。
//
// 三个必须分开的东西（设计 §6.1）：
//   源序列   —— `SeriesData`，完整、不可变、归结果所有
//   显示序列 —— 本头，采样的产物，只给绘制引擎
//   显示事实 —— `DisplayFacts`（C 区），告诉用户"图上是多少个点"
//
// 把这三者混成一个"能画又能算"的结构，就是旧系统"分析用了降采样数据"
// 那一类错误的起点。

#pragma once

#include "dva/domain/PlotSpec.h"

#include <cstdint>
#include <string>
#include <vector>

namespace dva {
namespace ui {

/// 一次采样的产物。**x/y 一一对应，`src_index` 也一一对应**（或为空 = 恒等）。
struct DisplaySeries
{
    std::vector<double> x;
    std::vector<double> y;
    /// 每个显示点对应的**源下标**。`kFull` 时为空（恒等映射，省 8 字节 × n）。
    /// **uint64 而不是 int**：20 通道 × 200 kS/s × 小时级会超 2³¹（设计 §6.3）。
    std::vector<std::uint64_t> src_index;

    domain::DisplayMode applied = domain::DisplayMode::kFull;
    /// 视口内覆盖的源点数（不是全序列点数）。
    std::uint64_t source_points = 0;
    bool recomputed_for_viewport = false;
    /// 视口在源序列里的起始下标（`src_index` 的基准）。
    std::uint64_t first_src = 0;

    std::size_t size() const { return x.size(); }
};

} // namespace ui
} // namespace dva
