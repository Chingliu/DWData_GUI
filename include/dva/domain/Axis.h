// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 领域层：时间轴（P3 详细设计 §3.3）
//
// 为什么是判别式联合而不是 double sample_rate：
//   原系统把"等间隔采样""真实时间戳""阶次""角度"全部压成一个 fs，结果
//   拿 fs 去乘一个非等间隔的时间戳（转速通道）就得到 Inf 轴。这里用 kind
//   显式区分，让"用错轴"变成编译期/校验期能拦住的事。
//
// 硬约束（§5.6.1 的"不持有样本"）：本文件不出现任何 std::vector，
// 时间戳与样本一样按块读（SampleBuffer.ts_s）。所以 AxisSpec 无堆分配。

#pragma once

#include <cstdint>
#include <string_view>

namespace dva {
namespace domain {

/// 等间隔时间轴：第 i 点的时间 = t0_s + i / sample_rate_hz。
struct UniformTimeAxis
{
    double sample_rate_hz = 0.0;
    double t0_s = 0.0;
};

/// 非等间隔时间轴：只存来源与两个端点，**不持有时间戳数组**。
///
/// t_last_s 是"整体对不对"的锚点：它由 io.channels 一次给出，与任何单次
/// 读取无关。只保留逐块读取层的不变量（ts_count == count）时，一个
/// 起点错位的时间戳序列也能通过每次检查。
struct TimestampedAxis
{
    enum class Source : std::uint32_t {
        native = 0, // SDK 直接给出时间戳
        derived = 1, // 由其它信息推导（如 wf_increment）
    };

    Source source = Source::native;
    double t0_s = 0.0;
    double t_last_s = 0.0;
};

/// 阶次轴（由转速重采样得到）。P4 的算子产出，P3 只定义形状。
struct OrderAxis
{
    double max_order = 0.0;
    std::uint32_t resolution = 0;
};

/// 角度域轴（等角度间隔）。
struct AngleAxis
{
    double samples_per_rev = 0.0;
};

/// 频率轴（P5 的 T-APP-025，P3 结项后补丁）。
///
/// 为什么它必须是**独立的一种 kind** 而不是 `uniform_time` 换个单位：
/// 频率轴的"等间隔"是**频域**等间隔（Δf = fs / n），与时间轴上的
/// `sample_rate_hz` 不是同一件事——用时间轴表达频率轴，下游拿
/// `index / fs` 算横坐标会得到"秒"，而图上写的是 Hz（旧系统伯德/包络谱
/// 全部如此）。P6 画图时必须能从 `kind` 直接知道"这是频率"。
struct FrequencyAxis
{
    double f_min_hz = 0.0;
    double f_max_hz = 0.0;
    std::uint32_t bins = 0;
    /// 频率分辨率 Δf（Hz）。与 `bins` 不互为冗余：单边谱只取一半 bins，
    /// 而 Δf 恒为 `fs / n_fft`——两者由不同事实给出，互相推导会掩盖单边/双边错误。
    double resolution_hz = 0.0;
};

/// 转速轴（T-APP-025）。变转速图谱（阶次-转速、频率-转速）的横轴。
///
/// `rpm_min` / `rpm_max` 是**实测包络**而不是配置值：旧系统变转速窗体把
/// 转速填充循环注释掉，转速列全 0，图上画出一条压在横轴上的曲线却"看起来有数据"。
/// 用实测端点，`rpm_min == rpm_max` 时就能被识别成"没有转速变化"。
struct RpmAxis
{
    double rpm_min = 0.0;
    double rpm_max = 0.0;
    std::uint32_t bins = 0;
};

/// 六种轴 + "无轴"（共七个 `Kind`）。
///
/// none 只属于 SCALAR 通道与**没有序列坐标**的输出（如轴心轨迹的两个坐标分量、
/// 极坐标的幅值半径）。它不是"轴未知"，也不能用 sample_rate_hz == 0 的
/// UniformTime 代替——那会违反"fs 必须 > 0"（否则 index / fs 除零）。
struct AxisSpec
{
    enum class Kind : std::uint32_t {
        none = 0,
        uniform_time = 1,
        timestamped = 2,
        order = 3,
        angle = 4,
        frequency = 5, // T-APP-025
        rpm = 6, // T-APP-025
    };

    Kind kind = Kind::none;
    UniformTimeAxis uniform; // kind == uniform_time 时有效
    TimestampedAxis stamped; // kind == timestamped 时有效
    OrderAxis order; // kind == order 时有效
    AngleAxis angle; // kind == angle 时有效
    FrequencyAxis freq; // kind == frequency 时有效
    RpmAxis rpm; // kind == rpm 时有效

    static AxisSpec make_none() { return AxisSpec{}; }

    // 两个工厂都收**整个值对象**，不收两个 double。
    //
    // 为什么：`make_uniform_time(fs, t0)` 两个相邻 double 传反了编译器不报错，
    // 而 fs = 0 会让 `index / fs` 变成 Inf——原系统"阶次轴 Inf"正是这一类
    // 静默错误。用值对象把"传反"变成编译期不成立，比 NOLINT 压掉告警更诚实
    // （同 tests/contract/bridge_smoke.cpp 的 copy_file）。
    static AxisSpec make_uniform_time(UniformTimeAxis axis)
    {
        AxisSpec a;
        a.kind = Kind::uniform_time;
        a.uniform = axis;
        return a;
    }

    static AxisSpec make_timestamped(TimestampedAxis axis)
    {
        AxisSpec a;
        a.kind = Kind::timestamped;
        a.stamped = axis;
        return a;
    }

    static AxisSpec make_frequency(FrequencyAxis axis)
    {
        AxisSpec a;
        a.kind = Kind::frequency;
        a.freq = axis;
        return a;
    }

    static AxisSpec make_rpm(RpmAxis axis)
    {
        AxisSpec a;
        a.kind = Kind::rpm;
        a.rpm = axis;
        return a;
    }
};

const char *axis_kind_name(AxisSpec::Kind kind) noexcept;

/// `axis_kind_name` 的逆。**只认全等**（大小写敏感、不认别名、不认前后空白）：
/// 它的唯一用途是把目录里的 `outputs[].axes` 字符串翻译成 `Kind`，而目录是人写的
/// 契约文件——宽容解析会让 `"Frequency"` 这种拼写错误静默变成 `frequency`，
/// 于是"轴定义写错了"这件事在门禁里看不出来。
///
/// 失败返回 false 且**不写** `*out`（不回退到 `none`：`none` 是一个有意义的
/// 事实"没有序列坐标"，拿它当解析失败的结果会让"轴没声明"伪装成"确实无轴"）。
bool axis_kind_from_name(const std::string_view name, AxisSpec::Kind *out) noexcept;

} // namespace domain
} // namespace dva
