// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 日志表格模型实现。

#include "LogTableModel.h"

#include "DvaStatusPalette.h"
#include "ElaTheme.h"

#include <QDateTime>

namespace dva {
namespace ui {
namespace shell {
namespace {

/// worker 的 8 个字段标签。表头只取其中 6 个；详情抽屉用全部 8 个。
const char *const kFieldHeaders[LogTableModel::kFieldCount] = {
    "时间（本地）", "级别", "通道", "分类", "任务", "模块", "事件", "消息"
};

/// 2026-11-09 版面：表格去掉「任务」「模块」两列，事件与消息前移。
/// **不改** worker 协议，详情抽屉照样能列出这两个字段。
const int kColumnFields[LogTableModel::kColumnCount] = {
    LogTableModel::kFieldTime,    LogTableModel::kFieldLevel,
    LogTableModel::kFieldChannel, LogTableModel::kFieldCategory,
    LogTableModel::kFieldEvent,   LogTableModel::kFieldMessage,
};

/// 表格里的时间列：显示**本地时间且带日期**。
///
/// 旧实现是 `ts.section('T',1,1)`，只留 `HH:mm:ss.SSS`——跨天的日志分不出先后，
/// 而用户填过滤条件时填的是完整时刻（判据 A11 就是拦这个）。原始 UTC 串在
/// 详情抽屉里给，不丢。
QString format_local_time(const QString &utc_iso)
{
    const QDateTime utc = QDateTime::fromString(utc_iso, Qt::ISODateWithMs);
    if (!utc.isValid()) {
        return utc_iso; // 解析不了就原样给，不要造一个假时间出来
    }
    return utc.toLocalTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz"));
}

} // namespace

LogTableModel::LogTableModel(QObject *parent) : QAbstractTableModel(parent) { }

int LogTableModel::field_for_column(int column)
{
    return (column >= 0 && column < kColumnCount) ? kColumnFields[column] : -1;
}

QString LogTableModel::field_label(int field)
{
    return (field >= 0 && field < kFieldCount) ? QString::fromUtf8(kFieldHeaders[field])
                                               : QString();
}

int LogTableModel::rowCount(const QModelIndex &parent) const
{
    if (parent.isValid()) {
        return 0;
    }
    return rows_.size();
}

int LogTableModel::columnCount(const QModelIndex &parent) const
{
    if (parent.isValid()) {
        return 0;
    }
    return kColumnCount;
}

const LogRow *LogTableModel::row_at(int row) const
{
    if (row < 0 || row >= rows_.size()) {
        return nullptr;
    }
    return &rows_[row];
}

void LogTableModel::set_rows(const QStringList &rows, int begin, int end)
{
    beginResetModel();
    rows_.clear();
    const int clamped_begin = qMax(0, begin);
    const int clamped_end = qMin(end, rows.size());
    rows_.reserve(qMax(0, clamped_end - clamped_begin));
    for (int i = clamped_begin; i < clamped_end; ++i) {
        const QStringList parts = rows[i].split(QChar(0x1f));
        LogRow row;
        row.parse_error = parts.size() > 1 && parts[1] == QStringLiteral("parse_error");
        // 损坏行已经是 8 个字段（时间列是 "—"），只补空位、不重排。
        // 这里补的是 **worker 字段数**，不是表格列数——表格少两列只是少显示。
        row.cells = parts;
        while (row.cells.size() < kFieldCount) {
            row.cells.append(QString());
        }
        if (row.parse_error) {
            // 原始行只对损坏行有意义（正常行的原文就是它自己的字段）。
            row.raw_line = parts.value(kFieldMessage);
        } else {
            // 时间列：UTC 原文 → 本地时间且**带日期**（判据 A11）。
            row.cells[kFieldTime] = format_local_time(parts.value(kFieldTime));
        }
        rows_.push_back(row);
    }
    endResetModel();
}

QVariant LogTableModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid()) {
        return QVariant();
    }
    const int field = field_for_column(index.column());
    if (field < 0) {
        return QVariant();
    }
    // 2026-11-09：除「消息」外所有列居中（表头同样，见 headerData）。
    // 长消息居中会左右来回晃，保持左对齐。
    if (role == Qt::TextAlignmentRole) {
        return field == kFieldMessage ? QVariant(int(Qt::AlignLeft | Qt::AlignVCenter))
                                      : QVariant(int(Qt::AlignCenter));
    }
    if (index.row() < 0 || index.row() >= rows_.size()) {
        return QVariant();
    }
    const LogRow &row = rows_[index.row()];
    if (role == Qt::DisplayRole) {
        return row.cells.value(field);
    }
    if (role == Qt::ForegroundRole && field == kFieldLevel) {
        const bool dark = eTheme->getThemeMode() == ElaThemeType::Dark;
        const QString level = row.cells.value(kFieldLevel);
        if (row.parse_error || level == QStringLiteral("错误") || level == QStringLiteral("致命")) {
            return status_colors(StatusKind::kDanger, dark).fg;
        }
        if (level == QStringLiteral("警告")) {
            return status_colors(StatusKind::kWarning, dark).fg;
        }
    }
    if (role == Qt::ToolTipRole && field == kFieldMessage) {
        return row.cells.value(field);
    }
    return QVariant();
}

QVariant LogTableModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (orientation != Qt::Horizontal) {
        return QVariant();
    }
    const int field = field_for_column(section);
    if (field < 0) {
        return QVariant();
    }
    if (role == Qt::DisplayRole) {
        return QString::fromUtf8(kFieldHeaders[field]);
    }
    // QHeaderView 会读这个 role（qheaderview.cpp:2873）。
    if (role == Qt::TextAlignmentRole) {
        return field == kFieldMessage ? QVariant(int(Qt::AlignLeft | Qt::AlignVCenter))
                                      : QVariant(int(Qt::AlignCenter));
    }
    return QVariant();
}

} // namespace shell
} // namespace ui
} // namespace dva
