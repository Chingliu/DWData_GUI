// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 当前用户会话的窄接口（P7-B2）。
//
// ## 为什么接口在 ui_shell、实现在 apps
//
// 壳层要显示"当前是谁"，但不该知道口令怎么算、库在哪。实现
// （`apps/dva/user_session.cpp`）拿着系统库与 PBKDF2；壳层只拿 `UserInfo`。
//
// ## 为什么 `sign_in` 把错误文案当返回值
//
// 登录失败的原因**不能细分**（用户不存在 vs 口令错误——区分开等于告诉攻击者
// 哪些用户名有效），但**必须能显示**。所以接口给一句已经可以上屏的中文，
// 而不是一个枚举让每个调用点各写一遍文案。
//
// 这条与"节流"配合：连错 5 次之后同一句文案会变成"请 N 秒后再试"——
// 那句话是**唯一**允许泄露的信息，因为它不区分账号存在与否。

#pragma once

#include <QString>

namespace dva {
namespace ui {
namespace shell {

struct UserInfo
{
    qint64 id = 0;
    QString username;
    QString display_name;
    QString email;
    QString role; ///< "admin" / "user"
    bool must_change_password = false;

    bool valid() const { return id > 0; }
};

class IUserSession
{
public:
    virtual ~IUserSession() = default;

    virtual bool is_signed_in() const = 0;
    virtual UserInfo current() const = 0;

    /// 校验并登录。失败时 `error` 是可直接上屏的中文。
    virtual bool sign_in(const QString &username, const QString &password, QString *error) = 0;

    virtual void sign_out() = 0;

    /// 改密（用户设计 S2）。成功后 `must_change_password` 清零。
    virtual bool change_password(const QString &old_password, const QString &new_password,
                                 QString *error) = 0;

    /// 连续失败次数（测试与诊断用；界面上不显示）。
    virtual int failed_attempts() const = 0;
};

} // namespace shell
} // namespace ui
} // namespace dva
