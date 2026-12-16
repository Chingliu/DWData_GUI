// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 源数据页"通道曲线"卡的内容控件（T-UI-021，设计
// `docs/design/SOURCE-DATA-CHANNEL-CURVES-DESIGN.md`）。
//
// ## 为什么它在 `dva::ui` 而不在 `ui::shell`
//
// shell 有机器门禁：`p9_gates --only forbidden` 禁止 `src/ui/shell` 出现任何
// `qwt` include（"图表只经 IPlotHost"），`dva_ui_shell` 也不链 `dva::qwt`
// （GATE-P9-06）。Qwt 的使用全部收在 `dva::ui`（本控件、QwtPlotHost），
// shell 只拿窄 API（`set_snapshot` / `set_theme` / `plot_count`）。
//
// ## 为什么不走 PlotSpec / IPlotHost 契约（设计 D6）
//
// `validate_spec` 的 I-11 强制 `trace.channel_ref`（TestRunId + 输入指纹），
// 而"分析未装配"的预览没有这些事实——要么造数据（违反 D-11）要么改 domain
// 契约。源信号预览不是分析图：它只吃**捕获期已降采样**的显示序列（本头的
// `ChannelCurveSnapshot`），主题走既有的 `apply_theme()`（GATE-P6-06：全仓
// 只有那里把主题落到 Qwt）。`ResultPresenter`（G-4）落地时这里是迁移点。
//
// ## 线程与交互
//
// 只在 GUI 线程使用（页面 500ms 轮询里调用）。v1 无缩放/平移（设计 D8）：
// 滚轮留给 ElaScrollPage 的页面滚动——与旧 WinForms 的 NoMouseWheelPanel 同动机
// （每通道一个子图抢滚轮做缩放，旧版干脆把滚轮禁了）。

#pragma once

#include "dva/ui/PlotTheme.h"

#include <QString>
#include <QWidget>

#include <cstdint>
#include <vector>

class QLabel;
class QVBoxLayout;

namespace dva {
namespace ui {

class PlotHoverReadout;

/// 一个通道的显示序列（捕获期已降采样）。与 app 层的
/// `app::ChannelPreviewChannel`（纯 std，见 `apps/dva/channel_preview_store.h`）
/// 字段一一对应，由 `PipelineView::channel_curves()` 翻译成这一份——
/// 页面与控件只认这份（QString）。
struct ChannelCurveChannel
{
    QString name;
    QString unit; ///< 空串 = 无量纲
    QString axis_note; ///< 非空时随标题上屏（如"非等间隔通道，按点号显示"）
    std::vector<double> x; ///< 秒（uniform_time）或点号（见 axis_note）
    std::vector<double> y; ///< min/max 包络，与 x 一一对应
    std::uint64_t sample_count = 0; ///< 源点数
};

/// 最新解析完成文件的通道曲线快照。generation == 0 = 本会话尚无解析完成文件
/// （快照其它字段无意义——**不是**"空文件"）。
struct ChannelCurveSnapshot
{
    std::uint64_t generation = 0;
    QString display_name;
    int test_item_index = -1;
    std::vector<ChannelCurveChannel> channels;
};

/// 纵向堆叠的 N 张 QwtPlot（每通道一张）。**没有增删通道的交互**：快照里有
/// 几个通道就画几张（T-UI-021 的需求原话："dxd 有几个通道就显示几个通道"，
/// 旧 WinForms 手动输通道号加减的交互整体废弃）。空态是文案，不是假曲线
/// （D-11，`empty_text` 由页面从 `shell::Strings` 传入，本控件不藏文案）。
class ChannelCurvesView final : public QWidget
{
    Q_OBJECT
public:
    explicit ChannelCurvesView(QWidget *parent = nullptr);

    /// 套主题（可重复调用：Ela 主题切换时页面重新填 `ThemeTokens` 再传进来）。
    void set_theme(const PlotTheme &theme);

    /// 整组重建：快照里有 N 个通道就建 N 张子图（设计 §3.5——整组重建消灭
    /// "通道数变了只清一半"这类增量 bug，与旧版 Plot.Clear() 同一哲学）。
    /// generation == 0 或无通道 → 显示 `empty_text` 空态。
    /// 快照被**拷贝**进控件：子图的 raw samples 指向这份拷贝，页面不必保活。
    void set_snapshot(const ChannelCurveSnapshot &snapshot, const QString &empty_text);

    /// 当前子图数量。**只给测试/探针用**（与 `DvaStatCard::valueText` 同一口径）。
    int plot_count() const;

private:
    /// 清掉全部子图。先 `hide()` 再 `deleteLater()`：DeferredDelete 在事件循环
    /// 才生效，中间隔着的 paint 事件会碰到指向旧快照数组的悬垂指针——隐藏后
    /// 不再 paint，这条竞态就被关掉了。
    void clear_plots();

    QVBoxLayout *stack_ = nullptr;
    QLabel *hint_ = nullptr;
    PlotTheme theme_ = PlotTheme::light();
    ChannelCurveSnapshot data_; ///< 子图的 raw samples 指向这里
    /// 每张子图一份悬浮读数（旧 `UcChannel` 的 `formsPlot1_MouseMove` 等价物）。
    /// 父对象是那张 `QwtPlot`，随子图一起销毁；这里只做主题联动。
    std::vector<PlotHoverReadout *> readouts_;
    int plot_count_ = 0;
};

} // namespace ui
} // namespace dva
