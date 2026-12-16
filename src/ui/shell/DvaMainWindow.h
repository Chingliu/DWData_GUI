// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 主壳（设计 §4）：导航注册 + 顶栏三区 + 页面栈 + 关闭协议。
//
// ## 三条"不做什么"
//
//   * 不持业务状态——页面自己去问 `ShellContext`；
//   * 不直接调服务——用户动作只转发给页面/壳层方法；
//   * 不自造关闭状态机——映射 P5 的 `ShutdownPhase`（§4.8.2），`kBlocked` 期间
//     进程必须存活。
//
// ## 页面栈的两级语义（S0 实测 N-2/N-4）
//
//   导航页在外层 `_centerStackedWidget` 的 **index 0**；`addCentralWidget` 的页
//   （工作区）在 **1..N**；`getCentralWidget(0)` 恒 `nullptr`。
//   **`navigation()` 不重置外层索引**——从工作区返回必须
//   `setCurrentStackIndex(0)` + `navigation(key)` 两步（`back_to_online()` 就是这么写的）。

#pragma once

#include "RouteRegistry.h"
#include "ShellContext.h"

#include "ElaWindow.h"

#include <QString>
#include <QWidget>

#include <functional>
#include <map>

class ElaContentDialog;
class ElaText;

namespace dva {
namespace ui {
namespace shell {

class DvaMainWindow : public ElaWindow
{
    Q_OBJECT
public:
    explicit DvaMainWindow(ShellContext &ctx, QWidget *parent = nullptr);
    ~DvaMainWindow() override;

    // ---- 用户卡（P7-B3）测试断言用 ----
    //
    // 读的是**导航栏里那个 `ElaInteractiveCard`**（Ela 的 `_userCard`），不是我们
    // 自己存的成员：存成员的话，"忘了调 setter"这条变异测不出来。
    /// 登录完成后由 `main.cpp` 调用一次（门禁在窗口之外，见 §9.3）。
    void apply_user_card();

    QString nav_user_card_title() const;
    QString nav_user_card_subtitle() const;

    /// 跳到一个**导航页**。工作区不走这里（用 `open_workbench()`）。
    ///
    /// **非导航页是静默无操作**（`in_navigation == false` 或没有 Ela key）——
    /// T-UI-022（DEV-047）之后在线分析就属于这一类，页面还在、导航节点没了。
    void navigate_to(Route route);

    /// 进工作区：切到工作区在**中央容器栈**里的实际索引（按页面反查，不写死）。
    /// 返回是否成功。
    bool open_workbench();

    /// 从工作区返回在线分析：两步（外层回 0 + 切到在线分析的实际索引）。
    /// 在线分析不是导航页（DEV-047），所以走索引而不是 `navigate_to()`。
    void back_to_online();

    /// 某个路由的页面在中央容器栈里的索引；不在栈里返回 -1。
    /// 给 `open_workbench()` / `back_to_online()` 与用例共用——写死数字会随
    /// 路由表顺序漂移（2026-11-06 实测过）。
    int center_stack_index_of(Route route) const;

    /// 关闭请求。返回 true 表示已经 `close()`（无任务路径）。
    /// 有任务时弹确认框并返回 false——**不自作主张停任务**（§4.8.2）。
    bool request_close();

    /// 非终态任务数的来源。S1 默认恒 0；S4 接 `TaskManager` 快照。
    void set_task_count_provider(std::function<int()> fn);

    /// 测试/诊断用：某个路由对应的页面实例（未建则 nullptr）。
    QWidget *page_of(Route route) const;

    /// 测试用：已绑定的 Ela pageKey 条数（应等于路由表长度）。
    int bound_route_count() const { return registry_.bound_count(); }

    /// 测试用：当前外层栈索引。
    int current_stack_index() const { return getCurrentStackIndex(); }

    /// 测试用：当前导航页的 Ela key（无导航页时为空）。
    QString current_nav_key() const { return getCurrentNavigationPageKey(); }

    /// 顶栏 hitTest 回调（Ela 的 `setCustomWidget` 第 4 个参数要的就是它）。
    ///
    /// 签名是**固定的**：`ElaAppBarPrivate.cpp:221` 用
    /// `QMetaObject::invokeMethod(obj, name, Q_RETURN_ARG(bool, ...))` 调它，
    /// **无参数、返回 bool**，含义是"光标现在是否落在控件上"。
    /// 第一版传了 `"isEnabled"`——那不是可调用方法，于是每次鼠标经过都打一条
    /// `QMetaObject::invokeMethod: No such method`，而且 hitTest 等于没生效。
    Q_INVOKABLE bool cursor_over_control() const;

private:
    void build_navigation();
    /// 接上工作区的两个入口按钮（在线分析页"打开工作区"、工作区页"返回"）。
    void connect_workbench_entry();
    void build_top_bar();
    void update_breadcrumb(Route route);

    ShellContext &ctx_;
    RouteRegistry registry_;
    std::map<Route, QWidget *> pages_;
    ElaText *crumb_ = nullptr;
    ElaText *status_text_ = nullptr;
    std::function<int()> task_count_provider_;
    ElaContentDialog *close_dialog_ = nullptr;
};

} // namespace shell
} // namespace ui
} // namespace dva
