// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 路由注册表：**唯一注册点**（设计 §4.3）。
//
// ## 两个 key 必须分清（§4.3 纪律 5，S0 实测 N-7）
//
//   `RouteSpec::key`  —— DVA 自维护的路由键（日志/测试用），编译期常量；
//   Ela 的 pageKey    —— `ElaNavigationNode` 构造时生成的**随机 UUID**，
//                        每次启动都不同，且 `addPageNode` 的公开签名不返回它。
//                        唯一取法：`page->property("ElaPageKey").toString()`。
//
// 把两者混用会让 `navigation()` **静默找不到节点**（它是 void，错了不报）。
// 所以 `RouteRegistry` 自己维护一张 `Route → elaKey` 的缓存表，由
// `DvaMainWindow` 在 `addPageNode` 之后立刻填。

#pragma once

#include "ShellContext.h"

#if DVA_ELA_HAS_ELADEF
#include "ElaDef.h"
#else
#include "ElaWidgetToolsDef.h"
#endif

#include <QString>
#include <QWidget>

#include <array>
#include <functional>

namespace dva {
namespace ui {
namespace shell {

enum class Route {
    kSourceData = 0,
    kOnlineAnalysis,
    kOfflineAnalysis, ///< S4a：离线闭环（浏览文件 → 方法 → 参数 → 一张图）
    kResults, ///< S3b：结果记录（`ResultIndex` 索引，不扫目录推断历史）
    kWorkbench,
    kSettings, ///< S3：系统设置（引擎选择 / 数据接入 / 界面 / 诊断）
    kLogViewer, ///< 日志记录（LOG-DESIGN §7）
    kCount,
};

struct RouteSpec
{
    Route route = Route::kSourceData;
    const char *key = ""; ///< DVA 路由键（不是 Ela 的 pageKey）
    const char *title_zh = "";
    ElaIconType::IconName icon = ElaIconType::None;
    bool in_navigation = true; ///< false = 只进页面栈（工作区）
    std::function<QWidget *(ShellContext &)> factory;
};

/// 静态表（长度 = Route::kCount）。顺序即导航顺序。
const RouteSpec *route_table();
const RouteSpec &route_spec(Route route);
Route route_of(const QString &key);

/// 实例级缓存：Ela 的 pageKey 是运行期句柄，必须逐个记下来。
class RouteRegistry
{
public:
    RouteRegistry() = default;

    void bind_ela_key(Route route, const QString &ela_key);
    QString ela_key(Route route) const;
    bool has_ela_key(Route route) const;

    /// 已绑定的条数（诊断与测试用）。
    int bound_count() const;

private:
    std::array<QString, static_cast<std::size_t>(Route::kCount)> keys_;
};

} // namespace shell
} // namespace ui
} // namespace dva
