// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 本地账号与登录门禁（P7-B1/B2 判据）
//
// ## 这条用例防什么
//
// 登录最容易做成"能登进去就行"：口令错了提示一下、登进去就完事。但设计里
// 有四条**必须靠制造异常才能证明**的判据：
//
//   ① **PBKDF2 向量**：`P="passwd", S="salt", c=1, dkLen=64` 必须逐字节等于
//      RFC 7914 §11 的值。不钉这条，"我们算的是 PBKDF2"就只是自称。
//   ② **种子唯一**：`Admin` 与 `admin` 是同一个账号（`COLLATE NOCASE`）；
//      非 ASCII 用户名被 CHECK 拒绝。
//   ③ **首登强制改密**：登录成功后进改密页且**不能取消**；改完才能进主界面。
//   ④ **节流**：连续 5 次失败后进入冷却，且**文案不区分**用户是否存在。
//
// ## DVA_MUTATION（改哪一行会红）
//
//   * 种子 `must_change_password` 改回 0 → ③ 红；
//   * `sign_in` 里早返回"用户不存在" → ④ 的文案一致性红；
//   * 去掉 `COLLATE NOCASE`（DDL）→ ② 红。

#include "ChangePasswordDialog.h"
#include "LoginDialog.h"
#include "UserSession.h"

#include "user_session.h"

#include "password_hash.h"

#include "dva/store/Database.h"
#include "dva/store/Migration.h"
#include "dva/store/Schema.h"
#include "dva/store/UserRepository.h"

#include "ElaApplication.h"

#include <QApplication>
#include <QString>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>

namespace fs = std::filesystem;
using namespace dva;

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

std::string to_hex(const std::string &bytes)
{
    static const char *digits = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (unsigned char c : bytes) {
        out.push_back(digits[c >> 4]);
        out.push_back(digits[c & 0x0f]);
    }
    return out;
}

