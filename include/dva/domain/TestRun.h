// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 领域层：试验数据集（P3 详细设计 §3.1 / §4.3 的时间原点三分）
//
// **TestRun 不持有样本。** 实测样本 23,041,567 点 = 176 MiB（不含时间戳），
// 聚合根一旦持有它，"打开一个文件"就决定了内存下界，P5 的并发模型直接崩。
// 领域模型的职责是描述数据，不是装数据——样本经 Ports.h 的 ITestDataReader 按块取。
//
// 硬规则（§5.6.1）：TestRun 的 sizeof 与样本数无关。测试里用 100 点与 1000 万点
// 各构造一次，断言 sizeof 相同。

#pragma once

#include "dva/domain/Channel.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dva {
namespace domain {

/// 来源引用：路径 + 大小 + mtime + 可选指纹。用于结果追溯与缓存失效。
struct SourceRef
{
    std::string path;
    std::uint64_t size = 0;
    std::int64_t mtime_unix = 0;
    /// 前 64 KB 哈希（P3 可不填；M6 缓存层需要）。
    std::string fingerprint;
};

/// 时间原点：三种时间必须分开存（设计 §4.3 R6）。
///
/// v1.3 曾把它们压成一个 t0_ns 再标 epoch_unknown —— 名字叫 ns 就已经在暗示
/// "这是一个纳秒时间戳"，标一个布尔救不回来：实施者看到 t0_ns 就会拿它做差、
/// 做绝对时间格式化。
struct TimeOrigin
{
    /// 该通道第一点相对文件起点的偏移（秒）。所有时间轴运算用它。
    double relative_t0_s = 0.0;

    /// 厂商原始字段（天）。**不透明值**：纪元未知（官方四份示例都不解释它），
    /// 只保留来源信息，不参与任何计算。
    double start_store_time_days = 0.0;

    /// 纪元是否已知。P3 恒为 false —— 官方不定义，无法可靠换算。
    bool epoch_known = false;

    struct WallClock
    {
        std::int64_t unix_ns = 0;
    };

    /// 只有 epoch_known == true 时才存在。默认 nullopt，用于显示，不用于计算。
    std::optional<WallClock> absolute;
};

/// 一次打开会话的数据集（只读快照）。
struct TestRun
{
    /// 会话标识（不等于文件名；同一文件两次打开是两个 id）。
    std::string id;
    SourceRef source;
    TimeOrigin origin;
    std::vector<Channel> channels;

    const Channel *find(ChannelId id) const noexcept
    {
        for (const auto &c : channels) {
            if (c.id == id) {
                return &c;
            }
        }
        return nullptr;
    }

    const Channel *find_by_name(std::string_view name) const noexcept
    {
        for (const auto &c : channels) {
            if (c.name == name) {
                return &c;
            }
        }
        return nullptr;
    }

    /// 显式指派的转速通道。未指派返回 nullopt —— **不回退到"单位像 rpm"**。
    /// 需要转速的算子拿到 nullopt 必须返回 UNSUPPORTED，不得猜。
    std::optional<ChannelId> speed_channel() const noexcept
    {
        for (const auto &c : channels) {
            if (c.role == ChannelRole::speed) {
                return c.id;
            }
        }
        return std::nullopt;
    }

    /// 一次会话内通道数（不含被过滤的数组/文本/复数通道）。
    std::size_t supported_channel_count() const noexcept { return channels.size(); }
};

} // namespace domain
} // namespace dva
