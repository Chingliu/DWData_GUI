// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 用户卡与改密入口（P7-B3 判据）
//
// ## 这条用例防什么
//
// 用户卡最容易做成"界面上有字"：自拼两个 `QLabel`，写死"管理员"，看起来对。
// 设计 §11 B3 的判据特意点名 `ElaInteractiveCard::getTitle()/getSubTitle()`——
// 读**控件自己的属性**，而不是"页面上有某段文字"。区别在于：写死常量也能让
// "页面上有字"通过，但过不了"标题等于当前用户"。
//
// 三条断言对应三种真实状态：
//   ① 已登录 → 标题是显示名、副标题含用户名与角色；
//   ② 会话在但未登录 → "未登录"（不是空名字）；
//   ③ 根本没装配会话（UI 探针就是这样）→ 也说"未登录"，且不崩。
//
// ## DVA_MUTATION（改哪一行会红）
//
//   * 注释掉 `user_card_->setTitle(name)` → ① 红（标题会是空的）；
//   * 把标题写成常量 "管理员" → ① 红（显示名不是管理员时对不上）。

#include "SettingsPage.h"
#include "ShellContext.h"
#include "UserSession.h"

#include "ChangePasswordDialog.h"

#include <ElaInteractiveCard.h>
#include "DvaMainWindow.h"
#include "SettingsPage.h"

#include "ElaApplication.h"

#include <QApplication>
#include <QString>

#include <cstdio>
#include <string>

