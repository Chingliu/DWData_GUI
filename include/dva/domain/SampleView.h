// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 领域层：样本视图（P3 详细设计 §5.6.2）
//
// 这一对结构是"样本归谁"的唯一答案：
//   SampleBuffer —— 调用方**拥有**的可写缓冲，插件只写；
//   SampleView   —— 指向 SampleBuffer 的**非拥有**只读视图，不得跨 read 存活。
//
// 关键洞察（§5.6.4）：SampleBuffer.data 是"调用方提供的可写指针"，所以一块
// mmap 文件映射区的指针完全满足这个契约。M6 缓存层与跨进程共享因此不需要
// 任何 ABI 或接口变更——这是"调用方分配"这个保守选择的真正价值。

#pragma once

#include <cstddef>

namespace dva {
namespace domain {

/// 调用方提供的可写缓冲。插件只写，不分配、不释放。
///
/// data 的来源可以是堆（vector）、匿名映射、或 mmap 文件映射区——插件不关心、
/// 也不能关心。这是"缓冲供给"与"数据面"的接缝。
struct SampleBuffer
{
    double *data = nullptr;
    std::size_t capacity = 0; // 元素数（不是字节）
    std::size_t count = 0; // 【输出】实际写入

    /// 时间戳（秒，相对）。仅 HAS_TIMESTAMPS 的通道需要；否则保持 nullptr。
    double *ts_s = nullptr;
    std::size_t ts_capacity = 0;
    std::size_t ts_count = 0; // 【输出】

    std::size_t available() const noexcept { return capacity; }
};

/// 一段样本的只读视图。**不拥有内存**，生命周期不超过被引用的 SampleBuffer。
///
/// 为什么不给默认构造以外的构造方式：逼调用方从 read_samples 拿视图，
/// 而不是自己造一个指向栈上临时数组的 view（那是最经典的悬垂来源）。
class SampleView
{
public:
    SampleView() = default;

    SampleView(const double *data, std::size_t count, const double *ts_s = nullptr) noexcept
        : data_(data), count_(count), ts_(ts_s)
    {
    }

    const double *data() const noexcept { return data_; }
    std::size_t size() const noexcept { return count_; }
    bool empty() const noexcept { return count_ == 0; }
    bool has_timestamps() const noexcept { return ts_ != nullptr; }
    const double *timestamps() const noexcept { return ts_; }

    double operator[](std::size_t i) const noexcept { return data_[i]; }

private:
    const double *data_ = nullptr;
    std::size_t count_ = 0;
    const double *ts_ = nullptr;
};

/// 从已填充的 SampleBuffer 造视图（不会越界：取 min(count, capacity)）。
inline SampleView view_of(const SampleBuffer &buf) noexcept
{
    const std::size_t n = (buf.count < buf.capacity) ? buf.count : buf.capacity;
    const double *ts = (buf.ts_count > 0) ? buf.ts_s : nullptr;
    return SampleView(buf.data, n, ts);
}

} // namespace domain
} // namespace dva
