// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 方法卡的**展示表**（离线页，S4a-2）
//
// ## 为什么要有这张表，而不是直接用目录的 28 条
//
// 目录是**算子**清单（28 个），原型是**方法**清单（16 张卡）——两者不是一一对应：
//   * 一个卡可能对应两个算子（阶次谱有定转速/变转速两个 op）；
//   * 三个元 op（`engine.*`）与齿轮参数不是"方法"，不进卡片；
//   * 卡片需要一句人话说明（"幅频/相频特性，识别共振"），目录的 `title` 是长名字。
//
// 所以这是**表现层**的映射表：卡的顺序、分组、说明在这里定，`op_id` 指向真正的算子。
// 设计 §6.4 的"原型卡片 ↔ op_id"对应表就是它的来源。
//
// ## 纪律
//
// * 卡片顺序 = 原型顺序（图谱 11 项在前，信号处理 5 项在后）；
// * 只列 `has_backend` 能判的算子——但**不在这里判**，页面按 `ShellContext` 判；
// * 说明文案属用户可见文案，集中在这里（§5.4 的"文案集中"口径）。

#pragma once

#include <array>
#include <cstddef>

namespace dva {
namespace ui {
namespace shell {

enum class MethodGroup {
    kSpectrum = 0, ///< 图谱分析方法
    kSignal = 1, ///< 信号处理方法
};

struct MethodCard
{
    const char *op_id;
    const char *title;
    const char *desc;
    MethodGroup group;
};

/// 16 张卡，顺序即显示顺序（3 列网格按此铺）。
inline constexpr std::array<MethodCard, 16> kMethodCards{ {
        // ---- 图谱分析方法（11 项）
        { "spectrum.bode", "伯德图", "幅频 / 相频特性，识别共振", MethodGroup::kSpectrum },
        { "spectrum.order.fixed", "阶次谱", "查看转频倍数与齿轮啮合阶次", MethodGroup::kSpectrum },
        { "order.track", "阶次追踪", "观察目标阶次随时间的变化", MethodGroup::kSpectrum },
        { "timefreq.order_rpm", "阶次-转速谱密度", "定位不同转速下的阶次能量",
          MethodGroup::kSpectrum },
        { "timefreq.freq_rpm", "频率-转速谱密度", "观察固定频率与转速关系",
          MethodGroup::kSpectrum },
        { "timefreq.freq_time", "频率-时间谱密度", "观察频率成分何时出现", MethodGroup::kSpectrum },
        { "timefreq.waterfall", "瀑布图频率切面", "查看多时刻频谱及指定频率切面",
          MethodGroup::kSpectrum },
        { "spectrum.envelope", "包络谱", "分析周期冲击与轴承故障特征", MethodGroup::kSpectrum },
        { "plot.polar", "极坐标", "观察幅值与相位关系", MethodGroup::kSpectrum },
        { "plot.orbit", "轴心轨迹", "需要 X/Y 两路正交通道", MethodGroup::kSpectrum },
        { "feature.analysis", "特征分析与对比", "批量查看特征并支持结果追溯",
          MethodGroup::kSpectrum },
        // ---- 信号处理方法（5 项）
        { "decomp.emd.all", "经验模态分解（EMD）", "自适应分解信号，查看各 IMF",
          MethodGroup::kSignal },
        { "decomp.eemd.all", "集合经验模态分解（EEMD）", "通过集合平均缓解模态混叠",
          MethodGroup::kSignal },
        { "decomp.vmd.all", "变分模态分解（VMD）", "指定分量数 K 进行分解", MethodGroup::kSignal },
        { "filter.morphology", "迭代数学形态学", "对比降噪前后的时域信号", MethodGroup::kSignal },
        { "display.lttb", "降采样（LTTB）", "保形压缩数据，仅用于展示优化", MethodGroup::kSignal },
} };

constexpr std::size_t method_card_count(MethodGroup group)
{
    std::size_t n = 0;
    for (const MethodCard &c : kMethodCards) {
        if (c.group == group) {
            ++n;
        }
    }
    return n;
}

} // namespace shell
} // namespace ui
} // namespace dva