struct TempDir
{
    fs::path path;
    TempDir()
    {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path()
                / ("dva_p7_login_" + std::to_string(static_cast<long long>(stamp)));
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path, ec);
    }
    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

} // namespace

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    ElaApplication::getInstance()->init();

    // ---- ① PBKDF2 向量（RFC 7914 §11，PBKDF2 部分）------------------------
    {
        const std::string got = app::pbkdf2_sha256("passwd", "salt", 1, 64);
        const std::string want = "55ac046e56e3089fec1691c22544b605f94185216dde0465e68b9d57c20dacbc"
                                 "49ca9cccf179b645991664b39d77ef317c71b845b1e30bd509112041d3a19783";
        check(to_hex(got) == want, "pbkdf2: RFC 7914 §11 向量逐字节相等");
    }

    TempDir tmp;
    const std::string db_path = (tmp.path / "dva.db").string();
    store::StoreError err;
    auto db =
            store::Database::open(db_path, store::OpenMode::kReadWrite, store::OpenOptions{}, &err);
    check(db != nullptr, "open: 建系统库");
    if (!db) {
        return 1;
    }
    store::migrate(*db, store::system_migrations(), &err);
    check(err.ok(), "migrate: 系统库迁移");

    // ---- ② 种子 + 唯一性 --------------------------------------------------
    {
        app::UserSession session(*db);
        QString error;
        check(session.ensure_seed(&error), "seed: 空库应插入种子账号");
        check(store::user_count(*db, &err) == 1, "seed: 应有 1 个账号");

        QString again;
        check(session.ensure_seed(&again), "seed: 幂等（再跑不报错）");
        check(store::user_count(*db, &err) == 1, "seed: 再跑仍是 1 个（不重复插入）");

        const auto admin = store::find_user(*db, "admin", &err);
        check(admin.has_value(), "seed: 能查到 admin");
        if (admin) {
            check(admin->must_change_password, "seed: must_change_password 必须为 1（R-15）");
            check(admin->role == "admin", "seed: 角色是 admin");
        }

        // `Admin` 与 `admin` 是同一个账号（COLLATE NOCASE）。
        store::UserRecord dup;
        dup.username = "Admin";
        dup.password_hash = app::hash_password("whatever123");
        dup.created_unix_ms = 1;
        dup.updated_unix_ms = 1;
        check(store::insert_user(*db, dup).code == store::code::kConstraint,
              "unique: `Admin` 撞 `admin`（NOCASE 生效）");

        // 非 ASCII 用户名被 CHECK 拒绝。
        store::UserRecord bad;
        bad.username = "张三";
        bad.password_hash = app::hash_password("whatever123");
        bad.created_unix_ms = 1;
        bad.updated_unix_ms = 1;
        check(!store::insert_user(*db, bad).ok(), "check: 非 ASCII 用户名被拒");
    }

    // ---- ③④ 登录 / 节流 / 首登改密 ----------------------------------------
    {
        app::UserSession session(*db);
        ui::shell::LoginDialog dialog(session);

        // 错口令：同一句文案，不区分用户是否存在。
        check(!dialog.attempt_login(QStringLiteral("admin"), QStringLiteral("wrong")),
              "login: 错口令应失败");
        const QString wrong_user_msg = dialog.error_text();
        check(!dialog.attempt_login(QStringLiteral("nobody"), QStringLiteral("wrong")),
              "login: 不存在的用户应失败");
        check(dialog.error_text() == wrong_user_msg,
              "login: 两种失败的文案必须一致（不泄露账号是否存在）");

        // 再错 3 次 → 累计 5 次，进入冷却。
        dialog.attempt_login(QStringLiteral("admin"), QStringLiteral("x1"));
        dialog.attempt_login(QStringLiteral("admin"), QStringLiteral("x2"));
        dialog.attempt_login(QStringLiteral("admin"), QStringLiteral("x3"));
        check(session.lockout_remaining_seconds() > 0, "throttle: 5 次失败后进入冷却");
        check(dialog.error_text().contains(QStringLiteral("秒")),
              "throttle: 冷却期的文案要说明还要等多久");

        // 冷却期内即使口令正确也不放行。
        check(!dialog.attempt_login(QStringLiteral("admin"), QStringLiteral("admin5856")),
              "throttle: 冷却期内正确口令也不放行");
    }

    // ---- 新会话（等价于"冷却结束/重启"）：登录框 + 强制改密框 -------------
    //
    // 现在流程是**两个模态框**：登录框成功后关闭，再由 `main.cpp` 弹改密框。
    // 所以这里分两段断言——登录框只管登录，改密框只管改密。
    {
        app::UserSession session(*db);
        ui::shell::LoginDialog login(session);

        check(login.attempt_login(QStringLiteral("admin"), QStringLiteral("admin5856")),
              "login: 正确口令应成功");
        check(login.result() == QDialog::Accepted, "login: 成功后登录框应关闭");
        check(login.signed_in_password() == QStringLiteral("admin5856"),
              "login: 应记住登录用的口令（改密框要用它当旧口令）");
        check(session.current().must_change_password, "first-login: 会话应标记必须改密");

        ui::shell::ChangePasswordDialog change(session);
        change.set_forced(login.signed_in_password());
        check(change.is_forced(), "first-login: 应处于强制改密模式");
        check(!change.cancellable(), "first-login: 强制改密**不能取消**");

        check(!change.submit(QString(), QStringLiteral("newpass123"), QStringLiteral("newpass124")),
              "change: 两次不一致应失败");
        check(!change.submit(QString(), QStringLiteral("short"), QStringLiteral("short")),
              "change: 少于 8 位应失败");

        check(change.submit(QString(), QStringLiteral("newpass123"), QStringLiteral("newpass123")),
              "change: 合法新口令应成功（不要求重输旧口令）");
        check(change.result() == QDialog::Accepted, "change: 成功后应关闭");
    }

    // ---- 重启后：旧口令失效、新口令生效 -----------------------------------
    {
        auto db2 = store::Database::open(db_path, store::OpenMode::kReadWrite, store::OpenOptions{},
                                         &err);
        check(db2 != nullptr, "restart: 重开系统库");
        if (db2) {
            app::UserSession session(*db2);
            check(!session.sign_in(QStringLiteral("admin"), QStringLiteral("admin5856"), nullptr),
                  "restart: 旧口令必须失效");
            check(session.sign_in(QStringLiteral("admin"), QStringLiteral("newpass123"), nullptr),
                  "restart: 新口令应生效");
            check(!session.current().must_change_password,
                  "restart: 改过密之后 must_change_password 应为 0");
        }
    }

    std::printf("%s: %d 条失败\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
