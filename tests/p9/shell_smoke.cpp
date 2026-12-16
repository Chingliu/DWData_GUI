// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 主壳冒烟测试（P9-S1-PLAN 的 A2/A3/A4/A5）。
//
// 断言的是**状态变化**，不是"没崩"（设计 §0.6 的 L3 判据）：
//   A2 导航：两个导航页都注册成功、`navigation()` 后目标页可见
//   A3 工作区：`addCentralWidget` 得外层 index 1；进去后可见；返回要**两步**
//   A4 关闭：无任务时 `request_close()` 直接关窗且返回 true（不进状态机）
//   A5 配色：5 个状态 × 明暗的对比度都算一遍（§5.6 要求"断言比值，不是断言设过了"）
//
// 输出协议：`p9.shell_smoke: PASS` / `FAIL: <n> 项`；退出码 0/1。

#include "DvaMainWindow.h"
#include "Pages.h"
#include "DvaStatusPalette.h"
#include "RouteRegistry.h"
#include "ShellContext.h"
#include "Strings.h"

#include "ElaApplication.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QPushButton>
#include <QSignalSpy>
#include <QTest>
#include <QWidget>

#include <cmath>
#include <cstdio>

namespace {

int g_failures = 0;

void check(bool ok, const char *what, const QString &detail = QString())
{
    if (!ok) {
        ++g_failures;
        std::printf("  [FAIL] %s%s%s\n", what, detail.isEmpty() ? "" : " — ",
                    detail.toUtf8().constData());
    } else {
        std::printf("  [ok]   %s\n", what);
    }
}

/// 等 widget 可见，返回耗时毫秒（-1 = 超时）。Ela 的切页是动画（S0 实测 ~520 ms）。
int wait_visible(QWidget *w, int timeout_ms = 3000)
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < timeout_ms) {
        if (w->isVisible()) {
            return static_cast<int>(t.elapsed());
        }
        QTest::qWait(20);
    }
    return -1;
}

/// WCAG 相对亮度（sRGB）。§5.6 要求算比值，不能只断言"颜色被设置了"。
double luminance(const QColor &c)
{
    auto channel = [](double v) {
        v /= 255.0;
        return v <= 0.03928 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * channel(c.red()) + 0.7152 * channel(c.green()) + 0.0722 * channel(c.blue());
}

double contrast(const QColor &a, const QColor &b)
{
    const double la = luminance(a);
    const double lb = luminance(b);
    const double hi = la > lb ? la : lb;
    const double lo = la > lb ? lb : la;
    return (hi + 0.05) / (lo + 0.05);
}

} // namespace