namespace {

int g_failures = 0;

void check(bool ok, const char *what, const std::string &detail = std::string())
{
    if (!ok) {
        std::printf("[FAIL] %s%s%s\n", what, detail.empty() ? "" : " —— ", detail.c_str());
        ++g_failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

/// 脚本化会话：不碰数据库，只回答"我是谁"。
class FakeSession final : public dva::ui::shell::IUserSession
{
public:
    FakeSession(bool signed_in, dva::ui::shell::UserInfo who)
        : signed_in_(signed_in), who_(std::move(who))
    {
    }

    bool is_signed_in() const override { return signed_in_; }
    dva::ui::shell::UserInfo current() const override { return who_; }

    bool sign_in(const QString &, const QString &, QString *error) override
    {
        if (error != nullptr) {
            *error = QStringLiteral("脚本化会话不处理登录");
        }
        return false;
    }
    void sign_out() override { signed_in_ = false; }

    bool change_password(const QString &old_password, const QString &new_password,
                         QString *error) override
    {
        if (old_password != QStringLiteral("oldpass123")) {
            if (error != nullptr) {
                *error = QStringLiteral("用户名或口令不正确");
            }
            return false;
        }
        if (new_password.size() < 8) {
            if (error != nullptr) {
                *error = QStringLiteral("新口令至少 8 位");
            }
            return false;
        }
        last_new_password_ = new_password;
        return true;
    }

    int failed_attempts() const override { return 0; }

    QString last_new_password_;

private:
    bool signed_in_;
    dva::ui::shell::UserInfo who_;
};

} // namespace

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    ElaApplication::getInstance()->init();

    // ---- ① 已登录：标题 = 显示名，副标题含用户名与角色 --------------------
    {
        dva::ui::shell::UserInfo who;
        who.id = 7;
        who.username = QStringLiteral("zhang");
        who.display_name = QStringLiteral("张三");
        who.role = QStringLiteral("admin");
        FakeSession session(true, who);

        dva::ui::shell::ShellContext ctx;
        ctx.set_user_session(&session);
        dva::ui::shell::SettingsPage page(ctx);

        check(page.user_card_title() == QStringLiteral("张三"), "card: 标题应为当前用户的显示名");
        check(page.user_card_subtitle().contains(QStringLiteral("zhang")),
              "card: 副标题应含用户名");
        check(page.user_card_subtitle().contains(QStringLiteral("管理员")),
              "card: 副标题应含角色（admin → 管理员）");

        // 头像：设置页这张卡也要有（不能只有导航栏那张有）。
        auto *card = page.findChild<ElaInteractiveCard *>();
        check(card != nullptr, "card: 应能找到 ElaInteractiveCard");
        if (card != nullptr) {
            check(!card->getCardPixmap().isNull(), "card: 左侧头像不应为空");
        }
    }

    // ---- 普通用户的角色文案 -----------------------------------------------
    {
        dva::ui::shell::UserInfo who;
        who.id = 8;
        who.username = QStringLiteral("li");
        who.display_name = QString();
        who.role = QStringLiteral("user");
        FakeSession session(true, who);

        dva::ui::shell::ShellContext ctx;
        ctx.set_user_session(&session);
        dva::ui::shell::SettingsPage page(ctx);

        check(page.user_card_title() == QStringLiteral("li"),
              "card: 没有显示名时退回用户名（不是空标题）");
        check(page.user_card_subtitle().contains(QStringLiteral("普通用户")),
              "card: 副标题应含角色（user → 普通用户）");
    }

    // ---- ② 会话在但未登录 -------------------------------------------------
    {
        FakeSession session(false, {});
        dva::ui::shell::ShellContext ctx;
        ctx.set_user_session(&session);
        dva::ui::shell::SettingsPage page(ctx);

        check(page.user_card_title() == QStringLiteral("未登录"), "card: 未登录时标题应说明");
    }

    // ---- ③ 根本没装配会话 -------------------------------------------------
    {
        dva::ui::shell::ShellContext ctx; // 不设 session
        dva::ui::shell::SettingsPage page(ctx);
        check(page.user_card_title() == QStringLiteral("未登录"),
              "card: 没有会话时也不能崩，标题仍是未登录");
    }

    // ---- ④ 改密对话框：旧口令错 → 留在原地；对了 → 接受 -------------------
    {
        dva::ui::shell::UserInfo who;
        who.id = 9;
        who.username = QStringLiteral("wang");
        who.role = QStringLiteral("user");
        FakeSession session(true, who);
        dva::ui::shell::ChangePasswordDialog dialog(session);

        check(!dialog.submit(QStringLiteral("wrong"), QStringLiteral("newpass123"),
                             QStringLiteral("newpass123")),
              "change: 旧口令错应失败");
        check(dialog.error_text().contains(QStringLiteral("不正确")), "change: 失败要有可读的原因");
        check(dialog.result() != QDialog::Accepted, "change: 失败时不能关闭对话框");

        check(!dialog.submit(QStringLiteral("oldpass123"), QStringLiteral("short"),
                             QStringLiteral("short")),
              "change: 太短应失败");
        check(!dialog.submit(QStringLiteral("oldpass123"), QStringLiteral("newpass123"),
                             QStringLiteral("newpass124")),
              "change: 两次不一致应失败");

        check(dialog.submit(QStringLiteral("oldpass123"), QStringLiteral("newpass123"),
                            QStringLiteral("newpass123")),
              "change: 合法改密应成功");
        check(dialog.result() == QDialog::Accepted, "change: 成功后应关闭对话框");
    }

    // ---- ⑤ 左侧导航栏的用户卡（截图里那块 "Ela Tool"）----------------------
    //
    // Ela 的默认值是原型作者的名字与邮箱。不覆盖的话，用户看到的是别人的身份。
    {
        dva::ui::shell::UserInfo who;
        who.id = 1;
        who.username = QStringLiteral("admin");
        who.display_name = QStringLiteral("管理员");
        who.email = QStringLiteral("chingliuyu@qq.com");
        who.role = QStringLiteral("admin");
        FakeSession session(true, who);

        dva::ui::shell::ShellContext ctx;
        ctx.set_service_state(dva::ui::shell::ServiceState::kNotAssembled);
        ctx.set_user_session(&session);
        dva::ui::shell::DvaMainWindow window(ctx);

        check(window.nav_user_card_title() == QStringLiteral("管理员"),
              "nav: 标题应为显示名（不是 Ela 的 \"Ela Tool\"）");
        check(window.nav_user_card_subtitle() == QStringLiteral("chingliuyu@qq.com"),
              "nav: 副标题应为邮箱（不是 Ela 的默认邮箱）");
    }

    // ---- ⑥ 没有会话时不许留 Ela 的占位 -------------------------------------
    {
        dva::ui::shell::ShellContext ctx;
        ctx.set_service_state(dva::ui::shell::ServiceState::kNotAssembled);
        dva::ui::shell::DvaMainWindow window(ctx);
        check(window.nav_user_card_title().isEmpty(),
              "nav: 没有会话时标题必须清空（不留 \"Ela Tool\"）");
    }

    // ---- ⑦ 登录发生在建窗之后：设置页的卡必须跟着刷新 ----------------------
    //
    // 这条是**实测缺陷的回归**：`main.cpp` 先建窗、再登录，而设置页在窗口构造时
    // 就建好了——那时会话还是空的。没人补刷的话，界面上永远是
    // "本次运行没有装配账号会话"（截图就是这样），而导航栏那张却是对的。
    {
        dva::ui::shell::ShellContext ctx;
        ctx.set_service_state(dva::ui::shell::ServiceState::kNotAssembled);
        dva::ui::shell::DvaMainWindow window(ctx);

        auto *page = window.findChild<dva::ui::shell::SettingsPage *>();
        check(page != nullptr, "late: 应能找到设置页");
        if (page != nullptr) {
            check(page->user_card_title() == QStringLiteral("未登录"),
                  "late: 登录前设置页应显示未登录");

            dva::ui::shell::UserInfo who;
            who.id = 1;
            who.username = QStringLiteral("admin");
            who.display_name = QStringLiteral("管理员");
            who.email = QStringLiteral("chingliuyu@qq.com");
            who.role = QStringLiteral("admin");
            FakeSession session(true, who);

            // 模拟 `main.cpp` 的顺序：会话挂上去之后调一次 apply_user_card()。
            ctx.set_user_session(&session);
            window.apply_user_card();

            check(page->user_card_title() == QStringLiteral("管理员"),
                  "late: 登录后设置页的卡必须刷新（不能停在未登录）");
            // 设置页的副标题是「用户名 · 角色」，邮箱在导航栏那张卡上——
            // 两张卡的副标题**故意不同**：设置页回答"我是谁、有什么权限"，
            // 导航栏回答"我的联系邮箱是什么"。
            check(page->user_card_subtitle().contains(QStringLiteral("admin"))
                          && page->user_card_subtitle().contains(QStringLiteral("管理员")),
                  "late: 登录后设置页副标题应变成「用户名 · 角色」");
        }
    }

    std::printf("%s: %d 条失败\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
