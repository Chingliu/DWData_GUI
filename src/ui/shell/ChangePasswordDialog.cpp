// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 改密对话框的实现（P7-B3）。

#include "ChangePasswordDialog.h"

#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QVBoxLayout>

namespace dva {
namespace ui {
namespace shell {

ChangePasswordDialog::ChangePasswordDialog(IUserSession &session, QWidget *parent)
    : QDialog(parent), session_(session)
{
    setObjectName(QStringLiteral("change_password_dialog"));
    setWindowTitle(QStringLiteral("修改口令"));
    setModal(true);
    setMinimumWidth(320);

    auto *layout = new QVBoxLayout(this);
    auto *form = new QFormLayout();

    old_ = new QLineEdit(this);
    old_->setObjectName(QStringLiteral("change_old"));
    old_->setEchoMode(QLineEdit::Password);
    old_label_ = new QLabel(QStringLiteral("当前口令"), this);
    form->addRow(old_label_, old_);

    fresh_ = new QLineEdit(this);
    fresh_->setObjectName(QStringLiteral("change_new"));
    fresh_->setEchoMode(QLineEdit::Password);
    form->addRow(QStringLiteral("新口令"), fresh_);

    confirm_ = new QLineEdit(this);
    confirm_->setObjectName(QStringLiteral("change_confirm"));
    confirm_->setEchoMode(QLineEdit::Password);
    form->addRow(QStringLiteral("确认新口令"), confirm_);

    error_ = new QLabel(this);
    error_->setObjectName(QStringLiteral("change_password_error"));
    error_->setStyleSheet(QStringLiteral("color:#c0392b;"));
    error_->setWordWrap(true);
    form->addRow(error_);
    layout->addLayout(form);

    auto *buttons = new QHBoxLayout();
    cancel_ = new QPushButton(QStringLiteral("取消"), this);
    cancel_->setObjectName(QStringLiteral("change_cancel"));
    auto *ok = new QPushButton(QStringLiteral("保存"), this);
    ok->setObjectName(QStringLiteral("change_password_submit"));
    ok->setDefault(true);
    buttons->addStretch(1);
    buttons->addWidget(cancel_);
    buttons->addWidget(ok);
    layout->addLayout(buttons);

    connect(cancel_, &QPushButton::clicked, this, &QDialog::reject);
    connect(ok, &QPushButton::clicked, this,
            [this]() { submit(old_->text(), fresh_->text(), confirm_->text()); });
    connect(confirm_, &QLineEdit::returnPressed, this,
            [this]() { submit(old_->text(), fresh_->text(), confirm_->text()); });
}

void ChangePasswordDialog::set_forced(const QString &known_old_password)
{
    forced_ = true;
    known_old_ = known_old_password;
    // 旧口令已经在上一个框里输过了，再要一次是多余的输入。
    old_->setVisible(false);
    if (old_label_ != nullptr) {
        old_label_->setVisible(false);
    }
    // 没有取消：设计 §9.1（R-15）——"先进主界面再说"正是要堵的那条路。
    cancel_->setEnabled(false);
    cancel_->setVisible(false);
    setWindowTitle(QStringLiteral("首次登录：修改口令"));
}

bool ChangePasswordDialog::cancellable() const
{
    return cancel_ != nullptr && cancel_->isEnabled();
}

bool ChangePasswordDialog::submit(const QString &old_password, const QString &new_password,
                                  const QString &confirm)
{
    error_->clear();
    if (new_password != confirm) {
        error_->setText(QStringLiteral("两次输入的新口令不一致"));
        return false;
    }
    const QString current = forced_ ? known_old_ : old_password;
    QString error;
    if (!session_.change_password(current, new_password, &error)) {
        error_->setText(error);
        return false;
    }
    accept();
    return true;
}

QString ChangePasswordDialog::error_text() const
{
    return error_ != nullptr ? error_->text() : QString();
}

} // namespace shell
} // namespace ui
} // namespace dva
