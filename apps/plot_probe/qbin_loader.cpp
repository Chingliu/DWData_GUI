// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu

#include "qbin_loader.h"

#include <cstdio>
#include <cstring>

namespace dva {
namespace probe {

QbinArray parse_qbin(const void *bytes, std::size_t size, std::string *err)
{
    QbinArray out;
    if (bytes == nullptr || size < 32) {
        if (err != nullptr) {
            *err = "数据太短（< 32 字节头）";
        }
        return out;
    }
    const unsigned char *head = static_cast<const unsigned char *>(bytes);
    if (std::memcmp(head, "QWTB", 4) != 0) {
        if (err != nullptr) {
            *err = "不是 qbin（magic 不对）";
        }
        return out;
    }
    std::uint32_t rows = 0;
    std::uint32_t cols = 0;
    std::memcpy(&rows, head + 8, 4);
    std::memcpy(&cols, head + 12, 4);
    const std::size_t n = static_cast<std::size_t>(rows) * cols;
    if (size < 32 + n * sizeof(double)) {
        if (err != nullptr) {
            *err = "数据不足";
        }
        return out;
    }
    out.data.resize(n);
    std::memcpy(out.data.data(), head + 32, n * sizeof(double));
    out.rows = rows;
    out.cols = cols;
    return out;
}

QbinArray read_qbin(const std::string &path, std::string *err)
{
    QbinArray out;
    std::FILE *f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) {
        if (err != nullptr) {
            *err = "打不开 " + path;
        }
        return out;
    }
    unsigned char head[32] = { 0 };
    const std::size_t got = std::fread(head, 1, sizeof(head), f);
    if (got != sizeof(head) || std::memcmp(head, "QWTB", 4) != 0) {
        std::fclose(f);
        if (err != nullptr) {
            *err = "不是 qbin（magic 不对）：" + path;
        }
        return out;
    }
    std::uint32_t rows = 0;
    std::uint32_t cols = 0;
    std::memcpy(&rows, head + 8, 4);
    std::memcpy(&cols, head + 12, 4);
    const std::size_t n = static_cast<std::size_t>(rows) * cols;
    out.data.resize(n);
    const std::size_t read = (n == 0) ? 0 : std::fread(out.data.data(), sizeof(double), n, f);
    std::fclose(f);
    if (read != n) {
        if (err != nullptr) {
            *err = "数据不足：" + path;
        }
        out.data.clear();
        return out;
    }
    out.rows = rows;
    out.cols = cols;
    return out;
}

} // namespace probe
} // namespace dva
