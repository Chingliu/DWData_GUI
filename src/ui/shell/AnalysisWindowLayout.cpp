// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 布局对照表的实现。每个条目的来源都写在注释里（WinForms 文件名 + 控件名），
// 改表之前先去看那个 Designer.cs。

#include "AnalysisWindowLayout.h"

#include <array>
#include <cstddef>

namespace dva {
namespace ui {
namespace shell {
namespace {

/// 16 条，顺序 = `MethodCatalog.h` 的卡片顺序（图谱 11 + 信号 5）。
///
/// `window_title` 取自各 `FormOffline*.Designer.cs` 的 `this.Text`；
/// `plot_tab` 取自承载 `UcSignalPlotPlot` / `FormsPlot` 的 `TabPage.Text`；
/// `param_group` 取自右栏 `groupBox15.Text`（没有参数组的窗口是 `nullptr`）。
constexpr WindowInputPolicy kSingle = WindowInputPolicy::kSingle;
constexpr WindowInputPolicy kXY = WindowInputPolicy::kOrthogonalXY;

constexpr std::array<AnalysisWindowSpec, 16> kWindowSpecs{ {
        // FormOffineBodePlot：tabPage1「伯德图」放 PlotBode_F + PlotBode_P（2 面板），
        // 右栏 groupBox11 只有 uCSA，没有参数组。
        { "spectrum.bode", "伯德图", "伯德图", nullptr, kSingle },

        // FormOfflineOrderPlot：tabPage1「阶次谱」放 PlotFreTime；groupBox15「阶次」。
        { "spectrum.order.fixed", "阶次谱", "阶次谱", "阶次", kSingle },

        // FormOfflineOrderTrackPlot：tabPage1「阶次追踪」2 图 + tabPage3「时域、脉冲、转速」3 图，
        // 同一个 `order.track` 结果（5 面板）→ 合并成一个 tab。groupBox15「阶次」。
        { "order.track", "离线分析：阶次追踪", "阶次追踪 · 时域 / 脉冲 / 转速", "阶次", kSingle },

        // FormOfflineOrderVelPlot：tabPage1「阶次-转速谱密度」放 FormsPlot；groupBox15「阶次」。
        //
        // 注意：**这个窗体没有 `this.Text =`**（`FormOfflineOrderVelPlot .Designer.cs` 里
        // 一条都没有，连默认标题都没设），旧系统标题栏显示的是类名。DVA 不能把类名
        // 当标题上屏，这里取主图 tab 名——这是**有意偏离**，不是抄错。
        // 它还有 tabPage3「阶次-转速(定速)谱密」/ tabPage4「阶次-转速(变速)谱密」，
        // 那是另外两个算子的结果（定速/变速阶次谱），不属于 `timefreq.order_rpm` 的
        // 一份 spec，本窗口只复刻主图那一个 tab。
        { "timefreq.order_rpm", "阶次-转速谱密度", "阶次-转速谱密度", "阶次", kSingle },

        // FormOfflineFreVelPlot：tabPage1「频率-速度谱密度」；groupBox15「参数」。
        // 「速度」是旧系统原文（指转速），不是笔误，照抄不改写。
        { "timefreq.freq_rpm", "频率速度谱密度图", "频率-速度谱密度", "参数", kSingle },

        // FormOfflineFreTimePlot：tabPage1「频率-时间谱密度」；groupBox15「参数」（HIDDEN）。
        { "timefreq.freq_time", "频率时间谱密度图", "频率-时间谱密度", nullptr, kSingle },

        // FormOfflineWaterPlot：tabPage1「瀑布图」；groupBox15「参数」。
        { "timefreq.waterfall", "瀑布图", "瀑布图", "参数", kSingle },

        // FormOffineEnvelope：tabPage1「包络谱」单图；右栏只有 uCSA。
        { "spectrum.envelope", "包络谱", "包络谱", nullptr, kSingle },

        // FormOfflinePolarPlot：tabPage1「极坐标」（空壳，图由代码加）；右栏只有 uCSA。
        { "plot.polar", "极坐标图", "极坐标", nullptr, kSingle },

        // FormOfflineAxisTrackPlot：tabPage1「轴心轨迹」；groupBox15「阶次」在旧代码里 HIDDEN。
        { "plot.orbit", "离线分析：轴心轨迹", "轴心轨迹", nullptr, kXY },

        // FormOfflineFeature：tabPage2「特征分析」4 图 / tabPage3「对比分析」6 图；
        // groupBox5「特征分析数据长度」+ groupBox7「对比方式」。
        // **2026-11-12 起这张卡改开 AnalysisCompareDialog**（与源数据「详情」同窗），
        // 本行只保留布局/标签登记，不再驱动窗口形状。见 AnalysisWindowLayout.h。
        { "feature.analysis", "特征分析与对比", "特征分析", "特征分析数据长度", kSingle },

        // FormOfflineEmd：tabPage3「分解时域图」+ tabPage1「分解频域图」→ 同一结果 2 面板；
        // groupBox15「方法参数」。
        { "decomp.emd.all", "经验模态分解", "分解时域图 / 分解频域图", "方法参数", kSingle },

        // FormOfflineEemd：同上。
        { "decomp.eemd.all", "集合经验模态分解", "分解时域图 / 分解频域图", "方法参数", kSingle },

        // FormOfflineVmd：同上（多一个「层数」）。
        { "decomp.vmd.all", "变分模态分解", "分解时域图 / 分解频域图", "方法参数", kSingle },

        // FormOfflineInterative：tabPage1「滤波时域频域图」= pl_1 + pl_2；
        // groupBox15「方法参数」（迭代次数 / 结构元素长度）。
        { "filter.morphology", "迭代数学形态学", "滤波时域频域图", "方法参数", kSingle },

        // FormOffineLTTB：整窗只有一个 tabPage2「取样数据」= groupBox6「原始数据」+
        // groupBox7「LTTB最大三角形三桶降采样」；groupBox11 里是「降采样目标比例」。
        // tab 名照抄「取样数据」——那两个 groupBox 是**页内**两块，不是两个 tab。
        { "display.lttb", "LTTB", "取样数据", "降采样", kSingle },
} };

/// 阶次谱的两个模式。旧窗体 `FormOfflineOrderPlot` 用 `cbb_VelMode` 在
/// 「定转速 → `PlotMethod.jcp`」和「采样转速 → `PlotMethod.jcp_v`」之间切换
/// （`FormOfflineOrderPlot.cs:252-263`），两条曲线来自**两个不同的 MCR 函数**，
/// 因此这里映射到两个算子，而不是给一个算子传两种参数。
constexpr WindowMode kOrderSpectrumModes[]{
    { "定转速", "spectrum.order.fixed" },
    { "采样转速", "spectrum.order.variable" },
};

/// `{基础 op_id, 模式表, 条目数}`。**基础 op_id 必须同时登记在 `kWindowSpecs` 里**
/// ——窗口形状（标题 / tab 名 / 参数组）仍由那一份声明决定，模式只换算子。
struct WindowModeSet
{
    const char *op_id;
    const WindowMode *modes;
    int count;
};

constexpr WindowModeSet kWindowModeSets[]{
    { "spectrum.order.fixed", kOrderSpectrumModes,
      static_cast<int>(sizeof(kOrderSpectrumModes) / sizeof(kOrderSpectrumModes[0])) },
};

/// 参数标签表：`{op_id, 参数名, 中文标签, 单位}`。
/// 为什么不在 `ops/catalog.json` 里加 `label`：目录是**算子契约**（引擎与校验
/// 都读它），中文展示文案属界面层（§5.4「文案集中」）。而且同一个参数名在不同
/// 算子下意思不同（`l` 只在特征分析里是"分段长度"），按 op 分开更准。
///
/// 表里没有的参数回退到目录原名（**不猜**），`tests/p9/offline_flow.cpp` 有一条
/// 断言要求 16 个卡片的**全部**标量参数都有中文标签——漏一个就红。
struct ParamLabel
{
    const char *op_id;
    const char *name;
    const char *label;
    const char *unit;
};

constexpr std::array<ParamLabel, 34> kParamLabels{ {
        // ---- 通用
        { "*", "fs", "采样率", "Hz" },
        { "*", "n", "分析点数", "" },
        // ---- 阶次类
        { "*", "rpm", "转速", "r/min" },
        { "*", "fs_speed", "转速采样率", "Hz" },
        { "*", "o_target", "目标阶次", "阶" },
        { "*", "select_fs", "切面频率", "Hz" },
        // ---- 分解类
        { "*", "imf_index", "模态序号", "" },
        { "*", "k", "模态数", "" },
        { "*", "alpha", "带宽约束", "" },
        { "*", "nstd", "噪声标准差比", "" },
        { "*", "nr", "集合次数", "" },
        { "*", "max_iter", "最大迭代次数", "" },
        // ---- 形态学
        { "*", "se_length", "结构元素长度", "点" },
        { "*", "num_iterations", "迭代次数", "" },
        // ---- 降采样
        { "*", "threshold", "目标点数", "点" },
        // ---- 特征分析
        { "feature.analysis", "l", "分段长度", "点" },
        { "feature.analysis", "feature_id", "特征编号", "1–35" },
        // ---- 显式列出：便于将来按算子分叉时不用改结构
        { "spectrum.bode", "fs", "采样率", "Hz" },
        { "spectrum.bode", "n", "分析点数", "" },
        { "spectrum.envelope", "fs", "采样率", "Hz" },
        { "spectrum.envelope", "n", "分析点数", "" },
        { "spectrum.order.fixed", "rpm", "转速", "r/min" },
        { "order.track", "o_target", "目标阶次", "阶" },
        { "order.track", "fs_speed", "转速采样率", "Hz" },
        { "timefreq.order_rpm", "rpm", "转速", "r/min" },
        { "timefreq.freq_rpm", "rpm", "转速", "r/min" },
        { "timefreq.waterfall", "select_fs", "切面频率", "Hz" },
        { "decomp.vmd.all", "k", "模态数", "" },
        { "decomp.vmd.all", "alpha", "带宽约束", "" },
        { "decomp.eemd.all", "nstd", "噪声标准差比", "" },
        { "decomp.eemd.all", "nr", "集合次数", "" },
        { "decomp.eemd.all", "max_iter", "最大迭代次数", "" },
        { "filter.morphology", "se_length", "结构元素长度", "点" },
        { "filter.morphology", "num_iterations", "迭代次数", "" },
} };

const ParamLabel *lookup(const std::string &op_id, const std::string &name)
{
    // 先找 op 专属，再找 `*` 通配。顺序不能反：通配在前会让专属条目永远命中不到。
    const ParamLabel *fallback = nullptr;
    for (const ParamLabel &p : kParamLabels) {
        if (name != p.name) {
            continue;
        }
        if (op_id == p.op_id) {
            return &p;
        }
        if (fallback == nullptr && std::string(p.op_id) == "*") {
            fallback = &p;
        }
    }
    return fallback;
}

} // namespace

const AnalysisWindowSpec *find_window_spec(const std::string &op_id)
{
    for (const AnalysisWindowSpec &s : kWindowSpecs) {
        if (op_id == s.op_id) {
            return &s;
        }
    }
    return nullptr;
}

const WindowMode *window_modes(const std::string &op_id, int *count)
{
    if (count != nullptr) {
        *count = 0;
    }
    for (const WindowModeSet &set : kWindowModeSets) {
        if (op_id != set.op_id) {
            continue;
        }
        if (count != nullptr) {
            *count = set.count;
        }
        return set.modes;
    }
    return nullptr;
}

const char *param_label(const std::string &op_id, const std::string &name)
{
    const ParamLabel *p = lookup(op_id, name);
    return p != nullptr ? p->label : "";
}

const char *param_unit(const std::string &op_id, const std::string &name)
{
    const ParamLabel *p = lookup(op_id, name);
    return p != nullptr ? p->unit : "";
}

int window_spec_count()
{
    return static_cast<int>(kWindowSpecs.size());
}

} // namespace shell
} // namespace ui
} // namespace dva
