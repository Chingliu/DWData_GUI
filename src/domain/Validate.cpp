// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 领域层：枚举名与不变量校验的实现。
//
// 单独一个 TU 放 name() 函数：它们被日志、诊断、测试共用，且必须是稳定字符串
// （诊断文本会进现场日志，改名会让历史日志对不上）。

#include "dva/domain/Axis.h"
#include "dva/domain/Channel.h"
#include "dva/domain/Validate.h"

#include <cmath>

namespace dva {
namespace domain {
namespace {

bool finite_positive(double x) noexcept
{
    return std::isfinite(x) && x > 0.0;
}

} // namespace

// ---------------------------------------------------------------- 名称

const char *axis_kind_name(AxisSpec::Kind kind) noexcept
{
    switch (kind) {
    case AxisSpec::Kind::none:
        return "none";
    case AxisSpec::Kind::uniform_time:
        return "uniform_time";
    case AxisSpec::Kind::timestamped:
        return "timestamped";
    case AxisSpec::Kind::order:
        return "order";
    case AxisSpec::Kind::angle:
        return "angle";
    case AxisSpec::Kind::frequency:
        return "frequency";
    case AxisSpec::Kind::rpm:
        return "rpm";
    }
    return "unknown";
}

bool axis_kind_from_name(const std::string_view name, AxisSpec::Kind *out) noexcept
{
    // 逐项全等比较。为什么不用 `std::map` / 哈希表：7 个字符串的全等比较比一次
    // 哈希查找更快，且这里没有任何需要"注册"的东西——加一个 Kind 就必须改
    // `axis_kind_name`，两处挨着写才不容易漏（漏了会被 `p5.axis_spec` 抓到）。
    if (name == "none") {
        *out = AxisSpec::Kind::none;
        return true;
    }
    if (name == "uniform_time") {
        *out = AxisSpec::Kind::uniform_time;
        return true;
    }
    if (name == "timestamped") {
        *out = AxisSpec::Kind::timestamped;
        return true;
    }
    if (name == "order") {
        *out = AxisSpec::Kind::order;
        return true;
    }
    if (name == "angle") {
        *out = AxisSpec::Kind::angle;
        return true;
    }
    if (name == "frequency") {
        *out = AxisSpec::Kind::frequency;
        return true;
    }
    if (name == "rpm") {
        *out = AxisSpec::Kind::rpm;
        return true;
    }
    return false;
}

const char *channel_role_name(ChannelRole role) noexcept
{
    switch (role) {
    case ChannelRole::unknown:
        return "unknown";
    case ChannelRole::vibration:
        return "vibration";
    case ChannelRole::speed:
        return "speed";
    case ChannelRole::keyphasor:
        return "keyphasor";
    case ChannelRole::temperature:
        return "temperature";
    case ChannelRole::other:
        return "other";
    }
    return "unknown";
}

const char *channel_kind_name(ChannelKind kind) noexcept
{
    switch (kind) {
    case ChannelKind::sync:
        return "sync";
    case ChannelKind::async:
        return "async";
    case ChannelKind::scalar:
        return "scalar";
    }
    return "unknown";
}

const char *channel_quality_name(ChannelQuality quality) noexcept
{
    switch (quality) {
    case ChannelQuality::ok:
        return "ok";
    case ChannelQuality::degraded:
        return "degraded";
    case ChannelQuality::unverified:
        return "unverified";
    case ChannelQuality::empty:
        return "empty";
    }
    return "unknown";
}

const char *violation_name(Violation v) noexcept
{
    switch (v) {
    case Violation::none:
        return "none";
    case Violation::scalar_with_axis:
        return "scalar_with_axis";
    case Violation::scalar_count_too_large:
        return "scalar_count_too_large";
    case Violation::scalar_rate_nonzero:
        return "scalar_rate_nonzero";
    case Violation::non_scalar_without_axis:
        return "non_scalar_without_axis";
    case Violation::uniform_rate_not_positive:
        return "uniform_rate_not_positive";
    case Violation::timestamped_bad_range:
        return "timestamped_bad_range";
    case Violation::timestamped_too_short:
        return "timestamped_too_short";
    case Violation::name_empty:
        return "name_empty";
    case Violation::duplicate_channel_id:
        return "duplicate_channel_id";
    case Violation::multiple_speed_channels:
        return "multiple_speed_channels";
    }
    return "unknown";
}

// ---------------------------------------------------------------- 报告

std::string ValidationReport::first() const
{
    if (items.empty()) {
        return std::string();
    }
    const Item &it = items.front();
    std::string s = violation_name(it.code);
    if (!it.detail.empty()) {
        s += "：";
        s += it.detail;
    }
    return s;
}

// ---------------------------------------------------------------- 校验

ValidationReport validate_channel(const Channel &ch)
{
    ValidationReport rep;
    auto add = [&rep, &ch](Violation code, std::string detail) {
        rep.items.push_back(ValidationReport::Item{ ch.id, code, std::move(detail) });
    };

    if (ch.name.empty()) {
        add(Violation::name_empty, "通道名为空");
    }

    const bool is_scalar = (ch.kind == ChannelKind::scalar);

    if (is_scalar) {
        // 单值通道必须"无轴"。用 fs==0 的 uniform_time 代替是错的：
        // 那会让下游 index/fs 除零，而且语义上"单值"根本不是采样序列。
        if (ch.axis.kind != AxisSpec::Kind::none) {
            add(Violation::scalar_with_axis,
                std::string("scalar 通道的轴必须是 none，实际是 ") + axis_kind_name(ch.axis.kind));
        }
        if (ch.sample_count > 1) {
            add(Violation::scalar_count_too_large,
                "scalar 通道 sample_count=" + std::to_string(ch.sample_count) + "（应 <= 1）");
        }
        if (ch.axis.uniform.sample_rate_hz != 0.0) {
            add(Violation::scalar_rate_nonzero, "scalar 通道 sample_rate 必须为 0");
        }
    } else {
        if (ch.axis.kind == AxisSpec::Kind::none) {
            add(Violation::non_scalar_without_axis,
                std::string("非 scalar 通道（") + channel_kind_name(ch.kind) + "）必须有采样轴");
        }
    }

    if (ch.axis.kind == AxisSpec::Kind::uniform_time) {
        // fs 必须有限且 > 0：原系统 1/mean(dt) 取整导致轴刻度漂移，
        // 而 fs<=0 会让"第 i 点时间 = t0 + i/fs"直接除零。
        if (!finite_positive(ch.axis.uniform.sample_rate_hz)) {
            add(Violation::uniform_rate_not_positive,
                "uniform_time 的 sample_rate_hz 必须是有限正数");
        }
    }

    if (ch.axis.kind == AxisSpec::Kind::timestamped) {
        if (ch.sample_count < 2) {
            add(Violation::timestamped_too_short,
                "timestamped 通道 sample_count 应 >= 2（否则 t_last 无意义）");
        }
        const double t0 = ch.axis.stamped.t0_s;
        const double t1 = ch.axis.stamped.t_last_s;
        if (!std::isfinite(t0) || !std::isfinite(t1) || !(t1 > t0)) {
            add(Violation::timestamped_bad_range, "timestamped 的 t_last_s 必须大于 t0_s 且都有限");
        }
    }

    return rep;
}

ValidationReport validate_test_run(const TestRun &run)
{
    ValidationReport rep;

    for (const auto &ch : run.channels) {
        ValidationReport one = validate_channel(ch);
        rep.items.insert(rep.items.end(), one.items.begin(), one.items.end());
    }

    // id 唯一
    for (std::size_t i = 0; i < run.channels.size(); ++i) {
        for (std::size_t j = i + 1; j < run.channels.size(); ++j) {
            if (run.channels[i].id == run.channels[j].id) {
                rep.items.push_back(ValidationReport::Item{
                        run.channels[i].id, Violation::duplicate_channel_id,
                        "通道 id " + std::to_string(run.channels[i].id) + " 重复" });
                break;
            }
        }
    }

    // speed 角色至多一个
    std::size_t speed_count = 0;
    for (const auto &ch : run.channels) {
        if (ch.role == ChannelRole::speed) {
            ++speed_count;
        }
    }
    if (speed_count > 1) {
        rep.items.push_back(
                ValidationReport::Item{ 0, Violation::multiple_speed_channels,
                                        "显式指派了 " + std::to_string(speed_count)
                                                + " 个 speed 通道，算子无法确定用哪个" });
    }

    return rep;
}

std::size_t apply_quality_from_report(TestRun *run, const ValidationReport &report)
{
    if (run == nullptr || report.items.empty()) {
        return 0;
    }

    std::size_t touched = 0;
    for (const auto &item : report.items) {
        for (auto &ch : run->channels) {
            if (ch.id != item.channel) {
                continue;
            }
            // 已经是 unverified/empty 的不重复标；degraded 可以升级为 unverified。
            if (ch.quality == ChannelQuality::ok || ch.quality == ChannelQuality::degraded) {
                ch.quality = ChannelQuality::unverified;
                if (!ch.quality_note.empty()) {
                    ch.quality_note += "；";
                }
                ch.quality_note += violation_name(item.code);
                if (!item.detail.empty()) {
                    ch.quality_note += "：";
                    ch.quality_note += item.detail;
                }
                ++touched;
            }
            break;
        }
    }
    return touched;
}

} // namespace domain
} // namespace dva
