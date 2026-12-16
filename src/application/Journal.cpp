// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 入队待处理清单的文件实现（P5-S0-12，对应 P5 详细设计 §10.1 / ADR-P5-P）
//
// 两种降级必须能被构造出来并断言（S0 退出条件第 8 条）：
//   只读介质 → open() 返回 kUnavailable（会话以 SessionStartFailed 失败，不降级）
//   文件损坏 → load() 返回 kCorrupt（不当作空清单继续）

#include "dva/application/Journal.h"

#include "dva/application/PathText.h"

#include <filesystem>
#include <system_error>

namespace dva {
namespace application {

namespace {

constexpr char kFieldSep = '|';

std::string escape_field(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
        switch (c) {
        case '%':
            out += "%25";
            break;
        case '|':
            out += "%7C";
            break;
        case '\n':
            out += "%0A";
            break;
        case '\r':
            out += "%0D";
            break;
        default:
            out += c;
        }
    }
    return out;
}

int hex_value(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    return -1;
}

bool unescape_field(const std::string &s, std::string &out)
{
    out.clear();
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '%') {
            out += s[i];
            continue;
        }
        if (i + 2 >= s.size()) {
            return false;
        }
        const int hi = hex_value(s[i + 1]);
        const int lo = hex_value(s[i + 2]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out += static_cast<char>((hi << 4) | lo);
        i += 2;
    }
    return true;
}

} // namespace

const char *to_string(JournalStatus status) noexcept
{
    switch (status) {
    case JournalStatus::kOk:
        return "kOk";
    case JournalStatus::kUnavailable:
        return "kUnavailable";
    case JournalStatus::kCorrupt:
        return "kCorrupt";
    }
    return "kUnavailable";
}

FileAdmissionJournal::FileAdmissionJournal(std::string dir) : dir_(std::move(dir)) { }

std::string FileAdmissionJournal::path() const
{
    return path_to_utf8(path_from_utf8(dir_) / "pending_admission.journal");
}

std::string FileAdmissionJournal::encode(const DiscoveryKey &key)
{
    // v1|<escaped path>|<size>|<mtime_ns>
    // 不用 JSON：应用层不允许 include dva/json（C-25），这里只需要"可重读、可判损坏"。
    return "v1" + std::string(1, kFieldSep) + escape_field(key.canonical_path)
            + std::string(1, kFieldSep) + std::to_string(key.size) + std::string(1, kFieldSep)
            + std::to_string(key.mtime_unix_ns);
}

bool FileAdmissionJournal::decode(const std::string &line, DiscoveryKey &out)
{
    // 四个字段，恰好三个分隔符。字段数不对就是损坏，不尝试"尽量解析"——
    // 半解析出来的键比没有键更危险（它会让 seen 以为已经登记过）。
    std::vector<std::string> fields;
    std::string current;
    for (const char c : line) {
        if (c == kFieldSep) {
            fields.push_back(current);
            current.clear();
            continue;
        }
        current += c;
    }
    fields.push_back(current);
    if (fields.size() != 4 || fields[0] != "v1") {
        return false;
    }

    std::string path;
    if (!unescape_field(fields[1], path)) {
        return false;
    }

    std::uint64_t size = 0;
    std::int64_t mtime = 0;
    try {
        std::size_t pos = 0;
        size = std::stoull(fields[2], &pos);
        if (pos != fields[2].size()) {
            return false;
        }
        pos = 0;
        mtime = std::stoll(fields[3], &pos);
        if (pos != fields[3].size()) {
            return false;
        }
    } catch (...) {
        return false;
    }

    out = DiscoveryKey{};
    out.canonical_path = path;
    out.size = size;
    out.mtime_unix_ns = mtime;
    out.key_version = 1;
    return true;
}

JournalStatus FileAdmissionJournal::open()
{
    std::error_code ec;
    // 只读介质上 create_directories 会失败；目录已存在则返回 false 但 ec 为空。
    std::filesystem::create_directories(path_from_utf8(dir_), ec);
    if (ec) {
        status_ = JournalStatus::kUnavailable;
        return status_;
    }

    out_.open(path_from_utf8(path()), std::ios::app | std::ios::binary);
    if (!out_.is_open()) {
        status_ = JournalStatus::kUnavailable;
        return status_;
    }

    status_ = JournalStatus::kOk;
    return status_;
}

bool FileAdmissionJournal::append(const DiscoveryKey &key)
{
    if (status_ != JournalStatus::kOk) {
        return false;
    }
    out_ << encode(key) << '\n';
    out_.flush();
    return out_.good();
}

bool FileAdmissionJournal::flush()
{
    if (status_ != JournalStatus::kOk) {
        return false;
    }
    out_.flush();
    return out_.good();
}

JournalLoadResult FileAdmissionJournal::load()
{
    JournalLoadResult result;

    std::error_code ec;
    if (!std::filesystem::exists(path_from_utf8(path()), ec)) {
        // 不存在 = 首次启动，空清单是正确结果，不是损坏。
        result.status = JournalStatus::kOk;
        return result;
    }

    std::ifstream in(path_from_utf8(path()), std::ios::binary);
    if (!in.is_open()) {
        result.status = JournalStatus::kUnavailable;
        result.detail_zh = "journal 存在但无法打开";
        return result;
    }

    std::string line;
    std::size_t line_no = 0;
    while (std::getline(in, line)) {
        ++line_no;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }
        DiscoveryKey key;
        if (!decode(line, key)) {
            result.status = JournalStatus::kCorrupt;
            result.detail_zh = "第 " + std::to_string(line_no) + " 行无法解析";
            result.entries.clear();
            return result;
        }
        result.entries.push_back(std::move(key));
    }

    result.status = JournalStatus::kOk;
    return result;
}

bool FileAdmissionJournal::remove(const DiscoveryKey &key)
{
    const JournalLoadResult loaded = load();
    if (loaded.status != JournalStatus::kOk) {
        return false;
    }

    std::vector<DiscoveryKey> kept;
    kept.reserve(loaded.entries.size());
    for (const DiscoveryKey &entry : loaded.entries) {
        if (!entry.same_file_as(key)) {
            kept.push_back(entry);
        }
    }
    if (kept.size() == loaded.entries.size()) {
        return true; // 不在清单里，幂等返回成功
    }
    return rewrite(kept);
}

bool FileAdmissionJournal::rewrite(const std::vector<DiscoveryKey> &entries)
{
    if (status_ != JournalStatus::kOk) {
        return false;
    }

    // 先关掉追加句柄再截断重写，避免两个句柄指向同一文件时的缓冲交错。
    out_.close();

    std::ofstream out(path_from_utf8(path()), std::ios::trunc | std::ios::binary);
    if (!out.is_open()) {
        status_ = JournalStatus::kUnavailable;
        return false;
    }
    for (const DiscoveryKey &entry : entries) {
        out << encode(entry) << '\n';
    }
    out.flush();
    const bool ok = out.good();
    out.close();

    out_.open(path(), std::ios::app | std::ios::binary);
    if (!out_.is_open()) {
        status_ = JournalStatus::kUnavailable;
        return false;
    }
    return ok;
}

} // namespace application
} // namespace dva
