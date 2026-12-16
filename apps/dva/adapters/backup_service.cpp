// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 备份与恢复的实现（P7-A5 / T-STORE-025 / T-STORE-043）。设计与顺序理由见头文件。

#include "backup_service.h"

#include "dva/json/Json.h"
#include "dva/store/Payload.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace dva {
namespace app {

namespace {

/// 载荷文件的相对路径前缀（与 `ResultRepository` 的布局一致，不许改）。
constexpr const char *kPayloadsDir = "payloads";

std::int64_t now_unix_ms()
{
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

std::string rel_of(const fs::path &root, const fs::path &file)
{
    return fs::relative(file, root).generic_u8string();
}

/// 目录不存在或为空（"恢复不覆盖"的判据）。
bool empty_or_absent(const fs::path &dir, std::string *why)
{
    std::error_code ec;
    if (!fs::exists(dir, ec)) {
        return true;
    }
    if (!fs::is_directory(dir, ec)) {
        if (why != nullptr) {
            *why = "目标路径存在且不是目录";
        }
        return false;
    }
    for (const auto &entry : fs::directory_iterator(dir, ec)) {
        (void)entry;
        if (why != nullptr) {
            *why = "目标目录非空";
        }
        return false;
    }
    return true;
}

/// 整份读进内存再算 CRC32。
///
/// 为什么不做流式：载荷是**分析输出**（谱 2049 点 = 16 KB 量级），不是原始样本
/// （7.68M 点那种永远不进库）。逐文件读的峰值 = 最大单份载荷。真出现 GB 级载荷时
/// 再改成增量 CRC（`Payload.h` 的注释里写了多项式，加一个 update 版本不影响已有调用）。
bool read_whole(const fs::path &path, std::vector<unsigned char> *out)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size < 0) {
        return false;
    }
    in.seekg(0, std::ios::beg);
    out->resize(static_cast<std::size_t>(size));
    if (size > 0) {
        in.read(reinterpret_cast<char *>(out->data()), size);
    }
    return in.good() || in.eof();
}

struct PayloadEntry
{
    std::string rel;
    std::uint64_t bytes = 0;
    std::uint32_t crc32 = 0;
};

/// 列出结果目录下 `payloads/**` 的普通文件（**相对结果目录**的路径）。
std::vector<fs::path> list_payloads(const fs::path &result_dir)
{
    std::vector<fs::path> files;
    std::error_code ec;
    const fs::path root = result_dir / kPayloadsDir;
    if (!fs::is_directory(root, ec)) {
        return files;
    }
    for (const auto &entry : fs::recursive_directory_iterator(root, ec)) {
        if (entry.is_regular_file()) {
            files.push_back(entry.path());
        }
    }
    std::sort(files.begin(), files.end());
    return files;
}

/// 拷一份载荷并算它的 CRC32（一次读、一次写，不重复读盘）。
bool copy_payload(const fs::path &src, const fs::path &dst, PayloadEntry *entry)
{
    std::vector<unsigned char> bytes;
    if (!read_whole(src, &bytes)) {
        return false;
    }
    std::error_code ec;
    fs::create_directories(dst.parent_path(), ec);
    if (ec) {
        return false;
    }
    std::ofstream out(dst, std::ios::binary | std::ios::trunc);
    if (!out) {
        return false;
    }
    if (!bytes.empty()) {
        out.write(reinterpret_cast<const char *>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
    }
    if (!out.good()) {
        return false;
    }
    entry->bytes = bytes.size();
    entry->crc32 = store::crc32_ieee(bytes.data(), bytes.size());
    return true;
}

bool write_manifest(const fs::path &path, const std::string &db_file, std::uint64_t db_bytes,
                    const std::vector<PayloadEntry> &payloads, std::int64_t created_unix_ms,
                    std::uint64_t payload_bytes)
{
    std::string text;
    json::Writer w(text);
    w.begin_object();
    w.key("format");
    w.value(kBackupFormat);
    w.key("created_unix_ms");
    w.value(static_cast<long long>(created_unix_ms));
    w.key("db");
    w.begin_object();
    w.key("file");
    w.value(db_file);
    w.key("bytes");
    w.value(static_cast<long long>(db_bytes));
    w.end_object();
    w.key("payloads");
    w.begin_array();
    for (const PayloadEntry &p : payloads) {
        w.begin_object();
        w.key("rel");
        w.value(p.rel);
        w.key("bytes");
        w.value(static_cast<long long>(p.bytes));
        w.key("crc32");
        w.value(static_cast<long long>(p.crc32));
        w.end_object();
    }
    w.end_array();
    w.key("totals");
    w.begin_object();
    w.key("payloads");
    w.value(static_cast<long long>(payloads.size()));
    w.key("payload_bytes");
    w.value(static_cast<long long>(payload_bytes));
    w.end_object();
    w.end_object();

    // 先写 `.tmp` 再 rename：manifest 本身也不能写一半。**它是最后一个动作**，
    // 所以"manifest 在 = 整份备份完整"这条判断成立。
    fs::path tmp = path;
    tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            return false;
        }
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!out.good()) {
            return false;
        }
    }
    std::error_code ec;
    fs::rename(tmp, path, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

/// 解析出来的清单。
struct Manifest
{
    std::int64_t created_unix_ms = 0;
    std::string db_file;
    std::uint64_t db_bytes = 0;
    std::vector<PayloadEntry> payloads;
};

bool read_manifest(const fs::path &path, Manifest *out, std::string *code, std::string *detail)
{
    std::vector<unsigned char> bytes;
    if (!read_whole(path, &bytes)) {
        *code = store::code::kBackupIncomplete;
        *detail = "备份目录里没有 manifest.json（上次备份可能中途被杀）";
        return false;
    }
    json::Document doc;
    json::ParseError perr;
    if (!doc.parse(std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size()),
                   &perr)) {
        *code = store::code::kBackupFormat;
        *detail = "manifest.json 解析失败：" + perr.message;
        return false;
    }
    const json::Value root = doc.root();
    const std::string_view format = root.member("format").string();
    if (format != kBackupFormat) {
        *code = store::code::kBackupFormat;
        *detail = "manifest 格式是 \"" + std::string(format) + "\"，本程序只认 \""
                + kBackupFormat + "\"";
        return false;
    }
    out->created_unix_ms = root.member("created_unix_ms").integer(0);
    const json::Value db = root.member("db");
    out->db_file = std::string(db.member("file").string(kBackupDbName));
    out->db_bytes = static_cast<std::uint64_t>(db.member("bytes").integer(0));

    const json::Value payloads = root.member("payloads");
    for (std::size_t i = 0; i < payloads.size(); ++i) {
        const json::Value item = payloads.at(i);
        PayloadEntry entry;
        entry.rel = std::string(item.member("rel").string());
        entry.bytes = static_cast<std::uint64_t>(item.member("bytes").integer(0));
        entry.crc32 = static_cast<std::uint32_t>(item.member("crc32").integer(0));
        if (entry.rel.empty()) {
            *code = store::code::kBackupFormat;
            *detail = "manifest 里有载荷缺 rel";
            return false;
        }
        out->payloads.push_back(std::move(entry));
    }
    return true;
}

