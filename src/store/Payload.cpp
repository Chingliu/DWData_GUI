// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `DVPY` 的实现（P7-A2）。格式与理由见头注释。

#include "dva/store/Payload.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <utility>

#if defined(_WIN32)
#  include <io.h>
#else
#  include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace dva {
namespace store {
namespace {

constexpr char kMagic[4] = { 'D', 'V', 'P', 'Y' };
constexpr std::uint16_t kVersion = 1;
constexpr std::uint16_t kElemSize = 8;
constexpr std::size_t kHeaderBytes = 16;
constexpr std::size_t kTrailerBytes = 4;

bool host_is_little_endian()
{
    const std::uint32_t probe = 1;
    return *reinterpret_cast<const unsigned char *>(&probe) == 1;
}

void put_u16(std::uint8_t *p, std::uint16_t v)
{
    p[0] = static_cast<std::uint8_t>(v & 0xff);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xff);
}

void put_u32(std::uint8_t *p, std::uint32_t v)
{
    for (int i = 0; i < 4; ++i) {
        p[i] = static_cast<std::uint8_t>((v >> (8 * i)) & 0xff);
    }
}

void put_u64(std::uint8_t *p, std::uint64_t v)
{
    for (int i = 0; i < 8; ++i) {
        p[i] = static_cast<std::uint8_t>((v >> (8 * i)) & 0xff);
    }
}

std::uint16_t get_u16(const std::uint8_t *p)
{
    return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
}

std::uint32_t get_u32(const std::uint8_t *p)
{
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8)
            | (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

std::uint64_t get_u64(const std::uint8_t *p)
{
    std::uint64_t v = 0;
    for (int i = 7; i >= 0; --i) {
        v = (v << 8) | p[i];
    }
    return v;
}

/// 把主机字节序的 double 数组转成 LE 字节流（大端主机上逐元素交换）。
void doubles_to_le(const double *data, std::size_t count, std::vector<std::uint8_t> *out)
{
    out->resize(count * kElemSize);
    if (count == 0) {
        return;
    }
    std::memcpy(out->data(), data, count * kElemSize);
    if (!host_is_little_endian()) {
        for (std::size_t i = 0; i < count; ++i) {
            std::uint8_t *p = out->data() + i * kElemSize;
            std::swap(p[0], p[7]);
            std::swap(p[1], p[6]);
            std::swap(p[2], p[5]);
            std::swap(p[3], p[4]);
        }
    }
}

void le_to_doubles(const std::uint8_t *src, std::size_t count, std::vector<double> *out)
{
    out->resize(count);
    if (count == 0) {
        return;
    }
    if (host_is_little_endian()) {
        std::memcpy(out->data(), src, count * kElemSize);
        return;
    }
    for (std::size_t i = 0; i < count; ++i) {
        std::uint8_t tmp[kElemSize];
        const std::uint8_t *p = src + i * kElemSize;
        for (std::size_t b = 0; b < kElemSize; ++b) {
            tmp[b] = p[kElemSize - 1 - b];
        }
        std::memcpy(&(*out)[i], tmp, kElemSize);
    }
}

StoreError fail(const char *code_value, std::string detail)
{
    StoreError err;
    err.code = code_value;
    err.detail = std::move(detail);
    return err;
}

} // namespace

std::uint32_t crc32_ieee(const void *data, std::size_t bytes)
{
    static std::uint32_t table[256];
    static bool ready = false;
    if (!ready) {
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            table[i] = c;
        }
        ready = true;
    }

