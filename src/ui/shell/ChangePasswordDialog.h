// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 改密对话框（P7-B3 / 用户设计 S2）
//
// ## 为什么不复用登录框
//
// 登录框的改密页拿"刚登录时输入的口令"当旧口令（`LoginDialog::login_password_`），
// 那在登录流程里是对的。但用户**已经登录之后**再改密，旧口令必须重新输入——
// 会话里不留明文。两个场景的输入项不同，硬塞进一个对话框会让登录流程多一个
// 永远不显示的输入框。
//
// ## 为什么错了不关窗
//
// 改密失败（旧口令不对 / 太短 / 两次不一致）必须留在原地让用户改。
// 关掉再重开等于把已输入的内容丢掉，而这条路上用户已经烦了一次。

#pragma once

#include "UserSession.h"

#include <QDialog>

class QLabel;
class QLineEdit;
class QPushButton;

namespace dva {
namespace ui {
namespace shell {

class ChangePasswordDialog final : public QDialog
{
    Q_OBJECT
public:
    explicit ChangePasswordDialog(IUserSession &session, QWidget *parent = nullptr);

    /// 首登强制改密：**不再要求重输旧口令**（刚在登录框里输过），
    /// 并且**去掉取消按钮**——改完才能进主界面（§9.1 R-15）。
    ///
    /// `known_old_password` 来自 `LoginDialog::signed_in_password()`。
    /// 会话里不留明文，所以口令只能从登录框带过来。
    void set_forced(const QString &known_old_password);

    /// 是否处于强制改密模式（测试用）。
    bool is_forced() const { return forced_; }
    /// 强制模式下"取消"是否可用（必须为 false）。
    bool cancellable() const;

    /// 提交。成功后关闭对话框（`accept`）。
    bool submit(const QString &old_password, const QString &new_password, const QString &confirm);

    // ---- 测试断言用 ----
    QString error_text() const;

private:
    IUserSession &session_;
    QLineEdit *old_ = nullptr;
    QLineEdit *fresh_ = nullptr;
    QLineEdit *confirm_ = nullptr;
    QLabel *error_ = nullptr;
    QLabel *old_label_ = nullptr;
    QPushButton *cancel_ = nullptr;
    QString known_old_;
    bool forced_ = false;
};

} // namespace shell
} // namespace ui
} // namespace dva