/// UTC 时间戳，`YYYYMMDD-HHMMSS`。用 UTC 而不是本地时间：备份目录名要在两台机器
/// 之间可比（从 A 机拷到 B 机时，"哪份更新"不该取决于时区）。
std::string utc_stamp(std::int64_t unix_ms)
{
    const std::time_t secs = static_cast<std::time_t>(unix_ms / 1000);
    std::tm tm{};
#if defined(_WIN32)
    gmtime_s(&tm, &secs);
#else
    gmtime_r(&secs, &tm);
#endif
    char buf[32] = { 0 };
    std::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tm);
    return std::string(buf);
}

/// 目录名像不像我们自己产出的备份（`20261102-154807` 或带 `-mmm` 后缀）。
bool looks_like_stamp(const std::string &name)
{
    if (name.size() < 15) {
        return false;
    }
    for (std::size_t i = 0; i < 15; ++i) {
        const char c = name[i];
        if (i == 8) {
            if (c != '-') {
                return false;
            }
            continue;
        }
        if (c < '0' || c > '9') {
            return false;
        }
    }
    return true;
}

} // namespace

BackupReport BackupService::backup(store::Database &db, const std::string &result_dir_utf8,
                                   const std::string &dest_dir_utf8, BackupCrash crash)
{
    BackupReport report;
    report.dir = dest_dir_utf8;
    report.db_file = kBackupDbName;

    const fs::path result_dir = fs::u8path(result_dir_utf8);
    const fs::path dest = fs::u8path(dest_dir_utf8);

    std::string why;
    if (!empty_or_absent(dest, &why)) {
        report.code = store::code::kDestNotEmpty;
        report.detail = why;
        return report;
    }
    std::error_code ec;
    fs::create_directories(dest, ec);
    if (ec) {
        report.code = store::code::kIo;
        report.detail = "备份目录无法创建：" + ec.message();
        return report;
    }

    // ① 库快照（走 SQLite 备份 API，WAL 下也是一致快照）。
    const fs::path db_dst = dest / kBackupDbName;
    const store::StoreError db_err = db.backup_to(db_dst.u8string());
    if (!db_err.ok()) {
        report.code = db_err.code;
        report.detail = db_err.detail;
        return report;
    }
    report.db_bytes = fs::file_size(db_dst, ec);

    if (crash == BackupCrash::kAfterDb) {
        std::_Exit(9);
    }

    // ② 载荷（逐个拷 + 算 CRC32）。
    std::vector<PayloadEntry> entries;
    for (const fs::path &file : list_payloads(result_dir)) {
        PayloadEntry entry;
        entry.rel = rel_of(result_dir, file);
        if (!copy_payload(file, dest / fs::u8path(entry.rel), &entry)) {
            report.code = store::code::kIo;
            report.detail = "载荷拷贝失败：" + entry.rel;
            return report;
        }
        report.payload_bytes += entry.bytes;
        entries.push_back(std::move(entry));
    }
    report.payload_count = entries.size();

    if (crash == BackupCrash::kAfterPayloads) {
        std::_Exit(9); // manifest **还没写** —— 这份备份必须被 verify() 拒掉
    }

    // ③ manifest **最后**写。
    report.created_unix_ms = now_unix_ms();
    if (!write_manifest(dest / kBackupManifestName, report.db_file, report.db_bytes, entries,
                        report.created_unix_ms, report.payload_bytes)) {
        report.code = store::code::kIo;
        report.detail = "manifest.json 写入失败";
        return report;
    }
    report.manifest_written = true;
    report.ok = true;
    report.code = store::code::kOk;
    return report;
}