int main(int argc, char *argv[])
{
#if (QT_VERSION < QT_VERSION_CHECK(6, 0, 0))
    QGuiApplication::setAttribute(Qt::AA_UseHighDpiPixmaps);
    QGuiApplication::setAttribute(Qt::AA_EnableHighDpiScaling);
#endif
    QApplication app(argc, argv);
    eApp->init();
    QTest::qWait(50);

    // ---------------------------------------------------------------- A5 配色对比度
    {
        bool ok = true;
        QString worst;
        double worst_ratio = 99.0;
        for (bool dark : { false, true }) {
            for (auto kind :
                 { dva::ui::shell::StatusKind::kSuccess, dva::ui::shell::StatusKind::kWarning,
                   dva::ui::shell::StatusKind::kDanger, dva::ui::shell::StatusKind::kInfo,
                   dva::ui::shell::StatusKind::kNeutral }) {
                const auto c = dva::ui::shell::status_colors(kind, dark);
                const double ratio = contrast(c.fg, c.bg);
                if (ratio < worst_ratio) {
                    worst_ratio = ratio;
                    worst = QStringLiteral("%1/%2 = %3")
                                    .arg(c.fg.name(), c.bg.name())
                                    .arg(ratio, 0, 'f', 2);
                }
                if (ratio < 4.5) {
                    ok = false;
                }
            }
        }
        check(ok, "A5 状态标签前景/底色对比度 ≥ 4.5:1（10 组）",
              QStringLiteral("最差 %1").arg(worst));
    }

    // ---------------------------------------------------------------- 装配上下文
    dva::ui::shell::ShellContext ctx;
    // S1 不接 AnalysisService（I4），所以这里如实标"未装配"——页面会走降级文案，
    // 而不是显示 0 条任务假装一切正常。
    ctx.set_service_state(dva::ui::shell::ServiceState::kNotAssembled);

    dva::ui::shell::DvaMainWindow window(ctx);
    window.resize(1400, 900);
    window.show();
    QTest::qWait(300);

    check(window.isVisible(), "主窗口可见");
    check(window.getAppBarHeight() == 62, "顶栏 62px（偏离 D-8 已关闭）",
          QString::number(window.getAppBarHeight()));
    check(window.getNavigationBarWidth() == 238, "导航栏 238px（偏离 D-16）",
          QString::number(window.getNavigationBarWidth()));

    // ---------------------------------------------------------------- A2 导航
    //
    // 判据写成"**每一个**路由都拿到了 Ela pageKey"，不是"等于 3"。
    // 硬编码的 3 在 `kOfflineAnalysis` / `kWorkbench` 加进来之后就成了错的，
    // 而错的方向是**假红**：路由表加了页面，断言却还在数旧数。
    // 用 `Route::kCount` 表达不变式，路由表变长时它自动跟着走。
    check(window.bound_route_count() == static_cast<int>(dva::ui::shell::Route::kCount),
          "每个路由都绑定了 Ela pageKey",
          QString::number(window.bound_route_count()) + " / "
                  + QString::number(static_cast<int>(dva::ui::shell::Route::kCount)));

    QWidget *source = window.page_of(dva::ui::shell::Route::kSourceData);
    QWidget *online = window.page_of(dva::ui::shell::Route::kOnlineAnalysis);
    QWidget *workbench = window.page_of(dva::ui::shell::Route::kWorkbench);
    check(source != nullptr && online != nullptr && workbench != nullptr, "三个页面实例都建出来了");

    // A2 导航：**目标必须是导航页**。
    //
    // T-UI-022（DEV-047，`084c1bea`）把"在线分析"撤出了导航——它的入口改到
    // 源数据页"最近文件"行的"详情"按钮（窗口 = `AnalysisCompareDialog`）。
    // 于是 `navigate_to(kOnlineAnalysis)` 变成**静默无操作**（`in_navigation == false`
    // 的守卫）。旧版本这里切的是在线分析，切不动就红——红的是用例的假设，不是产品。
    // 现在改切仍在导航里的"离线分析"，并单独锁 DEV-047（见 A2b）。
    window.navigate_to(dva::ui::shell::Route::kOfflineAnalysis);
    QWidget *offline = window.page_of(dva::ui::shell::Route::kOfflineAnalysis);
    const int settle_nav = wait_visible(offline);
    check(settle_nav >= 0, "A2 切到导航页（离线分析）后目标页可见",
          QStringLiteral("%1 ms").arg(settle_nav));
    check(window.current_stack_index() == 0, "A2 导航页的外层索引恒为 0",
          QString::number(window.current_stack_index()));

    // A2b：在线分析**不在导航里**——这是 DEV-047 的契约，必须锁住，
    // 否则下次有人把它加回导航，没人会发现。
    {
        window.navigate_to(dva::ui::shell::Route::kOnlineAnalysis);
        QTest::qWait(200);
        check(!online->isVisible(), "A2b DEV-047：在线分析不在导航里（navigate_to 对它无操作）");
        check(window.current_nav_key() != QStringLiteral("online"),
              "A2b 当前导航页不是 online（路由表 in_navigation=false 生效）",
              window.current_nav_key());
    }

    // ---------------------------------------------------------------- A3 工作区
    //
    // 索引**按页面反查**，不写死：中央容器栈是 [0]导航栈 / [1..]附加页，
    // 附加页的先后由路由表顺序决定（T-UI-022 之后在线分析排在工作区前面）。
    // `open_workbench()` 曾经写死 `1`，那时切到的是在线分析页——
    // 2026-11-06 实测抓到的产品缺陷，修在 `DvaMainWindow::open_workbench()`。
    const int work_index = window.center_stack_index_of(dva::ui::shell::Route::kWorkbench);
    check(work_index > 0, "A3 工作区在中央栈里的索引 > 0（不是导航栈）",
          QString::number(work_index));

    const bool opened = window.open_workbench();
    const int settle_work = wait_visible(workbench);
    check(opened && settle_work >= 0, "A3 工作区进栈可见",
          QStringLiteral("opened=%1 settle=%2 ms").arg(opened).arg(settle_work));
    check(window.current_stack_index() == work_index,
          "A3 外层索引 == 工作区的实际索引（不再写死 1）",
          QStringLiteral("idx=%1 期望=%2").arg(window.current_stack_index()).arg(work_index));

    // `navigate_to()` 内部做了两步（先回外层 0 再 navigation），所以从工作区
    // 直接切导航页也能切过去。这条守的正是 N-4 那个陷阱**不会复发**。
    window.navigate_to(dva::ui::shell::Route::kResults);
    QWidget *results = window.page_of(dva::ui::shell::Route::kResults);
    const int settle_direct = wait_visible(results);
    check(settle_direct >= 0 && window.current_stack_index() == 0,
          "A3 navigate_to 从工作区直接切回导航页（内部两步，N-4 不复发）",
          QStringLiteral("settle=%1 ms idx=%2")
                  .arg(settle_direct)
                  .arg(window.current_stack_index()));

    // 工作区 → 返回在线分析：页面上的"← 返回在线分析"按钮走 `back_to_online()`。
    // 两者都是中央栈里的附加页，所以是**同层兄弟切换**（一次 setCurrentStackIndex）。
    window.open_workbench();
    wait_visible(workbench);
    window.back_to_online();
    const int settle_back = wait_visible(online);
    const int online_index = window.center_stack_index_of(dva::ui::shell::Route::kOnlineAnalysis);
    check(settle_back >= 0 && window.current_stack_index() == online_index,
          "A3 从工作区返回在线分析（按实际索引，不是 navigate_to）",
          QStringLiteral("settle=%1 ms idx=%2 期望=%3")
                  .arg(settle_back)
                  .arg(window.current_stack_index())
                  .arg(online_index));

    // A3b：入口按钮**真的接上了**。之前 `open_workbench_requested` /
    // `back_requested` 两个信号从未被 connect，按钮点了什么都不发生，
    // 而上面的断言是直接调方法，测不出来。
    {
        window.navigate_to(dva::ui::shell::Route::kSourceData);
        QTest::qWait(200);
        auto *bench_page = qobject_cast<dva::ui::shell::WorkbenchPage *>(workbench);
        check(bench_page != nullptr, "A3b 工作区页面类型正确");
        if (bench_page != nullptr) {
            // 回到在线分析，再点它上面的"打开工作区"按钮。
            window.back_to_online();
            wait_visible(online);
            auto *online_page = qobject_cast<dva::ui::shell::OnlineAnalysisPage *>(online);
            check(online_page != nullptr, "A3b 在线分析页面类型正确");
            // 直接发信号：这条用例要证明的是"信号接上了"，不是"按钮的文案是什么"。
            // 按文案找控件会连带测 Ela 的文本渲染（`ElaPushButton` 的 text() 是空串，
            // 实际文字在内部 ElaText 上），那是另一个关注点，也更容易脆。
            QSignalSpy spy(online_page,
                           &dva::ui::shell::OnlineAnalysisPage::open_workbench_requested);
            Q_EMIT online_page->open_workbench_requested();
            check(spy.count() == 1, "A3b 在线分析页能发出「打开工作区」信号",
                  QString::number(static_cast<int>(spy.count())));
            check(wait_visible(workbench) >= 0,
                  "A3b 点「打开工作区」按钮 → 工作区可见（信号已接线）");
        }
    }

    // ---------------------------------------------------------------- A4 关闭协议
    bool closed_directly = false;
    window.set_task_count_provider([]() { return 0; });
    closed_directly = window.request_close();
    QTest::qWait(100);
    check(closed_directly && !window.isVisible(),
          "A4 无任务时 request_close() 直接关窗（不弹框、不进状态机）",
          QStringLiteral("closed=%1 visible=%2").arg(closed_directly).arg(window.isVisible()));

    // 有任务时**不**直接关（弹确认框）。这里只证"没有被直接关掉"，
    // 三选一的行为要 S4 接 ShutdownController 后才能断言相位。
    dva::ui::shell::DvaMainWindow window2(ctx);
    window2.resize(1200, 800);
    window2.show();
    QTest::qWait(200);
    window2.set_task_count_provider([]() { return 2; });
    const bool closed_with_tasks = window2.request_close();
    check(!closed_with_tasks && window2.isVisible(),
          "A4 有任务时不直接关窗（交确认框，§4.8.2 不自动 request）");
    window2.set_task_count_provider([]() { return 0; });
    window2.request_close();
    QTest::qWait(100);

    if (g_failures == 0) {
        std::printf("p9.shell_smoke: PASS\n");
        return 0;
    }
    std::printf("p9.shell_smoke: FAIL: %d 项\n", g_failures);
    return 1;
}
