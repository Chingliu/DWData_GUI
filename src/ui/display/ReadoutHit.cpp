// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu

#include "ReadoutHit.h"

#include <cmath>

namespace dva {
namespace ui {

HitResult hit_test(const DisplaySeries &display, double x_data, bool src_alive)
{
    HitResult out;
    if (display.x.empty()) {
        return out;
    }
    // x 严格递增（A-3 保证），可以二分；用 lower_bound 手写避免依赖 <algorithm> 的谓词开销
    std::size_t lo = 0;
    std::size_t hi = display.x.size() - 1;
    while (lo < hi) {
        const std::size_t mid = lo + (hi - lo) / 2;
        if (display.x[mid] < x_data) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    // 候选：lo 与 lo-1
    std::size_t best = lo;
    if (lo > 0 && std::fabs(display.x[lo - 1] - x_data) <= std::fabs(display.x[lo] - x_data)) {
        best = lo - 1;
    }
    out.found = true;
    out.display_index = best;
    out.x = display.x[best];
    out.y = display.y[best];
    // `kFull` 的 src_index 为空 = 恒等映射（基准是 first_src）
    out.src_index = display.src_index.empty()
            ? (display.first_src + static_cast<std::uint64_t>(best))
            : display.src_index[best];
    // 正常路径下显示点就是源样本，所以 from_display_point 只反映"源还在不在"。
    out.from_display_point = !src_alive;
    return out;
}

} // namespace ui
} // namespace dva
