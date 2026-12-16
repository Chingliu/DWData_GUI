// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 本地账号的实现（P7-B1）。规则见头注释。

#include "dva/store/UserRepository.h"

#include <utility>

namespace dva {
namespace store {
namespace {

StoreError fail(const char *code_value, std::string detail)
{
    StoreError err;
    err.code = code_value;
    err.detail = std::move(detail);
    return err;
}

UserRecord read_row(Statement &stmt)
{
    UserRecord u;
    u.id = stmt.column_int64(0);
    u.username = stmt.column_text(1);
    u.email = stmt.column_text(2);
    u.display_name = stmt.column_text(3);
    u.password_hash = stmt.column_text(4);
    u.role = stmt.column_text(5);
    u.is_active = stmt.column_int64(6) != 0;
    u.must_change_password = stmt.column_int64(7) != 0;
    u.created_unix_ms = stmt.column_int64(8);
    u.updated_unix_ms = stmt.column_int64(9);
    u.last_login_unix_ms = stmt.column_int64(10);
    return u;
}

const char *kSelectColumns =
        "SELECT id, username, email, display_name, password_hash, role, is_active,"
        " must_change_password, created_unix_ms, updated_unix_ms, last_login_unix_ms FROM users";

} // namespace

std::optional<UserRecord> find_user(Database &db, const std::string &username, StoreError *err)
{
    if (err != nullptr) {
        err->clear();
    }
    auto stmt = db.prepare(std::string(kSelectColumns) + " WHERE username = ?", err);
    if (!stmt) {
        return std::nullopt;
    }
    stmt->bind_text(1, username);
    StoreError step_err;
    if (!stmt->step(&step_err)) {
        if (!step_err.ok() && err != nullptr) {
            *err = step_err;
        }
        return std::nullopt;
    }
    return read_row(*stmt);
}

std::int64_t user_count(Database &db, StoreError *err)
{
    auto stmt = db.prepare("SELECT COUNT(*) FROM users", err);
    if (!stmt) {
        return -1;
    }
    StoreError step_err;
    if (!stmt->step(&step_err)) {
        if (!step_err.ok() && err != nullptr) {
            *err = step_err;
        }
        return -1;
    }
    return stmt->column_int64(0);
}

StoreError insert_user(Database &db, const UserRecord &user)
{
    if (user.username.empty()) {
        return fail(code::kMisuse, "insert_user: username must not be empty");
    }
    if (user.password_hash.empty()) {
        return fail(code::kMisuse, "insert_user: password_hash must not be empty");
    }

    StoreError err;
    auto stmt = db.prepare(
            "INSERT INTO users(username, email, display_name, password_hash, role, is_active,"
            " must_change_password, created_unix_ms, updated_unix_ms, last_login_unix_ms)"
            " VALUES(?,?,?,?,?,?,?,?,?,?)",
            &err);
    if (!stmt) {
        return err;
    }
    stmt->bind_text(1, user.username);
    stmt->bind_text(2, user.email);
    stmt->bind_text(3, user.display_name);
    stmt->bind_text(4, user.password_hash);
    stmt->bind_text(5, user.role);
    stmt->bind_int64(6, user.is_active ? 1 : 0);
    stmt->bind_int64(7, user.must_change_password ? 1 : 0);
    stmt->bind_int64(8, user.created_unix_ms);
    stmt->bind_int64(9, user.updated_unix_ms);
    stmt->bind_int64(10, user.last_login_unix_ms);

    StoreError step_err;
    stmt->step(&step_err);
    if (!step_err.ok()) {
        // 用户名冲突走 `constraint`：调用方据此说"这个用户名已被占用"，
        // 而不是"插入失败"——后者会让用户反复重试同一个名字。
        return step_err;
    }
    return StoreError{};
}

StoreError update_password(Database &db, std::int64_t id, const std::string &password_hash,
                           bool must_change_password, std::int64_t now_unix_ms)
{
    if (password_hash.empty()) {
        return fail(code::kMisuse, "update_password: password_hash must not be empty");
    }
    StoreError err;
    auto stmt = db.prepare("UPDATE users SET password_hash = ?, must_change_password = ?,"
                           " updated_unix_ms = ? WHERE id = ?",
                           &err);
    if (!stmt) {
        return err;
    }
    stmt->bind_text(1, password_hash);
    stmt->bind_int64(2, must_change_password ? 1 : 0);
    stmt->bind_int64(3, now_unix_ms);
    stmt->bind_int64(4, id);

    StoreError step_err;
    stmt->step(&step_err);
    if (!step_err.ok()) {
        return step_err;
    }
    if (db.last_changes() == 0) {
        return fail(code::kNotFound, "update_password: no such user id");
    }
    return StoreError{};
}

StoreError touch_login(Database &db, std::int64_t id, std::int64_t now_unix_ms)
{
    StoreError err;
    auto stmt = db.prepare("UPDATE users SET last_login_unix_ms = ? WHERE id = ?", &err);
    if (!stmt) {
        return err;
    }
    stmt->bind_int64(1, now_unix_ms);
    stmt->bind_int64(2, id);
    StoreError step_err;
    stmt->step(&step_err);
    return step_err;
}

} // namespace store
} // namespace dva
