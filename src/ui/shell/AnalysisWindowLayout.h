// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 离线分析窗口的**布局对照表**（WinForms → Qt/ElaWidgetTools）
//
// ## 这张表是什么
//
// 旧系统 `DWDataReaderE/Net.ProjectPcNh/WinUI/` 下 18 个 `FormOffline*` /
// `FormOffine*` 窗体，除主窗体外**共用同一套骨架**（逐个 Designer.cs 核过）：
//
//   groupBox1 试验信息      Dock=Top    → groupBox5 取样信息(Dock=Left) + groupBox3 时间信息(Fill)
//   statusStrip1 状态栏     Dock=Bottom → 当前文件 / 解读时间 / 分析时间
//   groupBox2 主体          Dock=Fill
//     ├─ pl_Left  Panel     Dock=Left   → groupBox4 通道选择 + listB_Channels
//     ├─ tabControl1        Dock=Fill   → 各窗体的图 tab + 取样数据 tab
//     └─ groupBox11 信号处理 Dock=Right  → uCSA(UCSourceArea) + 算子参数组
//
// 所以**窗口形状不按算子写 16 份代码**，只在这张表里声明三处差异：
//   1. 窗口标题（= WinForms 的 `Form.Text`）；
//   2. 主图 tab 名（= WinForms 的 `TabPage.Text`）；
//   3. 右栏算子参数组的标题（= WinForms 的 `groupBox15.Text`），以及参数标签。
//
// ## 与 WinForms 的**有意偏离**（写在这里，不藏）
//
// * WinForms 把同一个算子的图拆成多个 tab（如阶次追踪的「阶次追踪」+「时域、脉冲、
//   转速」、EMD 的「分解时域图」+「分解频域图」）。DVA 的一个 `PlotSpec` 就带
//   N 个面板（`panels[]`），`IPlotHost` 一次画完。硬拆成两个 tab 需要把同一个
//   spec 分给两个宿主——契约不支持，也不该支持（同一份结果画两次）。
//   因此这些窗口合并成一个 tab，tab 名如实列出各面板内容。
// * WinForms 各窗体在 `Load` 里把参数控件预填成**演示常量**（`CurrentVel = 1797`、
//   `CurrentOrder = 5.4`、`CurrentMode = 4`、`FeatureDataLength = 500` …）。
//   DVA 只预填两类值：**文件事实**（`fs` / 转速通道均值 / 转速采样率）与旧窗真实
//   参与首算、且用户看得见可改的参数初值（见 `DvaPreviewDialog.cpp` 的
//   `kLegacyParamSeeds`）。目录把多数参数声明为「必填且无 default」，不预填就进不了
//   首次计算，窗口会一直停在「正在分析…」。会算错轴的旧常量（`fs_speed=100000`、
//   `rpm=1797`）不照抄；用户改完回车即算（等价旧系统 `nud_*.ValueChanged`）。
//   目录给了 `default` 的（如 `n`）照目录填。`catalog.json` 本身不因初值而改。
// * WinForms 的「取样数据」页画的是真实源信号。**2026-11-12 起 DVA 也画**：
//   `IOfflineWorkflow::source_series()`（T-UI-022 给「数据分析与对比」窗口加的
//   显示端口）本来就覆盖整通道源波形，`DvaPreviewDialog` 的第二页复用同一个
//   `CurvePanelGrid`（1×1）画 min/max 包络；与 `run()` 相互独立，分析失败照样有
//   真实源数据，工作流拿不到序列时才显示带原因的空态，不画示意曲线。
//   唯一改名：`display.lttb` 的主图 tab 本身就叫「取样数据」，
//   第二页改叫「原始数据（源信号）」，避免两个 tab 同名。
//
// ## 2026-11-12 起的例外：`feature.analysis`
//
// 「特征分析与对比」卡不再由本表驱动 `DvaPreviewDialog`，改开
// `AnalysisCompareDialog`——也就是源数据页「最近文件·详情」按钮打开的那扇窗。
// 旧 `FormOfflineFeature` 本来就有 3 个 tab（特征分析 4 图 / 对比分析 6 图 /
// 取样数据），而 16 窗骨架只复刻了第一页；`AnalysisCompareDialog` 三页齐全且
// 已接上 `source_series`。本表保留该行是为了布局/参数中文标签的登记完备性，
// **不再决定这张卡的窗口形状**（判据见 `tests/p9/offline_flow.cpp` A18）。

