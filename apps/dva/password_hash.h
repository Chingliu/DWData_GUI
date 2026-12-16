// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 口令哈希（P7-B1 / 设计 §9.1b）
//
// ## 算法是冻结的，不要"顺手升级"
//
// `PBKDF2-HMAC-SHA256`、迭代 **100 000**、盐 **16 字节**、派生 **32 字节**。
// 2026-11-01 的审查报告曾要求换掉测试向量（理由："RFC 7914 是 scrypt 的标准"），
// 那条**不成立**——RFC 7914 §11 的标题就是 *Test Vectors for PBKDF2 with
// HMAC-SHA-256*。照它改会把唯一能证明"我们算的是 PBKDF2"的判据弄坏。
//
// ## 存储格式
//
//     pbkdf2-sha256$<iters>$<salt_b64>$<hash_b64>
//
// 迭代次数**写在串里**：以后真要调高迭代，老用户仍能登录（按各自的次数校验），
// 不需要一次性全库重算。把次数写死在代码里，就只有"全部重置"一条路。
//
// ## 为什么用 Qt 的 HMAC
//
// `QMessageAuthenticationCode::hash()` 就是 HMAC-SHA256，Qt5Core 自带。
// 为一次 PBKDF2 引入 OpenSSL 是给部署添一个 DLL，而它做的是同一件事。

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace dva {
namespace app {

/// 生产参数（设计 §9.1b）。
inline constexpr int kPbkdf2Iterations = 100'000;
inline constexpr std::size_t kPbkdf2SaltBytes = 16;
inline constexpr std::size_t kPbkdf2DkLen = 32;

/// 裸 PBKDF2-HMAC-SHA256，**给测试向量用**（`c=1, dkLen=64` 是 RFC 7914 §11 的向量）。
std::string pbkdf2_sha256(const std::string &password,
                          const std::string &salt,
                          std::int64_t iterations,
                          std::size_t dk_len);

/// 生成新哈希（随机盐）。
std::string hash_password(const std::string &password, int iterations = kPbkdf2Iterations);

/// 校验。格式不对、算法不认识、哈希不匹配一律返回 false —— **不区分原因**：
/// 把"用户不存在"和"口令错误"区分开，等于免费告诉攻击者哪些用户名有效。
bool verify_password(const std::string &password, const std::string &stored);

} // namespace app
} // namespace dva
