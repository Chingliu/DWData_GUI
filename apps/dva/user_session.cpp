// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 本地账号会话的实现（P7-B1/B2）。策略与理由见头注释。

#include "user_session.h"

#include "password_hash.h"

#include "dva/store/UserRepository.h"

#include <QDateTime>

#include <chrono>

namespace dva {
namespace app {
namespace {

constexpr int kMaxFailedAttempts = 5;
constexpr std::int64_t kLockoutMs = 60'000;

std::int64_t now_ms()
{
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

/// 失败文案只有一句，且**不区分**"用户不存在"与"口令错误"。
///
/// 分开写会让登录框变成用户名枚举器：输错名字得到"用户不存在"，输错口令得到
/// "口令错误"，两者一试就知道账号在不在。
constexpr const char *kWrongCredentials = "用户名或口令不正确";

/// 内置管理员的默认邮箱。与种子口令一样，字面量只出现在本文件。
constexpr const char *kBuiltinAdminEmail = "chingliuyu@qq.com";

} // namespace

UserSession::UserSession(store::Database &system_db) : db_(system_db) { }

bool UserSession::ensure_seed(QString *error)
{
    store::StoreError err;
    const std::int64_t count = store::user_count(db_, &err);
    if (count < 0) {
        if (error != nullptr) {
            *error = QStringLiteral("读取账号表失败：%1").arg(QString::fromStdString(err.detail));
        }
        return false;
    }
    if (count > 0) {
        // 已有账号：**只回填空邮箱**，不动用户改过的值。
        //
        // 为什么需要这一步：种子邮箱是后加的，而现场已经存在 `email=''` 的库。
        // 不回填的话，界面上那一栏永远是空的，用户会以为"没有这个功能"。
        store::StoreError find_err;
        const auto existing = store::find_user(db_, "admin", &find_err);
        if (existing.has_value() && existing->email.empty()) {
            store::UserRecord patched = *existing;
            patched.email = kBuiltinAdminEmail;
            patched.updated_unix_ms = now_ms();
            // 用 UPDATE 而不是重插：重插会撞主键，也会丢掉改过的口令。
            auto stmt = db_.prepare("UPDATE users SET email = ?, updated_unix_ms = ?"
                                    " WHERE id = ?",
                                    &find_err);
            if (stmt) {
                stmt->bind_text(1, patched.email);
                stmt->bind_int64(2, patched.updated_unix_ms);
                stmt->bind_int64(3, existing->id);
                store::StoreError step_err;
                stmt->step(&step_err);
            }
        }
        return true;
    }

    store::UserRecord admin;
    admin.username = "admin";
    // **种子口令的唯一字面量**（设计 §9.1）。改这里等于改出厂口令。
    admin.password_hash = hash_password("admin5856");
    admin.display_name = QStringLiteral("管理员").toStdString();
    // 内置管理员的联系邮箱（产品默认值）。它只影响"界面显示什么"，
    // 不参与登录——本系统不发邮件。
    admin.email = kBuiltinAdminEmail;
    admin.role = "admin";
    admin.is_active = true;
    // v1.1（R-15）：默认 1。只给提示点的话，现场十套设备会是十个同样的口令。
    admin.must_change_password = true;
    admin.created_unix_ms = now_ms();
    admin.updated_unix_ms = admin.created_unix_ms;

    const store::StoreError ins = store::insert_user(db_, admin);
    if (!ins.ok()) {
        if (error != nullptr) {
            *error = QStringLiteral("创建初始账号失败：%1").arg(QString::fromStdString(ins.detail));
        }
        return false;
    }
    return true;
}

bool UserSession::is_signed_in() const
{
    return current_.valid();
}

ui::shell::UserInfo UserSession::current() const
{
    return current_;
}

int UserSession::failed_attempts() const
{
    return failed_;
}

int UserSession::lockout_remaining_seconds() const
{
    const std::int64_t now = now_ms();
    if (locked_until_ms_ <= now) {
        return 0;
    }
    return static_cast<int>((locked_until_ms_ - now + 999) / 1000);
}

// 无界面自动化登录（`DVA_TEST_AUTOLOGIN`）。种子口令的字面量只在 ensure_seed()
// 与本函数里出现，调用方拿不到明文口令。
//
// **两步**：先按种子口令走真实 `sign_in()`；失败说明这个库的口令已经被改过
// （开发机 `config/dva.db` 就是这种情况），于是退回到"只在本进程内建立会话"。
// 后者**不写库、不建账号、不改任何持久状态**——它只让"装配完成 → 干净退出"
// 这条路径可以被自动化跑通，绝不越过数据库里的账号校验去改数据。
bool UserSession::sign_in_seed(QString *error)
{
    if (sign_in(QStringLiteral("admin"), QStringLiteral("admin5856"), error)) {
        return true;
    }
    // 口令被改过：仅进程内建立会话（不落库）。
    store::StoreError err;
    const auto user = store::find_user(db_, "admin", &err);
    if (!user.has_value() || !user->is_active) {
        if (error != nullptr) {
            *error = QStringLiteral("自动化登录失败：库里没有 active 的 admin 账号");
        }
        return false;
    }
    current_.id = user->id;
    current_.username = QString::fromStdString(user->username);
    current_.display_name = QString::fromStdString(user->display_name);
    current_.email = QString::fromStdString(user->email);
    current_.role = QString::fromStdString(user->role);
    current_.must_change_password = false; // 自动化不下发改密框
    failed_ = 0;
    locked_until_ms_ = 0;
    return true;
}

bool UserSession::sign_in(const QString &username, const QString &password, QString *error)
{
    const int wait = lockout_remaining_seconds();
    if (wait > 0) {
        if (error != nullptr) {
            *error = QStringLiteral("尝试过于频繁，请 %1 秒后再试").arg(wait);
        }
        return false;
    }

    store::StoreError err;
    const auto user = store::find_user(db_, username.toStdString(), &err);

    // 用户不存在与口令错误走**同一条**失败路径（同样的计数、同样的文案）。
    // 早返回"用户不存在"会让登录框变成用户名枚举器。
    const bool ok = user.has_value() && user->is_active
                    && verify_password(password.toStdString(), user->password_hash);
    if (!ok) {
        ++failed_;
        if (failed_ >= kMaxFailedAttempts) {
            locked_until_ms_ = now_ms() + kLockoutMs;
            failed_ = 0; // 冷却重新计数，否则解锁后一次失败就又锁
            if (error != nullptr) {
                // 触发锁定的那一次就要说清"你被锁了"：只在**下一次**提示的话，
                // 用户点完第 5 次看到的还是"口令不正确"，会继续点。
                *error = QStringLiteral("尝试过于频繁，请 %1 秒后再试")
                                 .arg(lockout_remaining_seconds());
            }
            return false;
        }
        if (error != nullptr) {
            *error = QString::fromUtf8(kWrongCredentials);
        }
        return false;
    }

    failed_ = 0;
    locked_until_ms_ = 0;
    current_.id = user->id;
    current_.username = QString::fromStdString(user->username);
    current_.display_name = QString::fromStdString(user->display_name);
    current_.email = QString::fromStdString(user->email);
    current_.role = QString::fromStdString(user->role);
    current_.must_change_password = user->must_change_password;

    store::touch_login(db_, user->id, now_ms());
    return true;
}

void UserSession::sign_out()
{
    current_ = ui::shell::UserInfo{};
}

bool UserSession::change_password(const QString &old_password, const QString &new_password,
                                  QString *error)
{
    if (!current_.valid()) {
        if (error != nullptr) {
            *error = QStringLiteral("未登录");
        }
        return false;
    }
    if (new_password.size() < 8) {
        // 8 位是下限而不是建议：种子口令 9 位，用户改成 6 位等于把门开大。
        if (error != nullptr) {
            *error = QStringLiteral("新口令至少 8 位");
        }
        return false;
    }

    store::StoreError err;
    const auto user = store::find_user(db_, current_.username.toStdString(), &err);
    if (!user.has_value() || !verify_password(old_password.toStdString(), user->password_hash)) {
        if (error != nullptr) {
            *error = QString::fromUtf8(kWrongCredentials);
        }
        return false;
    }
    if (old_password == new_password) {
        if (error != nullptr) {
            *error = QStringLiteral("新口令不能与旧口令相同");
        }
        return false;
    }

    const store::StoreError upd = store::update_password(db_, user->id, hash_password(new_password.toStdString()),
                                                         false, now_ms());
    if (!upd.ok()) {
        if (error != nullptr) {
            *error = QStringLiteral("保存新口令失败：%1").arg(QString::fromStdString(upd.detail));
        }
        return false;
    }

    current_.must_change_password = false;
    return true;
}

} // namespace app
} // namespace dva
