// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 日志事件目录的 Qt 包装。**读文件与解析都在 platform**
// （`dva::log::load_event_catalog`，见 `include/dva/platform/LogEventCatalog.h`）：
// `ui.may_include` 不含 `json`，界面层自己解析 JSON 会被 `arch_check` 的 C-05
// 判红——更重要的是"沿可执行文件目录找 ops/"是部署策略，不该由每个 UI 各猜一套。

#include "LogEventCatalog.h"

#include "dva/platform/LogEventCatalog.h"

namespace dva {
namespace ui {
namespace shell {

LogEventCatalog LogEventCatalog::load(const QString &path)
{
    const dva::log::EventCatalog data =
            dva::log::load_event_catalog(path.isEmpty() ? std::string() : path.toStdString());

    LogEventCatalog catalog;
    catalog.error_ = QString::fromStdString(data.error);
    catalog.entries_.reserve(static_cast<int>(data.entries.size()));
    for (const dva::log::EventEntry &e : data.entries) {
        LogEventEntry entry;
        entry.event = QString::fromStdString(e.event);
        entry.category = QString::fromStdString(e.category);
        entry.channel = QString::fromStdString(e.channel);
        catalog.category_by_event_.insert(entry.event, entry.category);
        catalog.entries_.append(entry);
    }
    return catalog;
}

QStringList LogEventCatalog::events_for(const QString &category) const
{
    QStringList out;
    for (const LogEventEntry &e : entries_) {
        if (category.isEmpty() || e.category == category) {
            out << e.event;
        }
    }
    return out;
}

QString LogEventCatalog::category_of(const QString &event) const
{
    return category_by_event_.value(event);
}

} // namespace shell
} // namespace ui
} // namespace dva
