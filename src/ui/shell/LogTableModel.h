// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 「日志记录」页的表格模型（LOG-VIEWER-REDESIGN §5.3 / S5）。
//
// 为什么不再用 `QTableWidget`：旧实现每次翻页都重新 `new` 1000 个
// `QTableWidgetItem`，而 model/view 只需一次 `beginResetModel` + 换掉行数据。
// 分页仍在 UI 侧切片，**不改** worker 返回全量字符串行的协议（§7.3 冻结项）。

#pragma once

#include <QAbstractTableModel>
#include <QStringList>
#include <QVector>

#include <QColor>

namespace dva {
namespace ui {
namespace shell {

/// 一行日志在表格里的形状。worker 仍然只吐 `\x1f` 分隔的字符串行，解析与分列
/// 在这里完成——后台线程不搬运 Qt 模型。
struct LogRow
{
    QStringList cells; ///< 按列顺序的显示文本
    bool parse_error = false;
    QString raw_line; ///< parse_error 时用于详情与复制
};

class LogTableModel final : public QAbstractTableModel
{
    Q_OBJECT
public:
    explicit LogTableModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    int columnCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QVariant headerData(int section, Qt::Orientation orientation,
                        int role = Qt::DisplayRole) const override;

    /// 整体替换当前页（分页切片由调用方做）。`rows` 是 worker 的原始字符串行。
    void set_rows(const QStringList &rows, int begin, int end);
    /// 定位到当前页内第 `row` 行对应的**全局**下标（选中详情用）。
    const LogRow *row_at(int row) const;

    /// worker 行的字段下标（§7.3 冻结协议：8 个 `\x1f` 分隔字段）。
    /// 表格只显示其中 6 个；详情抽屉仍按这 8 个字段列原文，所以不能改 worker。
    static constexpr int kFieldTime = 0;
    static constexpr int kFieldLevel = 1;
    static constexpr int kFieldChannel = 2;
    static constexpr int kFieldCategory = 3;
    static constexpr int kFieldTask = 4;
    static constexpr int kFieldModule = 5;
    static constexpr int kFieldEvent = 6;
    static constexpr int kFieldMessage = 7;
    static constexpr int kFieldCount = 8;

    /// 表格列下标（2026-11-09 起去掉「任务」「模块」两列）。
    /// 判据 A11 断言"时间列含日期"，用例按列号取，不按位置数。
    static constexpr int kColumnTime = 0;
    static constexpr int kColumnLevel = 1;
    static constexpr int kColumnChannel = 2;
    static constexpr int kColumnCategory = 3;
    static constexpr int kColumnEvent = 4;
    static constexpr int kColumnMessage = 5;
    static constexpr int kColumnCount = 6;

    /// 表格列 → worker 字段下标；越界返回 -1。
    static int field_for_column(int column);
    /// worker 字段的中文标签（详情抽屉用；表头只是它的子集）。越界返回空串。
    static QString field_label(int field);

private:
    QVector<LogRow> rows_;
};

} // namespace shell
} // namespace ui
} // namespace dva
