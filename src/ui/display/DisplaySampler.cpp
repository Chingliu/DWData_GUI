// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 显示采样器实现（P6-S3，设计 §6.2–§6.5）

#include "DisplaySampler.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace dva {
namespace ui {

namespace {

/// 无效值（NaN/Inf）不参与 min/max：Qwt 画不了它们，让它们参与比较会把
/// 整桶的 min/max 变成 NaN（`NaN < x` 恒 false），图上出现空洞而没人知道为什么。
bool finite(double v)
{
    return std::isfinite(v);
}

DisplaySeries make_full(const SampleRequest &req)
{
    DisplaySeries out;
    out.applied = domain::DisplayMode::kFull;
    out.first_src = req.first;
    out.source_points = req.last - req.first + 1;
    out.recomputed_for_viewport = false;
    const std::size_t n = out.source_points;
    out.x.resize(n);
    out.y.resize(n);
    // kFull：src_index 留空 = 恒等映射（设计 §6.3）
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t s = req.first + i;
        out.x[i] = (req.x != nullptr) ? req.x[s] : static_cast<double>(s);
        out.y[i] = req.y[s];
    }
    return out;
}

/// min-max 桶采样。
///
/// **首尾各成一个单元素桶**——这是同时满足 A-1/A-2 与 B-1 的唯一办法：
/// 若把首点并进第一个桶，该桶的 min/max 未必包含首点，A-1 就不成立；
/// 若在桶外额外补一个首点，那个桶就有 3 个点，B-1 又不成立。
/// 单元素桶的 min == max，正好落到 B-4（去重成 1 点）。
DisplaySeries make_minmax(const SampleRequest &req)
{
    DisplaySeries out;
    out.applied = domain::DisplayMode::kMinMaxBucket;
    out.first_src = req.first;
    const std::size_t n = req.last - req.first + 1;
    out.source_points = n;
    out.recomputed_for_viewport = true;

    // 每个桶最多产 2 点，所以桶数 ≈ px_width；首尾各占 1 桶。
    const std::size_t buckets_wanted = std::max<std::size_t>(1, req.px_width);
    const std::size_t interior = (n > 2) ? (n - 2) : 0;
    const std::size_t step = std::max<std::size_t>(
            1, (interior + buckets_wanted - 1) / std::max<std::size_t>(1, buckets_wanted));

    auto push = [&out](std::size_t src, double xv, double yv) {
        out.x.push_back(xv);
        out.y.push_back(yv);
        out.src_index.push_back(static_cast<std::uint64_t>(src));
    };
    auto xat = [&req](std::size_t s) {
        return (req.x != nullptr) ? req.x[s] : static_cast<double>(s);
    };

    // 首点独占一桶
    push(req.first, xat(req.first), req.y[req.first]);
    if (n == 1) {
        return out;
    }

    // 中间按 step 分桶
    std::size_t s = req.first + 1;
    const std::size_t interior_end = req.last; // 不含末点
    while (s < interior_end) {
        const std::size_t e = std::min(s + step, interior_end);
        std::size_t argmin = s;
        std::size_t argmax = s;
        bool has_min = false;
        bool has_max = false;
        for (std::size_t i = s; i < e; ++i) {
            if (!finite(req.y[i])) {
                continue;
            }
            if (!has_min || req.y[i] < req.y[argmin]) {
                argmin = i;
                has_min = true;
            }
            if (!has_max || req.y[i] > req.y[argmax]) {
                argmax = i;
                has_max = true;
            }
        }
        if (!has_min && !has_max) {
            // 整桶无效：保留一个点，避免图上出现"整段消失"却没人知道。
            push(s, xat(s), req.y[s]);
        } else if (argmin == argmax) {
            // B-4：min == max（恒定段）只输出一个点
            push(argmin, xat(argmin), req.y[argmin]);
        } else {
            // B-3：按源下标顺序输出，保证与 x 顺序一致（否则折线自交）
            const std::size_t lo = std::min(argmin, argmax);
            const std::size_t hi = std::max(argmin, argmax);
            push(lo, xat(lo), req.y[lo]);
            push(hi, xat(hi), req.y[hi]);
        }
        s = e;
    }

    // 末点独占一桶（n > 1 时一定与首点不同）
    push(req.last, xat(req.last), req.y[req.last]);
    return out;
}

/// LTTB（Largest-Triangle-Three-Buckets）。
///
/// **不承诺峰值位置**（A-4 只对 min-max 成立）：三角形面积判据会削掉宽度
/// 1 像素的尖峰，而振动分析里尖峰就是故障特征——所以绑定表不让它碰冲击信号。
DisplaySeries make_lttb(const SampleRequest &req)
{
    DisplaySeries out;
    out.applied = domain::DisplayMode::kLttb;
    out.first_src = req.first;
    const std::size_t n = req.last - req.first + 1;
    out.source_points = n;
    out.recomputed_for_viewport = true;

    const std::size_t threshold = std::max<std::size_t>(3, req.px_width);
    if (n <= threshold) {
        return make_full(req);
    }
    auto xat = [&req](std::size_t s) {
        return (req.x != nullptr) ? req.x[s] : static_cast<double>(s);
    };
    auto push = [&out, &xat, &req](std::size_t src) {
        out.x.push_back(xat(src));
        out.y.push_back(req.y[src]);
        out.src_index.push_back(static_cast<std::uint64_t>(src));
    };

    push(req.first);
    const double every = static_cast<double>(n - 2) / static_cast<double>(threshold - 2);
    std::size_t a = req.first;
    for (std::size_t i = 0; i < threshold - 2; ++i) {
        // 当前桶 [start, end)，下一桶 [end, next_end)
        std::size_t start = static_cast<std::size_t>(std::floor(static_cast<double>(i) * every))
                + req.first + 1;
        std::size_t end = static_cast<std::size_t>(std::floor(static_cast<double>(i + 1) * every))
                + req.first + 1;
        std::size_t next_end =
                static_cast<std::size_t>(std::floor(static_cast<double>(i + 2) * every)) + req.first
                + 1;
        end = std::min(end, req.last);
        next_end = std::min(next_end, req.last);
        if (start >= end) {
            continue;
        }
        // 下一桶的平均点（若为空则用末点）
        double avg_x = 0.0;
        double avg_y = 0.0;
        std::size_t avg_n = 0;
        for (std::size_t j = end; j < next_end; ++j) {
            if (!finite(req.y[j])) {
                continue;
            }
            avg_x += xat(j);
            avg_y += req.y[j];
            ++avg_n;
        }
        if (avg_n == 0) {
            avg_x = xat(req.last);
            avg_y = req.y[req.last];
            avg_n = 1;
        }
        avg_x /= static_cast<double>(avg_n);
        avg_y /= static_cast<double>(avg_n);

        const double ax = xat(a);
        const double ay = req.y[a];
        double best_area = -1.0;
        std::size_t best = start;
        for (std::size_t j = start; j < end; ++j) {
            if (!finite(req.y[j])) {
                continue;
            }
            const double area =
                    std::fabs((ax - avg_x) * (req.y[j] - ay) - (ax - xat(j)) * (avg_y - ay));
            if (area > best_area) {
                best_area = area;
                best = j;
            }
        }
        push(best);
        a = best;
    }
    push(req.last);
    return out;
}

DisplaySeries make_stride(const SampleRequest &req, std::vector<std::string> *diags)
{
    DisplaySeries out;
    out.applied = domain::DisplayMode::kStride;
    out.first_src = req.first;
    const std::size_t n = req.last - req.first + 1;
    out.source_points = n;
    out.recomputed_for_viewport = true;

    const std::size_t step =
            std::max<std::size_t>(1, n / std::max<std::size_t>(1, req.px_width * 2));
    for (std::size_t s = req.first; s <= req.last; s += step) {
        out.x.push_back((req.x != nullptr) ? req.x[s] : static_cast<double>(s));
        out.y.push_back(req.y[s]);
        out.src_index.push_back(static_cast<std::uint64_t>(s));
    }
    if (out.x.empty()
        || out.x.back() != ((req.x != nullptr) ? req.x[req.last] : static_cast<double>(req.last))) {
        out.x.push_back((req.x != nullptr) ? req.x[req.last] : static_cast<double>(req.last));
        out.y.push_back(req.y[req.last]);
        out.src_index.push_back(static_cast<std::uint64_t>(req.last));
    }
    if (diags != nullptr) {
        // 设计 §6.2：`kStride` **必须带诊断**——它不保极值，用户有权知道。
        diags->push_back("display_stride_downsample");
    }
    return out;
}

} // namespace

DisplaySeries sample(const SampleRequest &req, std::vector<std::string> *diags)
{
    DisplaySeries out;
    if (req.y == nullptr || req.count == 0 || req.first >= req.count) {
        return out;
    }
    SampleRequest r = req;
    r.last = std::min(req.last, req.count - 1);
    if (r.first > r.last) {
        return out;
    }
    const std::size_t n = r.last - r.first + 1;

    // 规则 3（§6.4）：缩放到显示点数 ≥ 源点数时退回全量
    if (n <= 2 * r.px_width) {
        return make_full(r);
    }
    switch (r.mode) {
    case domain::DisplayMode::kFull:
        return make_full(r);
    case domain::DisplayMode::kMinMaxBucket:
        return make_minmax(r);
    case domain::DisplayMode::kLttb:
        return make_lttb(r);
    case domain::DisplayMode::kStride:
        return make_stride(r, diags);
    }
    return make_full(r);
}

} // namespace ui
} // namespace dva