BackupReport BackupService::backup_rotating(store::Database &db,
                                            const std::string &result_dir_utf8,
                                            const std::string &root_dir_utf8, std::size_t keep,
                                            BackupCrash crash)
{
    const std::size_t want = keep == 0 ? 1 : keep;
    const fs::path root = fs::u8path(root_dir_utf8);

    std::error_code ec;
    fs::create_directories(root, ec);
    if (ec) {
        BackupReport report;
        report.dir = root_dir_utf8;
        report.code = store::code::kIo;
        report.detail = "备份根目录无法创建：" + ec.message();
        return report;
    }

    // 同一秒内连续两次备份会撞名：带毫秒后缀。名字仍按字典序 == 时间序。
    const std::int64_t now_ms = now_unix_ms();
    std::string name = utc_stamp(now_ms);
    const std::string millis = std::to_string(now_ms % 1000);
    name += "-" + std::string(3 - std::min<std::size_t>(3, millis.size()), '0') + millis;

    fs::path dest = root / name;
    for (int n = 1; fs::exists(dest, ec) && n < 100; ++n) {
        dest = root / (name + "-" + std::to_string(n));
    }

    BackupReport report = backup(db, result_dir_utf8, dest.u8string(), crash);
    if (!report.ok) {
        return report;
    }

    // 轮转：只碰"名字像时间戳 + 带 manifest.json"的子目录，按名字（== 时间）排序。
    std::vector<fs::path> ours;
    for (const auto &entry : fs::directory_iterator(root, ec)) {
        if (!entry.is_directory()) {
            continue;
        }
        if (!looks_like_stamp(entry.path().filename().u8string())) {
            continue;
        }
        if (!fs::exists(entry.path() / kBackupManifestName, ec)) {
            continue; // 不完整/不是我们的：不动它
        }
        ours.push_back(entry.path());
    }
    std::sort(ours.begin(), ours.end());
    if (ours.size() > want) {
        const std::size_t drop = ours.size() - want;
        for (std::size_t i = 0; i < drop; ++i) {
            std::error_code rm_ec;
            fs::remove_all(ours[i], rm_ec);
            if (!rm_ec) {
                ++report.pruned;
            }
            // 删旧份失败**不阻断**这次备份：备份已经写完了，删不掉只是占盘。
        }
    }
    return report;
}

