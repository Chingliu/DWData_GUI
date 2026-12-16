// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 领域层：元数据不变量校验（P3 详细设计 §3.6）
//
// 校验的是**元数据自洽性**，不涉及样本内容：
//   - 时间戳非单调是样本内容问题 → 由读取层判定并写进 ChannelQuality（§4.9.3）
//   - 单位为空不是错误 → 由需要量纲的算子返回 UNSUPPORTED（§3.6）
//
// 处置原则（§3.6）：能定位到**单个通道**的问题 → 把该通道标 unverified 并记录，
// 不拒绝整个数据集；能让"数据含义"整体失效的问题才拒绝。所以本文件的违规
// 默认是"这个通道不可用"，由 apply_quality_from_report 落到 quality 上。
//
// 为什么不用异常：跨 ABI 禁止异常，领域层保持一致——全部返回值 + 报告对象。

#pragma once

#include "dva/domain/TestRun.h"

#include <cstdint>
#include <string>
#include <vector>

namespace dva {
namespace domain {

/// 违反的元数据不变量。
enum class Violation : std::uint32_t {
    none = 0,

    // ---- 单通道 ----
    scalar_with_axis, // kind==scalar 但 axis != none
    scalar_count_too_large, // kind==scalar 但 sample_count > 1
    scalar_rate_nonzero, // kind==scalar 但 sample_rate != 0
    non_scalar_without_axis, // kind != scalar 但 axis == none
    uniform_rate_not_positive, // uniform_time 但 fs <= 0（index/fs 会除零）
    timestamped_bad_range, // timestamped 但 t_last <= t0
    timestamped_too_short, // timestamped 但 sample_count < 2
    name_empty, // 通道名为空

    // ---- 跨通道 ----
    duplicate_channel_id, // 通道 id 重复
    multiple_speed_channels, // 显式指派了多个 speed 角色，算子无法确定用哪个
};

const char *violation_name(Violation v) noexcept;

/// 校验报告。逐条记录，不在第一条就返回——否则用户改一处、再报下一处。
struct ValidationReport
{
    struct Item
    {
        ChannelId channel = 0;
        Violation code = Violation::none;
        std::string detail;
    };

    std::vector<Item> items;

    bool ok() const noexcept { return items.empty(); }
    std::size_t count() const noexcept { return items.size(); }
    /// 第一条违规的可读描述；无违规返回空串。
    std::string first() const;
};

/// 校验单个通道。不修改入参。
ValidationReport validate_channel(const Channel &ch);

/// 校验整个数据集（逐通道 + 跨通道）。
///
/// 跨通道只强制两条：id 唯一、speed 角色至多一个。
/// **不**校验"所有通道采样率一致"——实测真实样本是 25600 Hz × 3 + 5.22 Hz × 1
/// 的混合，那条旧不变量在真实数据上不成立（设计 §2.2 的冲突 #1）。
ValidationReport validate_test_run(const TestRun &run);

/// 把报告里涉及的通道标为 unverified（附原因）。返回被修改的通道数。
///
/// 语义是"该通道不可用，但文件仍可打开"——不是拒绝整个数据集。
std::size_t apply_quality_from_report(TestRun *run, const ValidationReport &report);

} // namespace domain
} // namespace dva
