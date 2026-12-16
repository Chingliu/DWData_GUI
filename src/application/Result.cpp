// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果内存契约的实现（P5-S1，§8.2）

#include "dva/application/Result.h"

namespace dva {
namespace application {

const char *to_string(PersistenceState state) noexcept
{
    switch (state) {
    case PersistenceState::kNotRequired:
        return "not_required";
    case PersistenceState::kPending:
        return "pending";
    case PersistenceState::kCommitted:
        return "committed";
    case PersistenceState::kFailed:
        return "failed";
    }
    return "pending";
}

std::uint64_t OutputDesc::element_count() const
{
    std::uint64_t n = 1;
    for (std::uint64_t d : dims) {
        n *= d;
    }
    if (dims.empty()) {
        return data.size();
    }
    return n;
}

std::uint64_t AnalysisResult::byte_size() const
{
    // 只统计真正持有的堆内存：payload 的 capacity × sizeof(double)。
    // 用 capacity 而不是 size——容器实际占的内存是 capacity，账本记的是"占了多少"，
    // 不是"用了多少"。低估会让账本允许超卖（F-30 的对手）。
    std::uint64_t bytes = 0;
    for (const OutputDesc &out : outputs) {
        bytes += static_cast<std::uint64_t>(out.data.capacity()) * sizeof(double);
    }
    return bytes;
}

} // namespace application
} // namespace dva
