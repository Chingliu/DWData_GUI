// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 本地账号（P7-B1 / T-STORE-018）
//
// ## 这个仓库只管"行"，不管"口令怎么算"
//
// `password_hash` 是一列字符串，形如 `pbkdf2-sha256$100000$<salt_b64>$<hash_b64>`。
// **store 不认识这个格式**，也不该认识：算法与迭代次数属于策略，策略改了不该动 SQL。
// 计算与校验都在 `apps/dva/password_hash.cpp`。
//
// 这条分工还有一个实际好处：种子口令的字面量只出现在 `user_session.cpp` 一处
// （设计 §9.1 明确要求），store 层任何地方都不会出现明文。
//
// ## 用户名是 `COLLATE NOCASE` + 可打印 ASCII
//
// DDL 已经钉死（`schema-v1-system.sql:18-19`）：
//   * `COLLATE NOCASE` 只折 ASCII 大小写，所以 `Admin` 与 `admin` 是同一个账号；
//   * `CHECK (username NOT GLOB '*[^!-~]*')` 禁掉非 ASCII —— 因为 NOCASE 对中文
//     与带重音的拉丁字母**不做任何折叠**，`Ä`/`ä` 会变成两个账号。
// 本层不重复这些约束，只负责把违反约束的错误如实报出来。

#pragma once

#include "dva/store/Database.h"

#include <cstdint>
#include <optional>
#include <string>

namespace dva {
namespace store {

struct UserRecord
{
    std::int64_t id = 0;
    std::string username;
    std::string email;
    std::string display_name;
    std::string password_hash;
    std::string role = "user"; ///< 'admin' / 'user'
    bool is_active = true;
    bool must_change_password = true;
    std::int64_t created_unix_ms = 0;
    std::int64_t updated_unix_ms = 0;
    std::int64_t last_login_unix_ms = 0;
};

/// 按用户名查（大小写不敏感，由 DDL 的 `COLLATE NOCASE` 保证）。
std::optional<UserRecord> find_user(Database &db, const std::string &username, StoreError *err);

std::int64_t user_count(Database &db, StoreError *err);

/// 插入。用户名冲突返回 `code::kConstraint`（不静默覆盖）。
StoreError insert_user(Database &db, const UserRecord &user);

/// 改口令：同时更新 `must_change_password` 与 `updated_unix_ms`。
StoreError update_password(Database &db, std::int64_t id, const std::string &password_hash,
                           bool must_change_password, std::int64_t now_unix_ms);

/// 记一次成功登录。
StoreError touch_login(Database &db, std::int64_t id, std::int64_t now_unix_ms);

} // namespace store
} // namespace dva
