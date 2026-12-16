// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// P9-S0 GUI 探针（T-UI-015）。
//
// 存在理由：P9 详细设计 §3.2 只证明了"Ela 库目录能单独编译"，那**不等于**"集成完成"
// （评审 R9）。§3.5 的 8 条验收项与 §4.3.1 的 6 个导航问题，必须由**一个真的建窗口、
// 真的点按钮、真的切页面**的程序回答，否则后面 5 个切片都建在假设上。
//
// 输出协议（门禁 `tools/p9_gates.py --only ela-build` 只认这个）：
//   P9PROBE <id> <PASS|FAIL|INFO> <detail>
//   末行 P9_ELA_PROBE_OK / P9_ELA_PROBE_FAILED <失败数>
//
// **INFO 不计入失败**，但也**不算通过**：它表示"这一条本探针判不了，原因写在 detail 里"。
// 把判不了的写成 PASS 正是本仓记过的第一类假绿（判据里的症状机器看不见）。
//
// 退出码：0 全过（含 INFO）；1 有 FAIL；2 环境不具备（起不来窗口）。

#include <QApplication>
#include <QDateTime>
#include <QElapsedTimer>
#include <QDebug>
#include <QFile>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QPushButton>
#include <QScreen>
#include <QTest>
#include <QTextStream>
#include <QVBoxLayout>
#include <QWidget>

#include <cstdio>

#include "ElaApplication.h"
#include "ElaContentDialog.h"
#include "ElaIconButton.h"
#include "ElaPushButton.h"
#include "ElaText.h"
#include "ElaTheme.h"
#include "ElaWindow.h"

namespace {

int g_fail = 0;
int g_pass = 0;
int g_info = 0;
QTextStream &out()
{
    static QTextStream s(stdout);
    return s;
}

void report(const char *id, const char *state, const QString &detail)
{
    out() << "P9PROBE " << id << " " << state << " " << detail << "\n";
    out().flush();
}

void pass(const char *id, const QString &detail)
{
    ++g_pass;
    report(id, "PASS", detail);
}

void fail(const char *id, const QString &detail)
{
    ++g_fail;
    report(id, "FAIL", detail);
}

void info(const char *id, const QString &detail)
{
    ++g_info;
    report(id, "INFO", detail);
}

void check(const char *id, bool ok, const QString &detail)
{
    if (ok) {
        pass(id, detail);
    } else {
        fail(id, detail);
    }
}

/// 造一个带一行文本的页面（用 QWidget 而不是 DvaPageBase：S0 还没有壳层）。
QWidget *make_page(const QString &name)
{
    auto *page = new QWidget();
    auto *layout = new QVBoxLayout(page);
    auto *edit = new QLineEdit();
    edit->setObjectName("probeEdit");
    edit->setText(name);
    layout->addWidget(edit);
    layout->addWidget(new QLabel(name));
    return page;
}

QString page_key(QWidget *page)
{
    // Ela 的页面 key 是 `ElaNavigationNode` 构造时生成的 **随机 UUID**
    // （Development/ElaNavigationNode.cpp:12），`ElaWindow::addPageNode` 的公开签名
    // **不返回**这个 key。唯一的取法是从页面属性里读——`ElaNavigationBarPrivate::_addStackedPage`
    // 会 `page->setProperty("ElaPageKey", pageKey)`。
    //
    // 这条是 P9 详细设计 §4.3 没写的：`RouteSpec::key` 被定义成"稳定路由键"，但 Ela 的
    // node key 每次启动都变。所以 DVA 的路由键只能自己维护，Ela 的 key 是**运行期句柄**
    // （见 docs/status/P9-S0-NOTES.md 的 N-2）。
    return page->property("ElaPageKey").toString();
}

/// 等到 widget 可见或超时，返回实际等待毫秒数（<0 表示超时仍未可见）。
///
/// 为什么需要：Ela 的页面切换是**动画**（`doWindowStackSwitch`），固定 `qWait(N)`
/// 在快机器上偶尔过、慢机器上稳定红——那是"脆测试"，不是"判据"。这里改成等条件
/// 成立并**记录实测时长**，S1 的 RouteRegistry 可以直接拿这个数做动画预算。
int wait_visible(QWidget *w, int timeout_ms = 3000)
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeout_ms) {
        if (w->isVisible()) {
            return static_cast<int>(timer.elapsed());
        }
        QTest::qWait(20);
    }
    return w->isVisible() ? static_cast<int>(timer.elapsed()) : -1;
}

