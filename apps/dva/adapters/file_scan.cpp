// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 一次性目录扫描的实现（S2-I2）

#include "adapters/file_scan.h"

#include "dva/application/PathText.h"
#include "dva/application/ports/Clock.h"

#include <algorithm>
#include <filesystem>
#include <system_error>

namespace dva {
namespace app {
namespace {

bool is_data_file(const std::filesystem::path &p)
{
    std::string ext = p.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(::tolower(c)); });
    return ext == ".dxd" || ext == ".dxz";
}

/// 稳定 id：**路径 + 大小 + mtime**。
///
/// 与 `DiscoveryKey::str()` 同口径。不用"纯路径"：同名文件被替换后应视为新文件
/// （旧系统的"改完还是老数据"就是这么来的）；也不用随机数——翻页游标要能重现。
std::string make_id(const std::filesystem::path &p, std::uintmax_t size,
                    std::int64_t mtime_ns)
{
    return application::path_to_utf8_generic(p) + "|" + std::to_string(size) + "|"
            + std::to_string(mtime_ns);
}

std::int64_t to_unix_ns(std::filesystem::file_time_type t)
{
    // `file_time_type` 的 epoch 跨 libstdc++/MSVC 不一致（本仓记过这条），
    // 所以不直接转 `time_t`，而是用"距现在的差值"回推——S2 只需要相对顺序与
    // 可比较性，不需要与外部时钟严格对齐。
    const auto now_fs = std::filesystem::file_time_type::clock::now();
    const auto delta = std::chrono::duration_cast<std::chrono::nanoseconds>(t - now_fs);
    const auto now_sys = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(now_sys).count()
           + delta.count();
}

} // namespace

ScanSummary scan_directory(const std::string &dir, int project_index, FileQueryAdapter &out)
{
    ScanSummary summary;

    std::error_code ec;
    const std::filesystem::path root = application::path_from_utf8(dir);
    if (!std::filesystem::is_directory(root, ec) || ec) {
        summary.ok = false;
        summary.error_code = "directory_unreadable";
        application::FileQueryError err;
        err.kind = application::FileQueryError::Kind::kDirUnreachable;
        err.code = summary.error_code;
        err.detail = "扫描目录不可读：" + dir;
        out.set_error(err);
        return summary;
    }

    out.clear_error();
    std::vector<application::FileRow> found;
    for (const auto &entry : std::filesystem::directory_iterator(root, ec)) {
        if (ec) {
            break;
        }
        if (!entry.is_regular_file(ec) || !is_data_file(entry.path())) {
            continue;
        }
        application::FileRow row;
        row.path = application::path_to_utf8_generic(entry.path());
        row.display_name = application::path_to_utf8(entry.path().filename());
        row.test_item_index = project_index;
        row.parse_state = application::FileParseState::kPending;
        row.archive_state = application::FileArchiveState::kNotArchived;
        row.bytes = static_cast<std::uint64_t>(entry.file_size(ec));
        row.discovered_at_unix_ns = to_unix_ns(entry.last_write_time(ec));
        row.id = make_id(entry.path(), row.bytes, row.discovered_at_unix_ns);
        found.push_back(std::move(row));
    }
    if (ec) {
        summary.ok = false;
        summary.error_code = "enumerate_failed";
        application::FileQueryError err;
        err.kind = application::FileQueryError::Kind::kInternal;
        err.code = summary.error_code;
        err.detail = "枚举目录失败：" + dir;
        out.set_error(err);
        return summary;
    }

    for (application::FileRow &r : found) {
        out.upsert(std::move(r));
    }
    summary.ok = true;
    summary.discovered = found.size();
    return summary;
}

} // namespace app
} // namespace dva