RestoreReport BackupService::verify(const std::string &backup_dir_utf8)
{
    RestoreReport report;
    const fs::path dir = fs::u8path(backup_dir_utf8);

    Manifest manifest;
    std::string code;
    std::string detail;
    if (!read_manifest(dir / kBackupManifestName, &manifest, &code, &detail)) {
        report.code = code;
        report.detail = detail;
        return report;
    }
    report.created_unix_ms = manifest.created_unix_ms;

    // 库必须存在且字节数对得上。**不做 CRC**：`Database` 打开时会自己校验页结构，
    // 而这里只回答"这份备份看起来完整吗"。
    std::error_code ec;
    const fs::path db_file = dir / fs::u8path(manifest.db_file);
    if (!fs::is_regular_file(db_file, ec)) {
        report.code = store::code::kBackupIncomplete;
        report.detail = "备份里没有库文件 " + manifest.db_file;
        return report;
    }
    if (fs::file_size(db_file, ec) != manifest.db_bytes) {
        report.code = store::code::kPayloadBad;
        report.detail = "库文件字节数与 manifest 不符";
        return report;
    }

    for (const PayloadEntry &entry : manifest.payloads) {
        const fs::path file = dir / fs::u8path(entry.rel);
        if (!fs::is_regular_file(file, ec)) {
            // 缺载荷**不是**"备份无效"：恢复时跳过它，对应行会被 recover() 标成
            // payload_state=2。这里只计数。
            ++report.payloads_missing;
            continue;
        }
        std::vector<unsigned char> bytes;
        if (!read_whole(file, &bytes) || bytes.size() != entry.bytes
            || store::crc32_ieee(bytes.data(), bytes.size()) != entry.crc32) {
            ++report.payloads_bad;
            continue;
        }
        ++report.payloads_ok;
        report.payload_bytes += entry.bytes;
    }

    if (report.payloads_bad > 0) {
        report.code = store::code::kPayloadBad;
        report.detail = std::to_string(report.payloads_bad)
                + " 个载荷的字节数或 CRC32 与 manifest 不符";
        return report;
    }
    report.ok = true;
    report.code = store::code::kOk;
    return report;
}

RestoreReport BackupService::restore(const std::string &backup_dir_utf8,
                                     const std::string &dest_dir_utf8)
{
    const fs::path dir = fs::u8path(backup_dir_utf8);
    const fs::path dest = fs::u8path(dest_dir_utf8);

    // 恢复不覆盖：目标非空直接拒。**先判目标再校验备份**——用户最需要知道的是
    // "我不能往这儿恢复"，而不是"这份备份哪里坏了"。
    std::string why;
    if (!empty_or_absent(dest, &why)) {
        RestoreReport report;
        report.code = store::code::kDestNotEmpty;
        report.detail = why;
        return report;
    }

    RestoreReport report = verify(backup_dir_utf8);
    if (!report.ok) {
        return report;
    }

    Manifest manifest;
    std::string code;
    std::string detail;
    if (!read_manifest(dir / kBackupManifestName, &manifest, &code, &detail)) {
        report.ok = false;
        report.code = code;
        report.detail = detail;
        return report;
    }

    std::error_code ec;
    fs::create_directories(dest, ec);
    if (ec) {
        report.ok = false;
        report.code = store::code::kIo;
        report.detail = "目标目录无法创建：" + ec.message();
        return report;
    }

    // 库：**文件拷贝**（不是 backup_to）——源是一份静止的备份文件，没有 WAL 在动。
    fs::copy_file(dir / fs::u8path(manifest.db_file), dest / kBackupDbName,
                  fs::copy_options::overwrite_existing, ec);
    if (ec) {
        report.ok = false;
        report.code = store::code::kIo;
        report.detail = "库文件拷贝失败：" + ec.message();
        return report;
    }

    for (const PayloadEntry &entry : manifest.payloads) {
        const fs::path src = dir / fs::u8path(entry.rel);
        if (!fs::is_regular_file(src, ec)) {
            continue; // verify() 已经数过 payloads_missing
        }
        const fs::path dst = dest / fs::u8path(entry.rel);
        fs::create_directories(dst.parent_path(), ec);
        fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            report.ok = false;
            report.code = store::code::kIo;
            report.detail = "载荷拷贝失败：" + entry.rel;
            return report;
        }
    }
    report.ok = true;
    report.code = store::code::kOk;
    return report;
}

} // namespace app
} // namespace dva
