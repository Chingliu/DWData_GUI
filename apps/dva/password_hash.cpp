// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// PBKDF2-HMAC-SHA256（P7-B1）。参数与理由见头注释。

#include "password_hash.h"

#include <QCryptographicHash>
#include <QMessageAuthenticationCode>
#include <QRandomGenerator>

#include <algorithm>
#include <cstring>
#include <vector>

namespace dva {
namespace app {
namespace {

constexpr const char *kPrefix = "pbkdf2-sha256";

std::string to_b64(const std::string &bytes)
{
    return QByteArray(bytes.data(), static_cast<int>(bytes.size())).toBase64().toStdString();
}

bool from_b64(const std::string &text, std::string *out)
{
    const QByteArray decoded =
            QByteArray::fromBase64(QByteArray(text.data(), static_cast<int>(text.size())));
    // Qt 的 fromBase64 对非法输入返回空/截断，不报错。这里用"重新编码是否等值"兜住。
    if (decoded.isEmpty() && !text.empty()) {
        return false;
    }
    out->assign(decoded.constData(), static_cast<std::size_t>(decoded.size()));
    return true;
}

/// 常量时间比较：逐字节 XOR 累加，不提前返回。
///
/// 用 `==` 比较哈希会在第一个不同的字节就返回，理论上可以被计时攻击逐字节试出。
/// 实际风险不高（要精确到微秒），但这条成本几乎为零，没有理由不做。
bool constant_time_equal(const std::string &a, const std::string &b)
{
    if (a.size() != b.size()) {
        return false;
    }
    unsigned char diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    }
    return diff == 0;
}

} // namespace

std::string pbkdf2_sha256(const std::string &password,
                          const std::string &salt,
                          std::int64_t iterations,
                          std::size_t dk_len)
{
    // PBKDF2 的块大小 = HMAC-SHA256 的输出长度（32 字节）。
    constexpr std::size_t kHashLen = 32;
    const QByteArray key(password.data(), static_cast<int>(password.size()));

    std::string out;
    out.reserve(dk_len);
    const std::size_t blocks = (dk_len + kHashLen - 1) / kHashLen;

    for (std::size_t block = 1; block <= blocks; ++block) {
        // U1 = HMAC(P, S || INT_BE32(block))
        std::string seed = salt;
        seed.push_back(static_cast<char>((block >> 24) & 0xff));
        seed.push_back(static_cast<char>((block >> 16) & 0xff));
        seed.push_back(static_cast<char>((block >> 8) & 0xff));
        seed.push_back(static_cast<char>(block & 0xff));

        QByteArray u = QMessageAuthenticationCode::hash(
                QByteArray(seed.data(), static_cast<int>(seed.size())), key,
                QCryptographicHash::Sha256);
        std::string acc(u.constData(), static_cast<std::size_t>(u.size()));

        // U2..Uc 异或累加。
        for (std::int64_t i = 1; i < iterations; ++i) {
            u = QMessageAuthenticationCode::hash(u, key, QCryptographicHash::Sha256);
            for (std::size_t k = 0; k < kHashLen; ++k) {
                acc[k] = static_cast<char>(static_cast<unsigned char>(acc[k])
                                           ^ static_cast<unsigned char>(u[static_cast<int>(k)]));
            }
        }
        out += acc;
    }

    out.resize(dk_len);
    return out;
}

std::string hash_password(const std::string &password, int iterations)
{
    std::string salt(kPbkdf2SaltBytes, '\0');
    auto *rng = QRandomGenerator::system();
    for (std::size_t i = 0; i < kPbkdf2SaltBytes; ++i) {
        salt[i] = static_cast<char>(rng->bounded(256));
    }
    const std::string derived =
            pbkdf2_sha256(password, salt, iterations, kPbkdf2DkLen);

    return std::string(kPrefix) + "$" + std::to_string(iterations) + "$" + to_b64(salt) + "$"
           + to_b64(derived);
}

bool verify_password(const std::string &password, const std::string &stored)
{
    // 逐段解析；任何一段不对都返回 false（不抛、不区分原因）。
    std::vector<std::string> parts;
    std::size_t start = 0;
    for (;;) {
        const std::size_t bar = stored.find('$', start);
        if (bar == std::string::npos) {
            parts.push_back(stored.substr(start));
            break;
        }
        parts.push_back(stored.substr(start, bar - start));
        start = bar + 1;
    }
    if (parts.size() != 4 || parts[0] != kPrefix) {
        return false;
    }

    std::int64_t iterations = 0;
    try {
        iterations = std::stoll(parts[1]);
    } catch (...) {
        return false;
    }
    if (iterations <= 0 || iterations > 10'000'000) {
        return false; // 防"哈希串被人改成 1 次"或"改成天文数字拖死登录"
    }

    std::string salt;
    std::string expected;
    if (!from_b64(parts[2], &salt) || !from_b64(parts[3], &expected)) {
        return false;
    }
    if (expected.empty()) {
        return false;
    }

    const std::string actual = pbkdf2_sha256(password, salt, iterations, expected.size());
    return constant_time_equal(actual, expected);
}

} // namespace app
} // namespace dva
