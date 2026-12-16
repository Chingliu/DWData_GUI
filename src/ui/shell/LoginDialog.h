// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 登录框（P7-B2 / 用户设计 S2）
//
// ## 它是**主窗口之上的模态框**，不是启动前的独立小窗
//
// 早期版本在"装配完 → 建窗之前"弹这个框，结果是用户先看到一个小对话框、
// 后面什么都没有。现在主窗口先显示出来，登录框盖在它上面——用户能看见
// 自己登录进的是哪个程序。
//
// 但**门禁仍然不在 `DvaMainWindow` 里**（§9.3 的判据没变）：UI 探针直接构造
// 主窗口，模态框一旦写进构造函数，所有探针都会被卡死。顺序由 `main.cpp` 编排。
//
// ## 首登改密是**另一个框**
//
// 登录成功后若 `must_change_password`，`main.cpp` 再弹一个 `ChangePasswordDialog`
// （它拿"刚输入的口令"当旧口令，不再要求重输）。两个模态框串行，比一个框里
// 翻页更容易看懂"现在在做什么"。

#pragma once

#include "UserSession.h"

#include <QDialog>

class QLabel;
class QLineEdit;

namespace dva {
namespace ui {
namespace shell {

class LoginDialog final : public QDialog
{
    Q_OBJECT
public:
    explicit LoginDialog(IUserSession &session, QWidget *parent = nullptr);

    /// 提交登录。成功即 `accept()`（首登改密由调用方另弹一个框）。
    bool attempt_login(const QString &username, const QString &password);

    /// 登录成功时用的口令。首登改密要用它当"旧口令"。
    QString signed_in_password() const { return login_password_; }

    // ---- 测试断言用 ----
    QString error_text() const;

private:
    IUserSession &session_;
    QLineEdit *username_ = nullptr;
    QLineEdit *password_ = nullptr;
    QLabel *error_ = nullptr;
    QString login_password_;
};

} // namespace shell
} // namespace ui
} // namespace dva
