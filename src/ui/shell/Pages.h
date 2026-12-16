// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// S1 的三个页面（设计 §16：只 3 页——源数据 / 在线 / 工作区最小版）。
//
// **为什么三页先放一个文件**：S1 的它们各自只有一个页头 + 一两张卡（工作区是占位），
// 加起来不到 200 行；拆成三对 `*Page.h/.cpp` 只会让"每页做了什么"更难看清。
// S2/S3 它们各自长大后，按 §2.2 的模块清单拆开——那时拆是机械动作，现在拆是噪音。
//
// **三页都不许造假数据**（D-11）：所有数字来自 `ShellContext` 的查询，查不到就 `—`；
// 端口未装配时显示"未装配"文案，而不是列一行假文件。

#pragma once

#include "DvaPageBase.h"

#include <cstdint>
#include <string>
#include <vector>

#include "BatchView.h"
#include "DvaWidgets.h"

#include "dva/ui/PlotTheme.h"

// 前向声明必须在**全局命名空间**：写在 `dva::ui::shell` 里会声明成
// `dva::ui::shell::QStandardItemModel`，与 Qt 的类型不是同一个，症状是一串
// "无法从 X* 转换为 X*"（两边名字一样，编译器说的却是两个类型）。
class QStandardItemModel;
class QAbstractItemView;
class QLabel;
class QPushButton;
class ElaComboBox;
class ElaTableView;

namespace dva {
namespace ui {
class ChannelCurvesView;
}
} // namespace dva

namespace dva {
namespace ui {
namespace shell {
class AnalysisCompareDialog;
}
} // namespace ui
} // namespace dva

namespace dva {
namespace ui {
namespace shell {

/// 源数据页：统计卡 ×4 + 通道曲线（T-UI-021）+ 最近文件。流水线健康卡**隐藏**
/// （保留代码，`health_card_->setVisible(false)`，恢复 = 删一行；偏离原型基线
/// 登记：P9 详细设计 §4.9）。
///
/// 数据来源：`ShellContext::pipeline()`（`IPipeline`）。**没有流水线时**页面
/// 走"服务未装配"态，统计卡显示 `—` 而不是 0（D-11/D-14）。
class SourceDataPage final : public DvaPageBase
{
    Q_OBJECT
public:
    explicit SourceDataPage(ShellContext &ctx, QWidget *parent = nullptr);

    /// 拉一次快照并重填统计卡/健康行/表格。由 500 ms 定时器驱动（§7.4 节流）。
    void refresh();

    // ---- 测试断言用（页面不需要读回自己）----
    /// 通道曲线卡当前的子图数量（`ui::ChannelCurvesView::plot_count` 的透传）。
    int curve_plot_count() const;
    /// 健康卡是否可见。恒 false（T-UI-021 隐藏）——这条断言防的是"布局重构
    /// 时把隐藏丢了"（那会同时退回原型的空间占用）。
    bool health_card_visible() const;

private:
    void refresh_table(const PipelineStatus &st);
    void on_toggle_monitor();
    /// 把下拉当前项交给流水线冻结为项目快照（Running/暂停时会被拒绝并回弹）。
    void apply_selected_test_item();
    /// 打开（或复用）"数据分析与对比"窗口。`row` 只用 path/display_name/test_item_index。
    void open_compare(const application::FileRow &row);