int stack_count(ElaWindow *w)
{
    // `ElaWindow::getCentralWidget(i)` 对 `i < 1` 直接返回 nullptr
    // （ElaWindow.cpp:498 的 `index < 1` 守卫），因为 **index 0 被导航栈占用**。
    // 第一版从 0 开始数，得到"栈内 0 个元素"——判据写错了对象，见 N-2。
    for (int i = 1; i < 64; ++i) {
        if (w->getCentralWidget(i) == nullptr) {
            return i - 1;
        }
    }
    return -1;
}

} // namespace

int main(int argc, char *argv[])
{
#if (QT_VERSION < QT_VERSION_CHECK(6, 0, 0))
    QGuiApplication::setAttribute(Qt::AA_UseHighDpiPixmaps);
    QGuiApplication::setAttribute(Qt::AA_EnableHighDpiScaling);
    QGuiApplication::setHighDpiScaleFactorRoundingPolicy(
            Qt::HighDpiScaleFactorRoundingPolicy::PassThrough);
#endif
    QApplication app(argc, argv);
    // 探针不强制 offscreen：Windows 上 offscreen 平台插件对 Ela 的原生阴影/模糊是
    // 空实现，某些断言会因此失真。CI 侧由 `QT_QPA_PLATFORM=offscreen` 指定，
    // 需要人眼看窗口时不设该变量即可。

    eApp->init();
    QTest::qWait(50);

    // ---------------------------------------------------------------- P9-01 建窗/显示/关闭
    {
        auto *w = new ElaWindow();
        w->setWindowTitle(QStringLiteral("P9 探针"));
        w->setIsDefaultClosed(false);
        QWidget *page = make_page(QStringLiteral("首页"));
        w->addPageNode(QStringLiteral("首页"), page);
        w->resize(1200, 800);
        w->show();
        QTest::qWait(300);
        const bool visible = w->isVisible();
        const QSize size = w->size();
        w->close();
        QTest::qWait(100);
        check("P9-01-window", visible && !w->isVisible() && size.width() > 0,
              QString("visible=%1 closed=%2 size=%3x%4")
                      .arg(visible)
                      .arg(!w->isVisible())
                      .arg(size.width())
                      .arg(size.height()));
        delete w;
    }

    // ---------------------------------------------------------------- P9-02 重复开关子窗口 10 次
    {
        bool ok = true;
        QString why;
        for (int i = 0; i < 10; ++i) {
            auto *child = new ElaWindow();
            child->setIsDefaultClosed(false);
            QWidget *p = make_page(QString("子窗口 %1").arg(i));
            if (child->addPageNode(QStringLiteral("子页"), p)
                != ElaNavigationType::NodeResult::Success) {
                ok = false;
                why = QString("第 %1 次 addPageNode 返回非 Success").arg(i);
                delete child;
                break;
            }
            child->resize(640, 480);
            child->show();
            QTest::qWait(60);
            child->close();
            QTest::qWait(30);
            delete child;
        }
        check("P9-02-repeat", ok, ok ? QStringLiteral("10 次开关无崩溃") : why);
    }

    // ---------------------------------------------------------------- P9-03 主题切换 5 次
    {
        auto *w = new ElaWindow();
        w->setIsDefaultClosed(false);
        QWidget *page = make_page(QStringLiteral("主题页"));
        w->addPageNode(QStringLiteral("主题"), page);
        w->resize(900, 600);
        w->show();
        QTest::qWait(500);

        bool ok = true;
        QStringList trace;
        int changed_signals = 0;
        QObject::connect(eTheme, &ElaTheme::themeModeChanged,
                         [&changed_signals]() { ++changed_signals; });
        for (int i = 0; i < 5; ++i) {
            const auto target = (i % 2 == 0) ? ElaThemeType::Dark : ElaThemeType::Light;
            eTheme->setThemeMode(target);
            QTest::qWait(60);
            const auto got = eTheme->getThemeMode();
            trace << (target == ElaThemeType::Dark ? "D" : "L") << (got == target ? "+" : "-");
            if (got != target) {
                ok = false;
            }
        }
        // 读一次语义色，证明主题真的换了色而不只是换了个枚举值。
        const QColor light = eTheme->getThemeColor(ElaThemeType::Light, ElaThemeType::WindowBase);
        const QColor dark = eTheme->getThemeColor(ElaThemeType::Dark, ElaThemeType::WindowBase);
        const bool colors_differ = light != dark;
        eTheme->setThemeMode(ElaThemeType::Light);
        check("P9-03-theme", ok && colors_differ && changed_signals > 0 && w->isVisible(),
              QString("切换=%1 信号=%2 WindowBase(L=%3 D=%4) 可见=%5")
                      .arg(trace.join(""))
                      .arg(changed_signals)
                      .arg(light.name(), dark.name())
                      .arg(w->isVisible()));
        w->close();
        delete w;
    }

    // ---------------------------------------------------------------- P9-04 顶栏高度（偏离 D-8 的实测）
    {
        auto *w = new ElaWindow();
        w->setIsDefaultClosed(false);
        w->addPageNode(QStringLiteral("H"), make_page(QStringLiteral("H")));
        const int before = w->getAppBarHeight();
        w->setAppBarHeight(62);
        const int after = w->getAppBarHeight();
        w->resize(800, 500);
        w->show();
        QTest::qWait(500);
        const int after_show = w->getAppBarHeight();
        // 原型的顶栏是 62px。Ela 若把它抬到内部最小值，必须在基线截图里登记（D-8 备选）。
        if (after == 62 && after_show == 62) {
            pass("P9-04-appbar", QString("默认=%1 setAppBarHeight(62) 生效").arg(before));
        } else {
            info("P9-04-appbar",
                 QString("默认=%1 设置后=%2 show 后=%3——Ela 有内部最小高，"
                         "按偏离 D-8 的备选『接受默认值并登记』处理")
                         .arg(before)
                         .arg(after)
                         .arg(after_show));
        }
        w->close();
        delete w;
    }

    // ---------------------------------------------------------------- P9-05 顶栏三区自定义控件 + 点击
    {
        auto *w = new ElaWindow();
        w->setIsDefaultClosed(false);
        w->addPageNode(QStringLiteral("T"), make_page(QStringLiteral("T")));

        struct Area
        {
            const char *name;
            ElaAppBarType::CustomArea area;
        };
        const Area areas[] = {
            { "LeftArea", ElaAppBarType::LeftArea },
            { "MiddleArea", ElaAppBarType::MiddleArea },
            { "RightArea", ElaAppBarType::RightArea },
        };

        int clicks = 0;
        QStringList trace;
        for (const auto &a : areas) {
            auto *host = new QWidget();
            auto *row = new QHBoxLayout(host);
            row->setContentsMargins(4, 0, 4, 0);
            auto *btn = new QPushButton(QString::fromLatin1(a.name));
            btn->setObjectName(QString("btn_%1").arg(QString::fromLatin1(a.name)));
            btn->setFixedHeight(26);
            row->addWidget(btn);
            // hitTest 参数必须给：不传时 ElaAppBar 会把这块当标题栏拖动区，
            // 于是"按钮点不动、拖窗跟着走"（P9 详细设计 §17 R-7）。
            w->setCustomWidget(a.area, host, btn, QStringLiteral("isEnabled"));
            QObject::connect(btn, &QPushButton::clicked, [&clicks, &trace, a]() {
                ++clicks;
                trace << QString::fromLatin1(a.name);
            });
        }
        w->resize(1100, 700);
        w->show();
        QTest::qWait(300);

        int visible = 0;
        for (const auto &a : areas) {
            auto *btn =
                    w->findChild<QPushButton *>(QString("btn_%1").arg(QString::fromLatin1(a.name)));
            if (btn && btn->isVisible()) {
                ++visible;
                QTest::mouseClick(btn, Qt::LeftButton);
                QTest::qWait(30);
            }
        }
        check("P9-05-topbar", visible == 3 && clicks == 3,
              QString("三区可见=%1/3 点击=%2 [%3]").arg(visible).arg(clicks).arg(trace.join(",")));
        info("P9-05b-hitdrag",
             "原生 WM_NCHITTEST 命中判定（按钮区不拖动 / 空白区拖动）无法用 Qt 合成事件覆盖："
             "Qt 侧 mousePress 不经过 ElaAppBar 的原生命中路径。本条只证『按钮可见且可点』，"
             "拖窗行为留人工清单（P9-S0-NOTES N-3）");
        w->close();
        delete w;
    }

    // ---------------------------------------------------------------- P9-06..11 导航六问
    {
        auto *w = new ElaWindow();
        w->setIsDefaultClosed(false);

        QString cat_work;
        const auto r_cat = w->addCategoryNode(QStringLiteral("工作台"), cat_work);

        QWidget *p_source = make_page(QStringLiteral("源数据"));
        QWidget *p_online = make_page(QStringLiteral("在线分析"));
        QWidget *p_offline = make_page(QStringLiteral("离线分析"));

        // **P9 详细设计 §4.2 的映射在这里被证伪**：把 `addCategoryNode` 的 key 传给
        // `addPageNode(title, page, targetExpanderKey, …)` 会得到 `TargetNodeTypeError`
        // ——`ElaNavigationModel::addPageNode` 要求目标是 **ExpanderNode**
        // （Development/ElaNavigationModel.cpp:210-215），而 CategoryNode 不是。
        // 所以分组标题只能是**同级**插入顺序，页面必须挂在根上（见 N-5）。
        const auto r_under_cat = w->addPageNode(QStringLiteral("源数据"), p_source, cat_work);
        info("P9-06a-category",
             QString("addCategoryNode=%1；把页面挂到 categoryKey 下=%2（非 Success 即证伪 §4.2）")
                     .arg(static_cast<int>(r_cat))
                     .arg(static_cast<int>(r_under_cat)));

        // 可用结构：category 与 page 都在根上，靠插入顺序形成视觉分组。
        const auto r_src = w->addPageNode(QStringLiteral("源数据"), p_source);
        const auto r_on = w->addPageNode(QStringLiteral("在线分析"), p_online, 3);
        const auto r_off = w->addPageNode(QStringLiteral("离线分析"), p_offline);
        QString cat_admin;
        const auto r_cat2 = w->addCategoryNode(QStringLiteral("分析与管理"), cat_admin);
        const auto r_res =
                w->addPageNode(QStringLiteral("分析结果"), make_page(QStringLiteral("结果")));
        check("P9-06b-navapi",
              r_cat == ElaNavigationType::Success && r_src == ElaNavigationType::Success
                      && r_on == ElaNavigationType::Success && r_off == ElaNavigationType::Success
                      && r_cat2 == ElaNavigationType::Success
                      && r_res == ElaNavigationType::Success,
              QString("根级 category+page 注册：cat=%1 src=%2 on=%3 off=%4 cat2=%5 res=%6"
                      "（0=Success）")
                      .arg(static_cast<int>(r_cat))
                      .arg(static_cast<int>(r_src))
                      .arg(static_cast<int>(r_on))
                      .arg(static_cast<int>(r_off))
                      .arg(static_cast<int>(r_cat2))
                      .arg(static_cast<int>(r_res)));

        // 工作区：只进页面栈、不注册导航（§4.2 的方案 A 要验证的那件事）
        auto *p_work = new QWidget();
        auto *wl = new QVBoxLayout(p_work);
        auto *work_marker = new QLineEdit(QStringLiteral("workbench"));
        work_marker->setObjectName("workMarker");
        wl->addWidget(work_marker);
        w->addCentralWidget(p_work);

        w->resize(1200, 800);
        w->show();
        QTest::qWait(300);

        const int count = stack_count(w);
        const QString k_source = page_key(p_source);
        const QString k_online = page_key(p_online);
        const QString k_offline = page_key(p_offline);
        const QString k_work = page_key(p_work);

        // Q1：addCentralWidget 与 addPageNode 是否共用**同一个**索引空间
        //
        // 实测结论（2026-10-30，Ela @ aae58f5）：**不共用**。ElaWindow 内部有**两级**
        // 栈：`_navigationCenterStackedWidget` 装所有导航页，它自己是外层
        // `_centerStackedWidget` 的 **index 0**；`addCentralWidget` 追加到外层
        // 的 index 1..N。所以 `getCurrentStackIndex()` 在导航页上恒为 0，
        // 而 `getCentralWidget(0)` 永远返回 nullptr（被 `index < 1` 守卫挡掉）。
        //
        // 这直接否掉了 P9 详细设计 §4.3.1 的 Q1/Q2 前提（"共用一个栈空间"），
        // 但**没有**否掉方案 A：工作区走 addCentralWidget 拿到 index 1，
        // setCurrentStackIndex(1) 照样能切过去（Q3）。见 P9-S0-NOTES N-2。
        QWidget *idx0 = w->getCentralWidget(0);
        QWidget *idx1 = w->getCentralWidget(1);
        const bool q1 = (idx0 == nullptr) && (idx1 == p_work) && (count == 1);
        check("P9-06-q1-stack", q1,
              QString("两级栈：外层元素=%1（工作区在 index 1）；getCentralWidget(0)=%2；"
                      "导航页 key: src=%3 online=%4 offline=%5 work=%6")
                      .arg(count)
                      .arg(idx0 ? "非空" : "nullptr")
                      .arg(k_source.left(8), k_online.left(8), k_offline.left(8), k_work.left(8)));

        // Q2：navigation(pageKey) 之后 getCurrentStackIndex() 等于什么
        //
        // 正确契约不是"等于该页在栈中的位置"，而是：**外层索引回到 0，
        // 且 getCurrentNavigationPageKey() == 传入的 key**。按这个判。
        struct Map
        {
            const char *name;
            QWidget *page;
            QString key;
        };
        const Map maps[] = { { "source", p_source, k_source },
                             { "online", p_online, k_online },
                             { "offline", p_offline, k_offline } };
        QStringList q2_trace;
        bool q2 = true;
        for (const auto &m : maps) {
            w->navigation(m.key);
            const int settle = wait_visible(m.page);
            const int idx = w->getCurrentStackIndex();
            const QString cur = w->getCurrentNavigationPageKey();
            const bool ok = (idx == 0) && (cur == m.key) && settle >= 0;
            q2 = q2 && ok;
            q2_trace << QString("%1->idx%2,%3,%4ms")
                                .arg(QString::fromLatin1(m.name))
                                .arg(idx)
                                .arg(cur == m.key ? "key" : ("cur=" + cur.left(6)))
                                .arg(settle);
        }
        check("P9-06-q2-navindex", q2, q2_trace.join(" "));

        // Q3：只进栈、不注册导航的页能否用 setCurrentStackIndex 切过去
        int work_index = -1;
        for (int i = 1; i <= count; ++i) {
            if (w->getCentralWidget(i) == p_work) {
                work_index = i;
            }
        }
        bool q3 = false;
        QString q3_detail;
        if (work_index < 0) {
            q3_detail = QStringLiteral("工作区不在外层栈里（addCentralWidget 无效）");
        } else {
            const QString nav_before = w->getCurrentNavigationPageKey();
            w->setCurrentStackIndex(work_index);
            const int settle_work = wait_visible(p_work);
            const bool switched = (w->getCurrentStackIndex() == work_index);
            const bool visible = settle_work >= 0;
            // Q4：显示无导航页时导航栏高亮是否停在上一页
            const QString nav_after = w->getCurrentNavigationPageKey();
            q3 = switched && visible;
            q3_detail = QString("index=%1 切换=%2 可见=%3(%4ms) 导航key不变=%5")
                                .arg(work_index)
                                .arg(switched)
                                .arg(visible)
                                .arg(settle_work)
                                .arg(nav_before == nav_after);
            if (nav_before == nav_after) {
                info("P9-09-q4-highlight",
                     QString("导航高亮停在上一页（key=%1）——按 §4.3.1 的裁决规则这是"
                             "『可接受』：工作区是在线页的子视图")
                             .arg(nav_after.left(8)));
            } else {
                info("P9-09-q4-highlight",
                     QString("导航高亮**跟着变了**（%1 → %2）——方案 A 的假设不成立，"
                             "需按 §4.3.1 转方案 C")
                             .arg(nav_before.left(8), nav_after.left(8)));
            }
        }
        check("P9-07-q3-unregistered", q3, q3_detail);

        // Q5：重复 navigation(sameKey) 是否复用同一页面实例（不重建）
        //
        // 先把外层栈切回导航栈（index 0）：Q3/Q4 把外层停在工作区，此时只
        // `navigation()` 不会让导航页可见——这正是 N-4 的陷阱，不是 Q5 的失败。
        w->setCurrentStackIndex(0);
        QTest::qWait(400);
        w->navigation(k_online);
        QTest::qWait(500);
        const int count_before = stack_count(w);
        w->navigation(k_online);
        QTest::qWait(500);
        const int settle2 = wait_visible(p_online);
        const bool same_key = (w->getCurrentNavigationPageKey() == k_online);
        const bool same_widget = settle2 >= 0;
        check("P9-08-q5-reuse",
              same_key && same_widget && count_before == stack_count(w)
                      && p_online->property("ElaPageKey").toString() == k_online,
              QString("重复导航：key 相同=%1 页仍可见=%2 外层元素 %3→%4")
                      .arg(same_key)
                      .arg(same_widget)
                      .arg(count_before)
                      .arg(stack_count(w)));

        // Q6：从工作区返回在线分析后，在线页的输入是否保留
        //
        // **这里有一个方案 A 的陷阱**：`navigation(key)` 只切**导航栈**，不动外层
        // `_centerStackedWidget`。所以"从工作区返回"必须先 `setCurrentStackIndex(0)`
        // 把外层切回导航栈，否则导航栈内部已经切到在线页，用户看到的还是工作区。
        auto *edit = p_online->findChild<QLineEdit *>("probeEdit");
        bool q6 = false;
        QString q6_detail;
        if (!edit) {
            q6_detail = QStringLiteral("找不到在线页的输入框");
        } else {
            edit->setText(QStringLiteral("用户输入的内容"));
            w->setCurrentStackIndex(work_index);
            QTest::qWait(500);
            w->navigation(k_online);
            QTest::qWait(500);
            const int outer_after_nav = w->getCurrentStackIndex();
            // 只 navigation 不切外层：应当仍停在工作区（证明陷阱真实存在）
            const bool trap = (outer_after_nav == work_index) && p_work->isVisible();
            w->setCurrentStackIndex(0);
            const int settle_back = wait_visible(p_online);
            const bool back = (w->getCurrentStackIndex() == 0) && (settle_back >= 0);
            q6 = trap && back && (edit->text() == QStringLiteral("用户输入的内容"));
            q6_detail = QString("只 navigation 仍停在工作区=%1；切外层 index0 后回到在线页=%2；"
                                "文本=%3")
                                .arg(trap)
                                .arg(back)
                                .arg(edit->text());
            if (trap) {
                info("P9-10b-backtrap",
                     "navigation(key) 不重置外层栈索引：从工作区返回必须显式 "
                     "setCurrentStackIndex(0)。RouteRegistry 的『返回』动作要带这条"
                     "（P9-S0-NOTES N-4）");
            }
        }
        check("P9-10-q6-state", q6, q6_detail);

        w->close();
        delete w;
    }

    // ---------------------------------------------------------------- P9-12 ElaContentDialog 尺寸
    {
        auto *host = new ElaWindow();
        host->setIsDefaultClosed(false);
        host->addPageNode(QStringLiteral("D"), make_page(QStringLiteral("D")));
        host->resize(1200, 800);
        host->show();
        QTest::qWait(500);

        auto *dlg = new ElaContentDialog(host);
        auto *body = new QWidget();
        auto *bl = new QVBoxLayout(body);
        bl->addWidget(new QLabel(QStringLiteral("预览内容")));
        dlg->setCentralWidget(body);
        dlg->setMinimumSize(1000, 640);
        dlg->resize(1000, 640);
        dlg->show();
        QTest::qWait(500);
        const QSize got = dlg->size();
        // 原型的模态是 min(1000px, 96vw) + max-height 90vh。ElaContentDialog 若把
        // 内容压小，S1 的预览弹窗要退化为 QDialog 手排（§4.7 的备选）。
        if (got.width() >= 990 && got.height() >= 630) {
            pass("P9-11-dialog",
                 QString("1000x640 生效（实际 %1x%2）").arg(got.width()).arg(got.height()));
        } else {
            info("P9-11-dialog",
                 QString("请求 1000x640 实得 %1x%2——按 §4.7 备选改用 QDialog + Ela 控件手排")
                         .arg(got.width())
                         .arg(got.height()));
        }
        dlg->close();
        delete dlg;
        host->close();
        delete host;
    }

    // ---------------------------------------------------------------- P9-13 DPI / 几何快照
    {
        auto *w = new ElaWindow();
        w->setIsDefaultClosed(false);
        w->addPageNode(QStringLiteral("DPI 测试页"), make_page(QStringLiteral("DPI")));
        w->resize(1600, 1000);
        w->show();
        QTest::qWait(300);
        const qreal dpr = w->devicePixelRatioF();
        const int nav_w = w->getNavigationBarWidth();
        const int appbar_h = w->getAppBarHeight();
        const int font_px = QApplication::font().pixelSize();
        QJsonObject o;
        o.insert("qt_scale_factor", qEnvironmentVariable("QT_SCALE_FACTOR", "unset"));
        o.insert("device_pixel_ratio", dpr);
        o.insert("window_w", w->width());
        o.insert("window_h", w->height());
        o.insert("nav_w", nav_w);
        o.insert("appbar_h", appbar_h);
        o.insert("app_font_px", font_px);
        out() << "P9PROBE_DPI "
              << QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact)) << "\n";
        out().flush();
        // 判据：**几何合理**（导航栏与顶栏都没被压成 0，窗口有正尺寸）。
        //
        // 不判"窗口宽必须等于 1600"：`resize()` 给的是**逻辑**像素，而 150% 缩放下
        // 离屏屏幕的逻辑尺寸只有物理尺寸的 1/1.5，窗口会被平台钳制。第一版把
        // `width() >= 1400` 写进判据，于是 150% 那次稳定红——判据写的是"屏幕够大"，
        // 不是"DPI 正确"。真正的 DPI 判据在门禁里跨两次运行比（见 p9_gates.py）。
        const bool sane = nav_w > 0 && appbar_h > 0 && w->width() > 0 && w->height() > 0;
        check("P9-12-dpi", sane,
              QString("dpr=%1 size=%2x%3 nav_w=%4 appbar_h=%5 font_px=%6 QT_SCALE_FACTOR=%7")
                      .arg(dpr)
                      .arg(w->width())
                      .arg(w->height())
                      .arg(nav_w)
                      .arg(appbar_h)
                      .arg(font_px)
                      .arg(qEnvironmentVariable("QT_SCALE_FACTOR", "unset")));
        w->close();
        delete w;
    }

    // ---------------------------------------------------------------- P9-14 资源与字体
    {
        const QStringList families = QFontDatabase().families();
        const bool has_icon_font = families.contains(QStringLiteral("ElaAwesome"));
        // qrc 里的图片也要能读：证明 AUTORCC 真的编进了 DLL（不是只有字体）。
        const bool has_resource = QFile::exists(QStringLiteral(":/include/Image/noise.png"));
        check("P9-13-resources", has_icon_font && has_resource,
              QString("ElaAwesome 字体=%1 qrc 图片=%2").arg(has_icon_font).arg(has_resource));
    }

    out() << "\nP9PROBE-SUMMARY pass=" << g_pass << " fail=" << g_fail << " info=" << g_info
          << "\n";
    if (g_fail == 0) {
        out() << "P9_ELA_PROBE_OK\n";
        out().flush();
        return 0;
    }
    out() << "P9_ELA_PROBE_FAILED " << g_fail << "\n";
    out().flush();
    return 1;
}
