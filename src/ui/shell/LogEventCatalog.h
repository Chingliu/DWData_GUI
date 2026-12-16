// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 日志事件目录（`ops/log-events.json`）的只读视图，给「日志记录」页的事件下拉
// 提供候选（LOG-VIEWER-REDESIGN.md §6）。
//
// 为什么读目录而不是只靠扫描：`task`/`module`/`span_id` 是运行时 ID，从数据里扫
// 得到；但 `event` 是**已登记的稳定标识**，目录里有 98 条，其中很多在当前日志里
// 一次都没出现过——用户仍然要能选到它们（"我要看 file.open.fail，但它昨天没发生"）。
//
// 读失败**不阻塞页面**：退化到"只有扫描发现的未登记事件"，并在下拉顶部给出原因。

#pragma once

#include <QMap>
#include <QString>
#include <QStringList>

namespace dva {
namespace ui {
namespace shell {

struct LogEventEntry
{
    QString event;
    QString category;
    QString channel;
};

class LogEventCatalog
{
public:
    /// `path` 为空时按 `ops/log-events.json` → 可执行文件同级的 `ops/` 顺序找。
    /// 找不到或解析失败都**不报错退出**，只是 `entries()` 为空、`error()` 有值。
    static LogEventCatalog load(const QString &path = QString());

    bool ok() const { return error_.isEmpty(); }
    QString error() const { return error_; }

    /// 全部事件（按 event 字典序）。
    const QList<LogEventEntry> &entries() const { return entries_; }

    /// 某个分类下的事件；`category` 为空时返回全部。
    QStringList events_for(const QString &category) const;

    /// event → category（用于"选了事件自动补分类"，§6 级联）。
    QString category_of(const QString &event) const;

private:
    QList<LogEventEntry> entries_;
    QMap<QString, QString> category_by_event_;
    QString error_;
};

} // namespace shell
} // namespace ui
} // namespace dva