#pragma once

#include <string>

namespace dva {
namespace ui {
namespace shell {

/// 窗口的输入形态。目录只声明参数名（x/y 两个 f64_vec），"要几路通道、
/// 必须正交、同一 run"这些约束机器读不到，所以登记在界面层的声明表里——
/// 仍然是一张表驱动全部 16 个窗口，不为某个算子写窗口类。
enum class WindowInputPolicy
{
    kSingle,       ///< 当前选中通道一路（默认）
    kOrthogonalXY, ///< 同一 run 内水平 X + 垂直 Y 两路（轴心轨迹）
};

/// 一个分析窗口的声明（只装"形状"，不装数据）。
struct AnalysisWindowSpec
{
    const char *op_id;
    /// 窗口标题（= WinForms `Form.Text`）。
    const char *window_title;
    /// 主图 tab 名（= WinForms 承载图的 `TabPage.Text`；合并了多个 tab 的窗口
    /// 在这里用 " / " 连起来，如实说明一个 tab 里画了哪几段）。
    const char *plot_tab;
    /// 右栏算子参数组的标题（= WinForms `groupBox15.Text`）；`nullptr` = 该算子
    /// 没有可填参数（如极坐标、轴心轨迹）。
    const char *param_group;
    /// 输入形态。`kOrthogonalXY` 的窗口额外显示「通道配对」组并走双通道提交。
    WindowInputPolicy input_policy = WindowInputPolicy::kSingle;
};

/// 按 op_id 找声明。**表里没有的算子返回 `nullptr`**——调用方必须回退到
/// 通用窗口，不能假设"没登记就等于伯德图"。
const AnalysisWindowSpec *find_window_spec(const std::string &op_id);

/// 窗口的"模式"选项。
///
/// 一个窗口对应两个算子时用它。目前只有阶次谱：旧窗体 `FormOfflineOrderPlot`
/// 的 `cbb_VelMode`（「定转速 / 采样转速」）换的是**调哪个 MCR 函数**
/// （`jcp` / `jcp_v`），不是同一个函数的两个参数——所以模式只能落在 `op_id`
/// 上，不能当参数塞进目录（目录是算子契约，一个 op 不能有两个 impl）。
struct WindowMode
{
    /// 上屏文案，逐字取自 `FormOfflineOrderPlot.Designer.cs:374-376` 的 Item。
    const char *label;
    /// 选中后实际跑的算子。
    const char *op_id;
};

/// 按**基础** `op_id` 查该窗口的模式表（阶次谱传 `spectrum.order.fixed`）。
///
/// 没有模式时返回 `nullptr` 且 `*count = 0`（`count` 可为 `nullptr`）。
/// **不按模式算子反查**：调用方（窗口）自己记着"我是从哪张卡进来的"，
/// 让本函数同时接受 `spectrum.order.variable` 会让"哪个 op 是窗口基础"
/// 变成需要猜的事。
const WindowMode *window_modes(const std::string &op_id, int *count);

/// 参数的中文标签（如 `rpm` → "转速"）。表里没有时返回空串，
/// 由调用方回退到目录里的原始参数名（**不猜**）。
const char *param_label(const std::string &op_id, const std::string &name);

/// 参数单位（`rpm` → "r/min"）。没有单位返回空串。
const char *param_unit(const std::string &op_id, const std::string &name);

/// 表里登记了几个算子（测试断言用：应等于方法卡数量 16）。
int window_spec_count();

} // namespace shell
} // namespace ui
} // namespace dva
