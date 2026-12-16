// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 登录框的实现（P7-B2）。设计取舍见头注释。

#include "LoginDialog.h"

#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QVBoxLayout>

namespace dva {
namespace ui {
namespace shell {

LoginDialog::LoginDialog(IUserSession &session, QWidget *parent)
    : QDialog(parent), session_(session)
{
    setObjectName(QStringLiteral("login_dialog"));
    setWindowTitle(QStringLiteral("登录 — 传动链振动分析"));
    setModal(true);
    setMinimumWidth(380);

    auto *layout = new QVBoxLayout(this);

    auto *intro = new QLabel(QStringLiteral("请登录后使用。初始账号 admin / admin5856。"), this);
    intro->setWordWrap(true);
    layout->addWidget(intro);

    auto *form = new QFormLayout();
    username_ = new QLineEdit(this);
    username_->setObjectName(QStringLiteral("login_username"));
    username_->setPlaceholderText(QStringLiteral("用户名"));
    form->addRow(QStringLiteral("用户名"), username_);

    password_ = new QLineEdit(this);
    password_->setObjectName(QStringLiteral("login_password"));
    password_->setEchoMode(QLineEdit::Password);
    password_->setPlaceholderText(QStringLiteral("口令"));
    form->addRow(QStringLiteral("口令"), password_);

    error_ = new QLabel(this);
    error_->setObjectName(QStringLiteral("login_error"));
    error_->setStyleSheet(QStringLiteral("color:#c0392b;"));
    error_->setWordWrap(true);
    form->addRow(error_);
    layout->addLayout(form);

    auto *buttons = new QHBoxLayout();
    auto *cancel = new QPushButton(QStringLiteral("退出"), this);
    cancel->setObjectName(QStringLiteral("login_cancel"));
    auto *submit = new QPushButton(QStringLiteral("登录"), this);
    submit->setObjectName(QStringLiteral("login_submit"));
    submit->setDefault(true);
    buttons->addStretch(1);
    buttons->addWidget(cancel);
    buttons->addWidget(submit);
    layout->addLayout(buttons);

    connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
    connect(submit, &QPushButton::clicked, this,
            [this]() { attempt_login(username_->text(), password_->text()); });
    // 口令框里回车即提交：这是最自然的动作，不该"没反应"。
    connect(password_, &QLineEdit::returnPressed, this,
            [this]() { attempt_login(username_->text(), password_->text()); });

    username_->setFocus();
}

bool LoginDialog::attempt_login(const QString &username, const QString &password)
{
    error_->clear();
    QString error;
    if (!session_.sign_in(username, password, &error)) {
        error_->setText(error);
        return false;
    }

    // 记住口令：首登改密要用它当"旧口令"（会话里不留明文，所以由这里带过去）。
    login_password_ = password;
    accept();
    return true;
}

QString LoginDialog::error_text() const
{
    return error_ != nullptr ? error_->text() : QString();
}

} // namespace shell
} // namespace ui
} // namespace dva
