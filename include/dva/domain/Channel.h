// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 领域层：通道（P3 详细设计 §3.2 / §3.4 / §3.5）
//
// 逐字段的"缺了会怎样"见设计 §3.2 的表。这里只强调两条最容易漏的：
//   - role 与 suggested_role 是两个字段：前者只能由上层显式指派，后者是
//     io 插件给的提示。把提示当事实，就是原系统"第二个通道就是转速"的翻版。
//   - quality 与 kind 是正交的：kind 说"这是什么"，quality 说"这份数据可不可信"。

#pragma once

#include "dva/domain/Axis.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace dva {
namespace domain {

/// 会话内稳定下标（0..N-1）。跨会话必须重新枚举——见设计 §4.5 的论证。
using ChannelId = std::uint32_t;

/// 通道角色。unknown 是默认值，**不得假定**。
enum class ChannelRole : std::uint32_t {
    unknown = 0,
    vibration = 1,
    speed = 2, // 转速（rpm）
    keyphasor = 3,
    temperature = 4,
    other = 5,
};

/// 时间语义。来源是 DWGetChannelProps(DW_CH_TYPE)，**不是** data_type
/// （实测 338 通道样本全部 data_type=5 但 CH_TYPE=1，见设计 §2.1 F-7）。
enum class ChannelKind : std::uint32_t {
    sync = 0,
    async = 1,
    scalar = 2,
};

/// 数据质量。与 kind 正交：一个 sync 通道也可能因为时间戳非单调而降级。
enum class ChannelQuality : std::uint32_t {
    ok = 0,
    degraded = 1, // 有已知偏差但可用（如 SDK 对异步通道返回 rc=10）
    unverified = 2, // 数据可疑（非单调时间戳、含 NaN 样本、类型未识别）
    empty = 3, // 0 样本（合法状态，不是错误）
};

/// 样本数组元素类型。P3 恒为 f64（SDK 已给 scaled 值）。
enum class SampleType : std::uint32_t {
    f64 = 0,
};

struct Channel
{
    ChannelId id = 0;
    /// 厂商原生索引。仅供诊断与定位，**宿主不得据此做业务判断**。
    std::uint64_t native_index = 0;

    std::string name; // UTF-8
    std::string unit; // UTF-8；空串表示无量纲

    /// 显式指派的角色。默认 unknown，需要转速的算子遇到 unknown 必须拒绝。
    ChannelRole role = ChannelRole::unknown;
    /// io 插件给的提示（unit == "rpm" 等）。只用于 UI 默认勾选，不是事实。
    ChannelRole suggested_role = ChannelRole::unknown;

    ChannelKind kind = ChannelKind::sync;
    AxisSpec axis;

    std::uint64_t sample_count = 0;
    SampleType sample_type = SampleType::f64;

    ChannelQuality quality = ChannelQuality::ok;
    /// quality != ok 时的可读原因（面向用户的中文）。
    std::string quality_note;

    bool has_role(ChannelRole want) const noexcept { return role == want; }
};

const char *channel_role_name(ChannelRole role) noexcept;
const char *channel_kind_name(ChannelKind kind) noexcept;
const char *channel_quality_name(ChannelQuality quality) noexcept;

} // namespace domain
} // namespace dva
