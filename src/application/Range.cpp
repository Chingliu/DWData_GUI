// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 区间解析的唯一实现（P5-S0-11，对应 P5 详细设计 §4.2.1）
//
// 这个文件短得可疑，但它承担的是"全仓只有一种区间语义"。任何地方再写一遍
// `count == 0 ? len - start : count`，GATE-P5-19 就会红。

#include "dva/application/Range.h"

namespace dva {
namespace application {

const char *RangeDecision::decision_name() const noexcept
{
    switch (kind) {
    case RangeDecisionKind::kAsRequested:
        return "as_requested";
    case RangeDecisionKind::kFirstN:
        return "first_n";
    case RangeDecisionKind::kRejected:
        return "rejected";
    }
    return "rejected";
}

RangeResolution resolve_range(std::uint64_t start, std::uint64_t count, std::uint64_t sample_count)
{
    RangeResolution r;

    // 通道长度未知不是"区间非法"：它是 P3 没给出长度，属于能力不足。
    // 混报会让 UI 提示用户"改区间"，而改区间根本没用。
    if (sample_count == 0) {
        r.error_code = "LengthUnknown";
        r.error_message_zh = "通道长度未知，无法校验区间";
        return r;
    }

    // start == sample_count 也是越界：区间是左闭右开的空区间，取 0 个点没有意义，
    // 而"取到末尾"应该写成 count=0 且 start < sample_count。
    if (start >= sample_count) {
        r.error_code = "StartOutOfRange";
        r.error_message_zh = "起始下标 " + std::to_string(start) + " 超出通道长度 "
                + std::to_string(sample_count);
        return r;
    }

    const std::uint64_t remain = sample_count - start; // 已保证不溢出
    const std::uint64_t span = (count == 0) ? remain : count;

    // 溢出安全的越界判定：不能写 start + count > sample_count。
    if (span > remain) {
        r.error_code = "SpanOutOfRange";
        r.error_message_zh = "请求 " + std::to_string(count) + " 点，但从 " + std::to_string(start)
                + " 起只剩 " + std::to_string(remain) + " 点";
        return r;
    }

    r.ok = true;
    r.start = start;
    r.span = span;
    return r;
}

RangeDecision decide_input_range(std::uint64_t resolved_span, std::uint64_t cap_samples,
                                 InputPolicy policy)
{
    RangeDecision d;

    // 目录未声明上限：允许执行，但必须留诊断。静默当作"无限制"等于把
    // "算子没说"伪装成"算子说不限"（§4.2 第一行）。
    if (cap_samples == 0) {
        d.kind = RangeDecisionKind::kAsRequested;
        d.analysed = resolved_span;
        d.warn = "no_declared_cap";
        return d;
    }

    if (resolved_span <= cap_samples) {
        d.kind = RangeDecisionKind::kAsRequested;
        d.analysed = resolved_span;
        return d;
    }

    if (policy == InputPolicy::kFirstN) {
        d.kind = RangeDecisionKind::kFirstN;
        d.analysed = cap_samples;
        d.truncated = true;
        return d;
    }

    // kAsRequested 与 kRejectIfExceeds 在超限时的行为相同：拒绝。
    // 差别在于 kAsRequested 表示"调用方以为不用截断"，诊断文案据此区分。
    d.kind = RangeDecisionKind::kRejected;
    d.analysed = 0;
    d.reject_reason_zh = "算子最多接受 " + std::to_string(cap_samples) + " 点，请求 "
            + std::to_string(resolved_span) + " 点";
    return d;
}

} // namespace application
} // namespace dva
