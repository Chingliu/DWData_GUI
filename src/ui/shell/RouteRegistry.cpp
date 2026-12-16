// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 路由表的唯一实例（设计 §4.3 纪律 1：路由键是字符串常量，集中在这里）。

#include "RouteRegistry.h"

#include "OfflinePage.h"
#include "ResultsPage.h"
#include "SettingsPage.h"
#include "LogViewerPage.h"
#include "Pages.h"
#include "Strings.h"

#include <QString>

namespace dva {
namespace ui {
namespace shell {
namespace {

const RouteSpec kRoutes[] = {
    { Route::kSourceData, "source", str::kNavSourceData, ElaIconType::Database, true,
      [](ShellContext &ctx) -> QWidget * { return new SourceDataPage(ctx); } },
    // T-UI-022：在线分析**不进导航**（进入口在源数据页"最近文件"行的"详情"按钮，
    // 窗口 = AnalysisCompareDialog）。路由与页面保留（批次信息归 ResultPresenter
    // 窗口一起定）。偏离登记：P9 详细设计 §4.9 D-18 / DEVIATIONS DEV-047。
    { Route::kOnlineAnalysis, "online", str::kNavOnline, ElaIconType::ChartLine, false,
      [](ShellContext &ctx) -> QWidget * { return new OnlineAnalysisPage(ctx); } },
    { Route::kOfflineAnalysis, "offline", str::kNavOffline, ElaIconType::FolderOpen, true,
      [](ShellContext &ctx) -> QWidget * { return new OfflinePage(ctx); } },
    { Route::kResults, "results", str::kNavResults, ElaIconType::ListCheck, true,
      [](ShellContext &ctx) -> QWidget * { return new ResultsPage(ctx); } },
    // 工作区：**不进导航**（§4.2）。它走 `addCentralWidget`，索引从 1 开始。
    { Route::kWorkbench, "workbench", str::kNavWorkbench, ElaIconType::ChartColumn, false,
      [](ShellContext &ctx) -> QWidget * { return new WorkbenchPage(ctx); } },
    { Route::kSettings, "settings", str::kNavSettings, ElaIconType::GearComplex, true,
      [](ShellContext &ctx) -> QWidget * { return new SettingsPage(ctx); } },
    // 日志记录（LOG-DESIGN §7）：放在系统设置相邻。
    { Route::kLogViewer, "logs", str::kNavLogViewer, ElaIconType::SquarePollVertical, true,
      [](ShellContext &ctx) -> QWidget * { return new LogViewerPage(ctx); } },
};

static_assert(sizeof(kRoutes) / sizeof(kRoutes[0]) == static_cast<std::size_t>(Route::kCount),
              "Route 枚举与路由表长度必须一致——少一条就是某个页面永远建不出来");

} // namespace

const RouteSpec *route_table()
{
    return kRoutes;
}

const RouteSpec &route_spec(Route route)
{
    const auto index = static_cast<std::size_t>(route);
    // 越界即编程错误：这里不返回"默认路由"，那会让拼错的 Route 静默变成源数据页。
    return kRoutes[index < static_cast<std::size_t>(Route::kCount) ? index : 0];
}

Route route_of(const QString &key)
{
    for (const RouteSpec &spec : kRoutes) {
        if (key == QLatin1String(spec.key)) {
            return spec.route;
        }
    }
    return Route::kCount;
}

void RouteRegistry::bind_ela_key(Route route, const QString &ela_key)
{
    keys_[static_cast<std::size_t>(route)] = ela_key;
}

QString RouteRegistry::ela_key(Route route) const
{
    return keys_[static_cast<std::size_t>(route)];
}

bool RouteRegistry::has_ela_key(Route route) const
{
    return !keys_[static_cast<std::size_t>(route)].isEmpty();
}

int RouteRegistry::bound_count() const
{
    int n = 0;
    for (const QString &k : keys_) {
        if (!k.isEmpty()) {
            ++n;
        }
    }
    return n;
}

} // namespace shell
} // namespace ui
} // namespace dva
