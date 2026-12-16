// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果记录页（S3b）：把 `IResultCatalog` 的索引显示出来，并提供**显式重建**。
//
// ## 过滤条（P7-A4 / DEV-035）
//
// 设计 §8.3 的七维过滤现在有了落地条件：P7 的结果库里有项目/文件/批次/方法/通道/
// 时间/状态七列。**但页面不假设后端一定能过滤**——`IResultCatalog::filter_options()`
// 为空时（旧的 `.dvres` 目录实现就是这样）整条过滤条禁用并给出说明。
//
// 这条纪律来自这一页自己的历史：v1 曾经只给"全部 + 重建"，理由正是"`.dvres` 里
// 没有这三列，硬做下拉会让人以为另外五维也能筛"。现在能筛了，但**不能变成
// "有控件、返回全集"**——那只是把同一个假象换了个方向。

#pragma once

#include "DvaPageBase.h"
#include "ResultView.h"

#include <QString>

#include <string>
#include <vector>

class QLabel;
class QStandardItemModel;
// 全局作用域声明：写进 `namespace dva::ui::shell` 里会变成另一个类型
// （`dva::ui::shell::QComboBox`），编译期报"使用了未定义类型"。
class QComboBox;
class QLineEdit;
class QPushButton;
class QTableView;

namespace dva {
namespace ui {
namespace shell {

class DvaDateTimeField;
class DvaStatCard;
class DvaTag;
class DvaCard;

class ResultsPage final : public DvaPageBase
{
    Q_OBJECT
public:
    explicit ResultsPage(ShellContext &ctx, QWidget *parent = nullptr);

    /// 重建索引 + 刷新（构造函数与"重建索引"按钮共用同一条路径）。
    void rebuild_and_refresh();
    void refresh();

    // ---- 测试断言用 ----
    int row_count() const;
    QString stat_count_text() const;
    QString stat_bad_text() const;
    /// 空态/失败提示的当前文字（0 行或未配置时才有内容）。
    QString hint_text() const;
    /// 表格单元格文本（行/列越界返回空串）。
    QString cell_text(int row, int column) const;
    /// 列宽（测试用：断言"项目/文件列够宽、不会被挤成一条"）。
    int column_width(int column) const;
    /// 表格横向滚动条的最大值（测试用：0 = 内容宽度装得下，不需要横向拖）。
    int horizontal_scroll_max() const;
    /// 页面内容是否装得进视口宽度（测试用）。
    ///
    /// `ElaScrollPage` 把横向滚动条关掉了——内容比视口宽时不是"可以滚"，
    /// 而是右侧被直接裁掉。所以判据只能是"容器宽度 ≤ 视口宽度"。
    bool content_fits_width() const;

    /// 过滤条是否可用（后端支持过滤时才可用）。
    bool filter_enabled() const;
    /// 当前过滤视图（测试用来断言"控件 → 视图"的映射）。
    ResultFilterView current_filter() const;
    /// 按下"应用"（与用户点按钮同一条路径）。
    void apply_filter();

private:
    void build_filter_bar(DvaCard *host);
    /// 下拉候选从后端取（数据变了就重建，但保留当前选中）。
    void populate_filter_options();

    DvaStatCard *stat_count_ = nullptr;
    DvaStatCard *stat_bad_ = nullptr;
    DvaTag *dir_tag_ = nullptr;
    QStandardItemModel *model_ = nullptr;
    QTableView *table_ = nullptr;
    QLabel *hint_ = nullptr;
    std::vector<ResultRow> rows_;
    std::string last_signature_;

    // 七维控件（对象名固定，测试按名字找；改名等于改契约）
    QComboBox *f_item_ = nullptr;
    QComboBox *f_file_ = nullptr;
    QLineEdit *f_batch_ = nullptr;
    QComboBox *f_op_ = nullptr;
    QComboBox *f_channel_ = nullptr;
    DvaDateTimeField *f_from_ = nullptr;
    DvaDateTimeField *f_to_ = nullptr;
    QComboBox *f_compute_ = nullptr;
    QComboBox *f_save_ = nullptr;
    QComboBox *f_quality_ = nullptr;
    QPushButton *f_apply_ = nullptr;
};

} // namespace shell
} // namespace ui
} // namespace dva