    const auto *p = static_cast<const std::uint8_t *>(data);
    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < bytes; ++i) {
        crc = table[(crc ^ p[i]) & 0xff] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

StoreError write_payload(const std::string &utf8_path, const double *data, std::size_t count,
                         PayloadInfo *info, CrashPoint crash)
{
    if (count > 0 && data == nullptr) {
        return fail(code::kMisuse, "write_payload: null data with non-zero count");
    }

    std::vector<std::uint8_t> body;
    doubles_to_le(data, count, &body);

    std::vector<std::uint8_t> file(kHeaderBytes + body.size() + kTrailerBytes);
    std::memcpy(file.data(), kMagic, 4);
    put_u16(file.data() + 4, kVersion);
    put_u16(file.data() + 6, kElemSize);
    put_u64(file.data() + 8, static_cast<std::uint64_t>(count));
    if (!body.empty()) {
        std::memcpy(file.data() + kHeaderBytes, body.data(), body.size());
    }
    const std::uint32_t crc = crc32_ieee(file.data(), kHeaderBytes + body.size());
    put_u32(file.data() + kHeaderBytes + body.size(), crc);

    const fs::path target = fs::u8path(utf8_path);
    const fs::path temp = fs::u8path(utf8_path + ".tmp");
    std::error_code ec;
    if (target.has_parent_path()) {
        fs::create_directories(target.parent_path(), ec);
    }

    std::FILE *fp = std::fopen(temp.string().c_str(), "wb");
    if (fp == nullptr) {
        return fail(code::kIo, "write_payload: cannot open " + temp.u8string());
    }
    const std::size_t written = std::fwrite(file.data(), 1, file.size(), fp);
    // fsync：rename 成功但内容还在页缓存里时，断电后文件是空的。
#if defined(_WIN32)
    const int flush_rc = _commit(_fileno(fp));
#else
    const int flush_rc = ::fsync(fileno(fp));
#endif
    const int close_rc = std::fclose(fp);
    if (written != file.size() || flush_rc != 0 || close_rc != 0) {
        std::remove(temp.string().c_str());
        return fail(code::kIo, "write_payload: short write or flush failure on " + temp.u8string());
    }

    // 崩溃注入：临时文件已落盘、正式文件还没出现。
    // 这里**直接 _Exit**，不留任何清理机会——那正是要验的状态。
    if (crash == CrashPoint::kAfterTemp) {
        std::_Exit(9);
    }

    // Windows 上 rename 不覆盖已存在的目标：先删再改名。
    fs::remove(target, ec);
    fs::rename(temp, target, ec);
    if (ec) {
        std::remove(temp.string().c_str());
        return fail(code::kIo, "write_payload: rename failed: " + ec.message());
    }

    // 崩溃注入：正式载荷已就位，但调用方还没插行。
    if (crash == CrashPoint::kAfterRename) {
        std::_Exit(9);
    }

    if (info != nullptr) {
        info->count = static_cast<std::uint64_t>(count);
        info->crc32 = crc;
        info->bytes = static_cast<std::uint64_t>(file.size());
    }
    return StoreError{};
}

StoreError read_payload(const std::string &utf8_path, std::vector<double> *out, PayloadInfo *info)
{
    const fs::path path = fs::u8path(utf8_path);
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec) {
        return fail(code::kIo, "read_payload: cannot stat " + path.u8string());
    }
    if (size < kHeaderBytes + kTrailerBytes) {
        return fail(code::kPayloadBad, "read_payload: file too short");
    }

    std::FILE *fp = std::fopen(path.string().c_str(), "rb");
    if (fp == nullptr) {
        return fail(code::kIo, "read_payload: cannot open " + path.u8string());
    }
    std::vector<std::uint8_t> file(static_cast<std::size_t>(size));
    const std::size_t got = std::fread(file.data(), 1, file.size(), fp);
    std::fclose(fp);
    if (got != file.size()) {
        return fail(code::kIo, "read_payload: short read");
    }

    if (std::memcmp(file.data(), kMagic, 4) != 0) {
        return fail(code::kPayloadBad, "read_payload: bad magic");
    }
    if (get_u16(file.data() + 4) != kVersion) {
        return fail(code::kPayloadBad, "read_payload: unsupported version");
    }
    if (get_u16(file.data() + 6) != kElemSize) {
        return fail(code::kPayloadBad, "read_payload: unsupported elem_size");
    }

    const std::uint64_t count = get_u64(file.data() + 8);
    const std::uint64_t expected = kHeaderBytes + count * kElemSize + kTrailerBytes;
    if (expected != file.size()) {
        return fail(code::kPayloadBad,
                    "read_payload: size mismatch (header says " + std::to_string(expected)
                            + ", file is " + std::to_string(file.size()) + ")");
    }

    const std::size_t payload_bytes = static_cast<std::size_t>(kHeaderBytes + count * kElemSize);
    const std::uint32_t stored_crc = get_u32(file.data() + payload_bytes);
    const std::uint32_t actual_crc = crc32_ieee(file.data(), payload_bytes);
    if (stored_crc != actual_crc) {
        return fail(code::kPayloadBad, "read_payload: crc mismatch");
    }

    if (out != nullptr) {
        le_to_doubles(file.data() + kHeaderBytes, static_cast<std::size_t>(count), out);
    }
    if (info != nullptr) {
        info->count = count;
        info->crc32 = stored_crc;
        info->bytes = file.size();
    }
    return StoreError{};
}

} // namespace store
} // namespace dva
