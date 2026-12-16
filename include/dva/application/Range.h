// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 输入区间（P5-S0-11，对应 P5 详细设计 §4.2 / §4.2.1 / §A.7.3）
//
// 这个头存在的唯一理由：**`count == 0` 只能有一种解释**。
// v2.1 的设计里它同时被解释成"到末尾"和"非法"，实施者只能二选一，无论选哪个
// 都会让另一半用例红（外部评审二 P1-1）。所以区间展开只有一个实现：
// `resolve_range()`，仓库内禁止第二处 `count == 0 ? ...` 的写法（GATE-P5-19）。
//
// 两件事必须分清（A.7.3）：
//   - `RangeResolution`：start/count 在**通道长度**内合法吗（越界、溢出）；
//   - `RangeDecision`  ：合法区间超出算子 `max_samples` 时怎么办（策略）。
// 把它们合成一个函数，就会有人把 count==0 的展开逻辑写进策略层，重复实现。

#pragma once

#include <cstdint>
#include <string>

namespace dva {
namespace application {

/// 超限策略（§4.1）。默认拒绝：旧系统三档静默截断（50000/10000/5000）是它
/// 最被诟病的缺陷，默认截断等于把缺陷原样搬过来（ADR-P5-D）。
enum class InputPolicy {
    kAsRequested = 0, // 严格按请求区间
    kRejectIfExceeds = 1, // 超过目录 max_samples 即拒绝（默认）
    kFirstN = 2, // 显式允许取前 N（调用方必须声明"我知道会少算"）
};

/// 结果元数据里的区间记录（§4.2 权威结构体）。
/// `count` 保留用户原值，`requested_span` 是展开后的点数——两者都要留，
/// 否则 UI 无法原样回显用户输入，也无法证明"到底算了多少点"（E2E-2）。
struct InputRange
{
    std::uint64_t start = 0;
    std::uint64_t count = 0; // 用户原始请求（0 = 到末尾，保留原值）
    std::uint64_t requested_span = 0; // 解析后的请求点数（count==0 已展开）
    std::uint64_t original_count = 0; // 通道全长
    std::uint64_t analysed_count = 0; // 实际进入算子的点数
    InputPolicy policy = InputPolicy::kRejectIfExceeds;
    std::uint64_t cap_samples = 0; // 目录 max_samples；0 = 未声明
    std::string policy_source; // "catalog" | "user" | "legacy_compat"
    std::string decision; // "as_requested" | "rejected" | "first_n"
};

/// 区间解析结果（§4.2.1）。`ok == false` 时 `error_code` 必非空。
struct RangeResolution
{
    bool ok = false;
    std::uint64_t start = 0;
    std::uint64_t span = 0; // 解析后的实际点数（count==0 已展开）
    std::string error_code; // "LengthUnknown" | "StartOutOfRange" | "SpanOutOfRange"
    std::string error_message_zh;
};

/// 超限决策（A.7.3）。与 `RangeResolution` 串联使用，不重复做区间展开。
enum class RangeDecisionKind {
    kAsRequested = 0,
    kFirstN = 1,
    kRejected = 2,
};

struct RangeDecision
{
    RangeDecisionKind kind = RangeDecisionKind::kAsRequested;
    std::uint64_t analysed = 0; // kFirstN 时 = cap，否则 = 请求点数
    bool truncated = false; // kFirstN 时恒为 true，必须回写结果元数据
    std::string warn; // 非空即进诊断（如 "no_declared_cap"）
    std::string reject_reason_zh;

    const char *decision_name() const noexcept;
};

/// **唯一**的区间展开实现（§4.2.1）。
///
/// 越界判定必须写成 `span > sample_count - start`，不能写成
/// `start + count > sample_count`：两个 uint64 相加在 start=2^64-1、count=2 时
/// 会回绕成很小的数，把"越界"判成"合法"，随后一个荒谬的 analysed_count 进入
/// 算子——F-44/F-45 直接构造这个输入。
RangeResolution resolve_range(std::uint64_t start, std::uint64_t count, std::uint64_t sample_count);

/// 在已解析区间上套用 `InputPolicy`（§4.2 决策表）。
///
/// `cap_samples == 0` 表示目录未声明上限：允许执行，但必须带 `no_declared_cap`
/// 诊断，不允许当作"无限制"静默通过。
RangeDecision decide_input_range(std::uint64_t resolved_span, std::uint64_t cap_samples,
                                 InputPolicy policy);

} // namespace application
} // namespace dva