    DvaStatCard *stat_discovered_ = nullptr;
    DvaStatCard *stat_parsed_ = nullptr;
    DvaStatCard *stat_queued_ = nullptr;
    DvaStatCard *stat_attention_ = nullptr;
    DvaTag *catalog_tag_ = nullptr;
    DvaTag *engine_tag_ = nullptr;
    DvaTag *pipeline_tag_ = nullptr;
    DvaTag *queue_tag_ = nullptr;
    /// 在线批量分析的状态（S2）：装配了吗、建了几批、在库几个数据集。
    DvaTag *analysis_tag_ = nullptr;
    /// 流水线健康卡（T-UI-021 起隐藏）。构造函数局部变量拿不到指针就没法隐藏，
    /// 所以提升为成员——但**不删**：恢复它 = 删掉 setVisible(false) 那一行。
    DvaCard *health_card_ = nullptr;
    /// 通道曲线卡（T-UI-021）：占健康卡空出的位置。
    DvaCard *curves_card_ = nullptr;
    DvaTag *curves_tag_ = nullptr;
    dva::ui::ChannelCurvesView *curves_view_ = nullptr;
    /// 未装配态只刷一次的哨兵（空态文案反复 setText 无害，但 rebuild 会清堆叠）。
    bool curves_not_assembled_shown_ = false;
    /// "数据分析与对比"窗口（T-UI-022）：最近文件行"详情"按钮的落点。
    /// 复用（同 OfflinePage::dialog_ 的纪律），随页面析构。
    AnalysisCompareDialog *compare_dialog_ = nullptr;
    /// 正在打开详情窗口。解析 + 计算是同步的（设计 §8.4），期间再点一次"详情"
    /// 会在第一次返回后**再排一次离线导入**——2026-11-09 现场的两条"待解析"行
    /// 就是这么来的（`offline_import_batches` 8/9 只隔 156 s，同一文件同一项目）。
    bool opening_compare_ = false;
    QPushButton *toggle_btn_ = nullptr;
    ElaComboBox *test_item_combo_ = nullptr; ///< 试验项目下拉（设计 D-1）
    /// 采集未装配时的**原因标签**（挨着下拉放）。未装配把下拉/按钮一起禁用是
    /// 诚实的（D-14 第二态），但"灰得没理由"就是缺陷——用户会以为程序坏了。
    DvaTag *assembly_tag_ = nullptr;
    QStandardItemModel *model_ = nullptr;
    /// 最近文件表的视图（"在线分析"列要往单元格里放"详情"按钮）。
    /// `QStandardItemModel` 只装文本，控件必须走 `setCellWidget`。
    ElaTableView *files_table_ = nullptr;
    /// 最近文件表的**范围标签**（"今日 00:00 起" / "仅本次运行"）。
    /// 提升为成员是因为它会变：持久域可用与否由每次查询的 `page.scope` 决定，
    /// 在构造时写死就是撒谎（重启后表里只有本次运行的行，标签却写着"今日"）。
    DvaTag *files_scope_tag_ = nullptr;
    /// 上一次刷新用的行签名：**内容没变就不重填模型**（重填会丢选中与滚动位置）。
    std::string last_signature_;
    /// 上一次看到的通道曲线代数：**变了才拉快照**（500ms 轮询不拷贝向量）。
    std::uint64_t last_curves_generation_ = 0;
};

/// 在线分析页：批次表（`planned/accepted/succeeded/failed/rejected/skipped`）
/// + 失败明细 + "打开工作区"。
///
/// **显示批次，不显示任务**：一个文件 = 有效通道 × 项目特征子集（真实样本 60 项），
/// 铺 60 行任务只会让人看不出"这个文件算完没有"（`BatchView.h` 的头注释）。
class OnlineAnalysisPage final : public DvaPageBase
{
    Q_OBJECT
public:
    explicit OnlineAnalysisPage(ShellContext &ctx, QWidget *parent = nullptr);
    void refresh();

    // ---- 测试断言用（页面不需要读回自己）----
    int batch_row_count() const;
    QString stat_running_text() const;
    QString stat_features_text() const;
    /// 选中第 `row` 行后，失败明细区显示的文字。返回空表示越界。
    QString failure_detail_of(int row);
    /// 选中第 `row` 行（用户点击走 selectionModel；这条给用例走同一条路径）。
    void select_row(int row);
    /// 当前选中行（-1 = 没有）。用来断言"内容没变时刷新不丢选中"。
    int current_row() const;

signals:
    /// 用户点"打开工作区"。**只回传意图**，跳转由 `DvaMainWindow` 做。
    void open_workbench_requested();

private:
    void refresh_table(const std::vector<BatchRow> &rows);
    void show_failure_detail(int row);

    DvaStatCard *stat_running_ = nullptr;
    DvaStatCard *stat_features_ = nullptr;
    DvaTag *batch_source_tag_ = nullptr;
    QStandardItemModel *model_ = nullptr;
    QAbstractItemView *table_ = nullptr;
    QLabel *failure_detail_ = nullptr;
    /// 上一次刷新用的行签名（内容没变就不重填模型，否则选中行会丢）。
    std::string last_signature_;
    /// 当前快照（失败明细按行号取）。
    std::vector<BatchRow> rows_;
    /// 当前选中行（-1 = 没有）。刷新后按它恢复选中。
    int selected_row_ = -1;
};

/// 分析工作区：三栏骨架 + 区间输入 + 四图占位（非滚动，§4.5 的例外）。
class WorkbenchPage final : public QWidget
{
    Q_OBJECT
public:
    explicit WorkbenchPage(ShellContext &ctx, QWidget *parent = nullptr);

signals:
    void back_requested();

private:
    ShellContext &ctx_;
};

} // namespace shell
} // namespace ui
} // namespace dva
