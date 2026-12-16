// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 主壳实现（设计 §4）。尺寸与结构逐条对应原型的实测值：
// 顶栏 62px、导航栏 238px（偏离 D-16）、内容区由各页面自己带 padding。

#include "DvaMainWindow.h"

#include <ElaInteractiveCard.h>

#include "SettingsPage.h"
#include "UserAvatar.h"

#include "DvaWidgets.h"
#include "Pages.h"
#include "Strings.h"

#include "ElaContentDialog.h"
#include "ElaIconButton.h"
#include "ElaText.h"
#include "ElaTheme.h"

#include <QAbstractButton>
#include <QCursor>
#include <QFont>
#include <QHBoxLayout>
#include <QLabel>
#include <QStackedWidget>
#include <QWidget>

namespace dva {
namespace ui {
namespace shell {
namespace {

// `[[maybe_unused]]`：目前没有调用点（`build_top_bar()` 在构造函数里被注释掉了，
// 那里的状态点用的是 `DvaStatusDot` 自己的配色）。MSVC 不报"未使用的静态函数"，
// 所以 Windows 侧一直是绿的；GCC 的 `-Wunused-function` + `-Werror` 会直接拦住
// 整个 UI 构建（2026-11-07 麒麟首次 `DVA_BUILD_UI=ON` 构建实测）。
// 保留而不删的理由：它是主题色取值的唯一封装，`build_top_bar()` 一旦启用就会用到；
// 真要删，应当连同 `build_top_bar()` 一起决定，而不是在这里顺手删一半。
[[maybe_unused]] QColor theme_color(ElaThemeType::ThemeColor c)
{
    return eTheme->getThemeColor(eTheme->getThemeMode(), c);
}

} // namespace

DvaMainWindow::DvaMainWindow(ShellContext &ctx, QWidget *parent) : ElaWindow(parent), ctx_(ctx)
{
    setWindowTitle(QStringLiteral("DVA Studio · %1").arg(QString::fromUtf8(str::kPlatform)));

    // 顶栏 62px（原型实测；S0 探针证明 `setAppBarHeight(62)` 生效，偏离 D-8 已关闭）。
    setAppBarHeight(62);
    // 侧栏 238px（原型）；Ela 默认 300（偏离 D-16）。
    setNavigationBarWidth(238);
    // 关闭语义自己接管：点关闭按钮先走 `request_close()`（§4.8.2）。
    setIsDefaultClosed(false);

    build_navigation();
    apply_user_card();
    //build_top_bar();

    connect(this, &ElaWindow::closeButtonClicked, this, [this]() { request_close(); });
    connect(this, &ElaWindow::navigationNodeClicked, this,
            [this](ElaNavigationType::NavigationNodeType, QString nodeKey) {
                for (const RouteSpec &spec :
                     { route_spec(Route::kSourceData), route_spec(Route::kOnlineAnalysis) }) {
                    if (registry_.ela_key(spec.route) == nodeKey) {
                        update_breadcrumb(spec.route);
                        return;
                    }
                }
            });

    // 默认落在源数据页（原型首屏）。
    navigate_to(Route::kSourceData);
}

DvaMainWindow::~DvaMainWindow()
{
    // 页面由 Ela 的栈接管所有权（addPageNode/addCentralWidget 会 reparent），
    // 这里只清指针，**不 delete**——delete 会与栈的析构重复释放。
    pages_.clear();
}

void DvaMainWindow::build_navigation()
{
    const RouteSpec *table = route_table();
    QString category_key;

    for (std::size_t i = 0; i < static_cast<std::size_t>(Route::kCount); ++i) {
        const RouteSpec &spec = table[i];
        QWidget *page = spec.factory(ctx_);
        pages_[spec.route] = page;

        if (!spec.in_navigation) {
            // 工作区：只进页面栈，不注册导航（§4.2）。索引从 1 开始。
            //
            // **`addCentralWidget` 不给控件发 `ElaPageKey`**（它只 `addWidget`，
            // 不像 `addPageNode` 那样走 `_addStackedPage`）。所以这里自己写一个
            // 稳定句柄——用 DVA 的路由键，比随机 UUID 更有用，且能挡住
            // "拿空串去 navigation() 静默无效"这一类错误。
            page->setProperty("ElaPageKey", QLatin1String(spec.key));
            addCentralWidget(page);
            registry_.bind_ela_key(spec.route, page->property("ElaPageKey").toString());
            continue;
        }

        // 分组标题：CategoryNode **挂不了 PageNode**（S0 实测 N-5，返回
        // TargetNodeTypeError）。所以分组与页面都在根级，靠插入顺序形成视觉分组。
        if (category_key.isEmpty()) {
            addCategoryNode(QString::fromUtf8(str::kNavGroupWork), category_key);
        }
        addPageNode(QString::fromUtf8(spec.title_zh), page, spec.icon);
        // Ela 的 pageKey 是随机 UUID 且 addPageNode 不返回它（N-7），只能从属性读。
        registry_.bind_ela_key(spec.route, page->property("ElaPageKey").toString());
    }

    connect_workbench_entry();
}

void DvaMainWindow::connect_workbench_entry()
{
    // 工作区的两个入口。**两个信号此前从未被连接**（2026-11-06 实测）：
    // 在线分析页的"打开工作区"与工作区页的"返回在线分析"点下去什么都不发生，
    // 而用例只直接调 `open_workbench()` / `back_to_online()`，所以测不出来。
    //
    // 用 `findChild` 按页面类型找：页面由路由表工厂创建，`pages_` 里有指针，
    // 但信号声明在具体页面类上（`OnlineAnalysisPage` / `WorkbenchPage`）。
    for (const auto &kv : pages_) {
        if (auto *online = qobject_cast<OnlineAnalysisPage *>(kv.second)) {
            connect(online, &OnlineAnalysisPage::open_workbench_requested, this,
                    [this]() { (void)open_workbench(); });
        } else if (auto *bench = qobject_cast<WorkbenchPage *>(kv.second)) {
            connect(bench, &WorkbenchPage::back_requested, this, [this]() { back_to_online(); });
        }
    }
}

void DvaMainWindow::build_top_bar()
{
    // ---- LeftArea：品牌 + 面包屑
    auto *left = new QWidget();
    auto *left_row = new QHBoxLayout(left);
    left_row->setContentsMargins(6, 0, 6, 0);
    left_row->setSpacing(8);

    auto *brand = new ElaText(QString::fromUtf8(str::kBrand), 16, left);
    // fork 删掉了 ElaText::setIsBold；直接改 QFont 保留 16px 字号与粗体语义。
    QFont brand_font = brand->font();
    brand_font.setBold(true);
    brand->setFont(brand_font);
    left_row->addWidget(brand);

    crumb_ = new ElaText(QStringLiteral("/ %1").arg(QString::fromUtf8(str::kPlatform)), 12, left);
    left_row->addWidget(crumb_);
    setCustomWidget(ElaAppBarType::LeftArea, left, this, QStringLiteral("cursor_over_control"));

    // ---- RightArea：连接状态点 + 文案 + 主题按钮
    auto *right = new QWidget();
    auto *right_row = new QHBoxLayout(right);
    right_row->setContentsMargins(6, 0, 6, 0);
    right_row->setSpacing(8);

    const bool ready = ctx_.service_state() == ServiceState::kReady;
    auto *dot = new DvaStatusDot(ready ? StatusKind::kSuccess : StatusKind::kWarning, right);
    right_row->addWidget(dot);

    status_text_ = new ElaText(
            ctx_.status_text().isEmpty()
                    ? QString::fromUtf8(ready ? str::kServiceConnected : str::kServiceNotAssembled)
                    : ctx_.status_text(),
            12, right);
    right_row->addWidget(status_text_);

    auto *theme_btn = new ElaIconButton(ElaIconType::MoonStars, 14, 28, 28, right);
    theme_btn->setToolTip(QStringLiteral("切换主题"));
    connect(theme_btn, &ElaIconButton::clicked, this, [theme_btn]() {
        // 唯一允许调主题的地方（§5.5）。图的主题联动归 S3 的 IPlotHost。
        const bool dark = eTheme->getThemeMode() == ElaThemeType::Dark;
        eTheme->setThemeMode(dark ? ElaThemeType::Light : ElaThemeType::Dark);
        theme_btn->setAwesome(dark ? ElaIconType::MoonStars : ElaIconType::Sun);
    });
    right_row->addWidget(theme_btn);
    setCustomWidget(ElaAppBarType::RightArea, right, this, QStringLiteral("cursor_over_control"));
}

bool DvaMainWindow::cursor_over_control() const
{
    // Ela 只告诉"光标在这个自定义区里"，不告诉具体控件，所以自己按全局坐标判。
    // 返回 true = 当控件处理（不拖窗）；false = 当标题栏（可拖）。
    const QPoint pos = QCursor::pos();
    for (QAbstractButton *btn : findChildren<QAbstractButton *>()) {
        if (!btn->isVisible()) {
            continue;
        }
        if (QRect(btn->mapToGlobal(QPoint(0, 0)), btn->size()).contains(pos)) {
            return true;
        }
    }
    return false;
}

void DvaMainWindow::update_breadcrumb(Route route)
{
    if (crumb_ == nullptr) {
        return;
    }
    crumb_->setText(QStringLiteral("/ %1 · %2")
                            .arg(QString::fromUtf8(str::kPlatform),
                                 QString::fromUtf8(route_spec(route).title_zh)));
}

void DvaMainWindow::navigate_to(Route route)
{
    const RouteSpec &spec = route_spec(route);
    if (!spec.in_navigation || !registry_.has_ela_key(route)) {
        return;
    }
    // 从工作区回导航页要**两步**（N-4）：只 navigation 时外层还停在附加页。
    if (getCurrentStackIndex() != 0) {
        setCurrentStackIndex(0);
    }
    navigation(registry_.ela_key(route));
    update_breadcrumb(route);
}

int DvaMainWindow::center_stack_index_of(Route route) const
{
    const auto it = pages_.find(route);
    if (it == pages_.end() || it->second == nullptr) {
        return -1;
    }
    QWidget *page = it->second;
    // 页面挂在 Ela 的中央容器栈里（`ElaCentralStackedWidget` 的
    // `getContainerStackedWidget()`）。**按页面反查索引**，不写死数字。
    auto *parent = dynamic_cast<QStackedWidget *>(page->parentWidget());
    if (parent == nullptr) {
        return -1;
    }
    return parent->indexOf(page);
}

bool DvaMainWindow::open_workbench()
{
    if (!registry_.has_ela_key(Route::kWorkbench)) {
        return false;
    }
    // ★ 索引**按页面反查**，不写死。
    //
    // 原先写的是 `setCurrentStackIndex(1)` + 注释"外层索引 1（0 被导航栈占用）"。
    // 那条注释描述的是 **Ela 的另一个栈**（`_centerStackedWidget` 之下：
    // [0] = `_navigationCenterStackedWidget`，[1..] = 附加页）。而
    // `setCurrentStackIndex()` 作用于**中央容器栈本身**，那里 [0] 就是导航栈、
    // 附加页从 [1] 往后追加。
    //
    // 实测（2026-11-06）：中央容器栈是 [0]导航栈 / [1]OnlineAnalysisPage /
    // [2]WorkbenchPage —— 因为 T-UI-022 把在线分析改成了 `addCentralWidget`，
    // 它排在**工作区之前**。于是硬编码的 1 切到了在线分析页，工作区永远出不来。
    // 两个附加页的先后顺序取决于路由表顺序，所以数字一定会漂；按页面反查不会。
    const int index = center_stack_index_of(Route::kWorkbench);
    if (index < 0) {
        return false;
    }
    // **返回值表示"请求被接受"，不是"已经切过去了"**：`setCurrentStackIndex` 内部
    // 是把一条 `ElaWindowStackChangeCommand` 压进撤销栈，切换带 ~500 ms 动画
    // （S0 实测 503–529 ms）。调用方按需等可见性。
    setCurrentStackIndex(index);
    return true;
}

void DvaMainWindow::back_to_online()
{
    // **一次切换**，不是两步。
    //
    // 工作区与在线分析现在都是中央容器栈里的附加页（T-UI-022 之后，
    // `OnlineAnalysisPage` 也从导航挪到了 `addCentralWidget`），所以"返回"是
    // 同一层栈内的兄弟页切换：`setCurrentStackIndex(目标索引)` 一句话。
    //
    // 为什么不能"先回 0 再切"：`ElaWindow::setCurrentStackIndex()` 有一条
    // **同值守卫**——`currentStackIndex == getLastTargetIndex()` 时**直接 return**。
    // 从工作区返回时先调 0、再调 1，两次命令都记进 Ela 的撤销栈，实测结果是
    // 页面停在 0、目标页永远不出现（2026-11-06 实测：`idx=0 期望=1`）。
    // 这跟导航页的两步语义（N-4）不是一回事：那条路要先回外层 0 再让导航栏
    // 去切，因为导航栏只认自己那份栈的 key。
    const int index = center_stack_index_of(Route::kOnlineAnalysis);
    if (index >= 0) {
        setCurrentStackIndex(index);
        update_breadcrumb(Route::kOnlineAnalysis);
        return;
    }
    // 兜底：页面不在中央栈里（理论上不该发生）。按导航页的规矩走两步。
    setCurrentStackIndex(0);
    navigate_to(Route::kOnlineAnalysis);
}

QWidget *DvaMainWindow::page_of(Route route) const
{
    const auto it = pages_.find(route);
    return it == pages_.end() ? nullptr : it->second;
}

void DvaMainWindow::set_task_count_provider(std::function<int()> fn)
{
    task_count_provider_ = std::move(fn);
}

bool DvaMainWindow::request_close()
{
    // §4.8.2 的唯一映射表：无任务 → close()；有任务 → 三选一，**不自动 request**。
    const int active = task_count_provider_ ? task_count_provider_() : 0;
    if (active <= 0) {
        close();
        return true;
    }

    if (close_dialog_ == nullptr) {
        close_dialog_ = new ElaContentDialog(this);
        close_dialog_->setLeftButtonText(QString::fromUtf8(str::kCloseCancel));
        close_dialog_->setMiddleButtonText(QString::fromUtf8(str::kCloseMinimize));
        close_dialog_->setRightButtonText(QString::fromUtf8(str::kCloseStopAndExit));

        connect(close_dialog_, &ElaContentDialog::leftButtonClicked, this,
                [this]() { close_dialog_->close(); });
        connect(close_dialog_, &ElaContentDialog::middleButtonClicked, this, [this]() {
            // 最小化 ≠ 停止：任务继续（§4.8.2）。
            close_dialog_->close();
            showMinimized();
        });
        connect(close_dialog_, &ElaContentDialog::rightButtonClicked, this, [this]() {
            // "停止并退出"才进状态机。S1 没有 ShutdownController 可接（S4 完整版），
            // 所以这里**不假装排空**：关对话框并留一条诊断，等 S4 接上相位。
            close_dialog_->close();
        });
    }
    close_dialog_->show();
    return false;
}

void DvaMainWindow::apply_user_card()
{
    IUserSession *session = ctx_.user_session();
    if (session == nullptr || !session->is_signed_in()) {
        // 未装配 / 未登录：把卡**藏起来**，不留 Ela 的占位。
        //
        // Ela 的默认值是 "Ela Tool" / 作者邮箱——留着等于对用户撒谎，
        // 说"你叫 Ela Tool"。UI 探针不登录，它们走的就是这条分支。
        //
        // 除了隐藏，还要**把文字清空**：控件被藏起来不代表它的文本没被渲染到
        // 别处（截图、辅助功能树、将来某个"导出界面"），留着占位就是留着谎。
        setUserInfoCardTitle(QString());
        setUserInfoCardSubTitle(QString());
        setUserInfoCardVisible(false);
        return;
    }

    const UserInfo who = session->current();
    const QString name = who.display_name.isEmpty() ? who.username : who.display_name;
    setUserInfoCardVisible(true);
    setUserInfoCardTitle(name);
    // 副标题放邮箱：为空时明确写出来，而不是留空——空行看起来像"加载失败"。
    setUserInfoCardSubTitle(who.email.isEmpty() ? QStringLiteral("未设置邮箱") : who.email);
    setUserInfoCardPixmap(user_avatar(who.username));

    // 设置页里还有一张同样的卡。它在**本窗口构造时**就建好了，而登录发生在那之后
    // ——不主动刷一次的话，用户看到的永远是"本次运行没有装配账号会话"
    // （实测截图就是这样）。这条不是可选的：门禁挪到窗口之后，就必须补这次刷新。
    if (auto *settings = findChild<SettingsPage *>()) {
        settings->refresh_user_info();
    }
}

QString DvaMainWindow::nav_user_card_title() const
{
    const auto *card = findChild<ElaInteractiveCard *>();
    return card != nullptr ? card->getTitle() : QString();
}

QString DvaMainWindow::nav_user_card_subtitle() const
{
    const auto *card = findChild<ElaInteractiveCard *>();
    return card != nullptr ? card->getSubTitle() : QString();
}

} // namespace shell
} // namespace ui
} // namespace dva
