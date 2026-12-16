// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 「最近文件」持久域的实现细节（为什么这么查）见 `apps/dva/recent_files.h`。
//
// ## 两次范围扫描 + C++ 合并，而不是一条三表 JOIN
//
// 第一版写的是一条 SQL：`LEFT JOIN source_occurrences o ON o.occurrence_id = (SELECT …
// WHERE o2.identity_key = p.identity_key …)`。功能对，但 `source_occurrences` **没有**
// `identity_key` 上的索引（v2/v3 只建了 file_pk / snapshot_id / discovered 三个），
// 那个子查询对每一行都是一次全表扫描——页面 500 ms 轮询一次，40 万行的库上等于
// 每半秒扫几千万行。加索引要动 schema（新迁移 + 双平台复验），而这里根本不需要 JOIN：
//
//   * Q1 扫窗口内的 `source_occurrences`（走 `ix_occurrences_discovered`）；
//   * Q2 扫窗口内的 `files`（走 `ix_files_discovered`，`identity_key` 是 UNIQUE）；
//   * 在内存里按 `identity_key` 合起来——两个来源最多几千行，合并是 O(n log n)。
//
// ## 两个字段来自不同的尝试（有意）
//
//   * `discovered_at_unix_ns` = **最近一次**发现（重放也算一次发现）；
//   * `parse_state` / `archive_state` = 最近一次**已终结**的尝试（重放造成的
//     `pending` 不该把"已解析"盖回去）。
//
// 时间窗下界由调用方给（`local_midnight_unix_ns`），本类不调 `time()`。

#include "adapters/sqlite_recent_files.h"

#include "dva/store/Database.h"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <string>

namespace dva {
namespace app {
namespace {

/// 窗口内的 occurrence（状态、项目快照、发现时间）。
const char *const kOccurrenceSql =
        "SELECT o.identity_key, o.occurrence_id, o.state, o.state_reason,"
        " o.discovered_unix_ns, COALESCE(s.name_snapshot, ''),"
        " COALESCE(s.legacy_index, -1)"
        " FROM source_occurrences o"
        " LEFT JOIN test_item_snapshots s ON s.snapshot_id = o.test_item_snapshot_id"
        " WHERE o.discovered_unix_ns >= ?1"
        " ORDER BY o.discovered_unix_ns DESC, o.occurrence_id DESC"
        " LIMIT ?2";

/// 窗口内的文件版本（文件名、大小、项目号）。
const char *const kFileSql =
        "SELECT identity_key, display_name, canonical_path, size_bytes, test_item_index,"
        " discovered_unix_ns"
        " FROM files"
        " WHERE discovered_unix_ns >= ?1"
        " ORDER BY discovered_unix_ns DESC"
        " LIMIT ?2";

/// 一条 SQL 最多取多少行。页面只显示一页（200 行），但同一文件可能被重放多次，
/// 所以 occurrence 侧要留余量。**上限是显式的**：超过它的部分不显示（单页语义），
/// 不假装是全量。
std::size_t query_cap(std::size_t limit)
{
    const std::size_t cap = limit * 4;
    return cap < 400 ? 400 : cap;
}

/// `identity_key` = `"v1|<canonical_path>|<size>|<mtime_ns>"`（`Identity.cpp:17`）。
/// 解析失败的文件没有 `files` 行，文件名与大小只能从身份键里取回来——
/// 否则失败行在界面上是一格空白，用户看不出是哪个文件坏了。
struct KeyParts
{
    std::string path;
    std::uint64_t size = 0;
};

KeyParts split_identity_key(const std::string &key)
{
    KeyParts parts;
    const std::size_t first = key.find('|');
    if (first == std::string::npos) {
        return parts;
    }
    const std::size_t last = key.rfind('|');
    if (last == std::string::npos || last <= first) {
        return parts;
    }
    const std::size_t prev = key.rfind('|', last - 1);
    if (prev == std::string::npos || prev <= first) {
        return parts;
    }
    parts.path = key.substr(first + 1, prev - first - 1);
    const std::string size_text = key.substr(prev + 1, last - prev - 1);
    if (!size_text.empty()) {
        char *end = nullptr;
        const unsigned long long v = std::strtoull(size_text.c_str(), &end, 10);
        if (end != nullptr && *end == '\0') {
            parts.size = static_cast<std::uint64_t>(v);
        }
    }
    return parts;
}

std::string basename_of(const std::string &path)
{
    const std::size_t at = path.find_last_of("/\\");
    return at == std::string::npos ? path : path.substr(at + 1);
}

application::FileParseState parse_state_of(const std::string &state, bool has_file_row)
{
    using application::FileParseState;
    if (state == "parsed") {
        return FileParseState::kParsed;
    }
    if (state == "parse_failed") {
        return FileParseState::kFailed;
    }
    if (state == "rejected") {
        return FileParseState::kSkipped; // 幂等命中/被策略拒绝：不是错误
    }
    if (state == "pending") {
        return FileParseState::kPending;
    }
    // 没有 occurrence（离线导入等旧路径）但有文件版本行 = 解析过。
    return has_file_row ? FileParseState::kParsed : FileParseState::kUnknown;
}

application::FileArchiveState archive_state_of(const std::string &state, bool has_file_row)
{
    using application::FileArchiveState;
    // 归档**先于**解析（`PipelineHost::handle()` 的 M4 → M3 顺序）：解析过或
    // 解析失败都说明副本已落到本地归档。归档失败时流程在 M4 就返回，occurrence
    // 停在 pending、也没有 files 行——所以这里不会把"归档失败"说成"已归档"。
    if (state == "parsed" || state == "parse_failed") {
        return FileArchiveState::kArchived;
    }
    return has_file_row ? FileArchiveState::kArchived : FileArchiveState::kUnknown;
}

/// 合并期的累加器（一个 `identity_key` 一个）。
struct Entry
{
    std::int64_t last_ns = 0; ///< 最近一次发现（含重放）
    std::int64_t best_id = -1; ///< 已选中的 occurrence_id
    bool best_terminal = false; ///< 已选中的是不是"已终结"的那次
    std::string state;
    std::string reason;
    std::string item_name;
    int legacy_index = -1;
    std::string display_name;
    std::string path;
    std::uint64_t bytes = 0;
    int item_index = -1;
};

bool is_terminal(const std::string &state)
{
    return state == "parsed" || state == "parse_failed" || state == "rejected";
}

} // namespace

SqliteRecentFiles::SqliteRecentFiles(store::Database &db) : db_(db) { }

std::vector<application::FileRow> SqliteRecentFiles::recent(std::int64_t since_unix_ns,
                                                            std::size_t limit,
                                                            std::string *error_code) const
{
    if (error_code != nullptr) {
        error_code->clear();
    }
    std::vector<application::FileRow> rows;
    if (limit == 0) {
        return rows;
    }
    const std::int64_t cap = static_cast<std::int64_t>(query_cap(limit));

    std::map<std::string, Entry> merged;

    // ---- Q1：窗口内的 occurrence ----
    {
        store::StoreError err;
        auto stmt = db_.prepare(kOccurrenceSql, &err);
        if (!stmt) {
            if (error_code != nullptr) {
                *error_code = err.code.empty() ? "prepare_failed" : err.code;
            }
            return rows;
        }
        if (!stmt->bind_int64(1, since_unix_ns).ok() || !stmt->bind_int64(2, cap).ok()) {
            if (error_code != nullptr) {
                *error_code = "bind_failed";
            }
            return rows;
        }
        for (;;) {
            store::StoreError step_err;
            const bool has_row = stmt->step(&step_err);
            if (!step_err.ok()) {
                if (error_code != nullptr) {
                    *error_code = step_err.code.empty() ? "query_failed" : step_err.code;
                }
                return {};
            }
            if (!has_row) {
                break;
            }
            const std::string key = stmt->column_text(0);
            const std::int64_t occurrence_id = stmt->column_int64(1);
            const std::string state = stmt->column_text(2);
            const std::int64_t discovered_ns = stmt->column_int64(4);

            Entry &e = merged[key];
            if (discovered_ns > e.last_ns) {
                e.last_ns = discovered_ns;
            }
            // 终结状态优先，其次取最近的一次（`occurrence_id` 单调递增）。
            const bool terminal = is_terminal(state);
            const bool better = (terminal && !e.best_terminal)
                    || (terminal == e.best_terminal && occurrence_id > e.best_id);
            if (better) {
                e.best_id = occurrence_id;
                e.best_terminal = terminal;
                e.state = state;
                e.reason = stmt->column_text(3);
                e.item_name = stmt->column_text(5);
                e.legacy_index = static_cast<int>(stmt->column_int64(6));
            }
        }
    }

    // ---- Q2：窗口内的文件版本（补文件名/大小/项目号）----
    {
        store::StoreError err;
        auto stmt = db_.prepare(kFileSql, &err);
        if (!stmt) {
            if (error_code != nullptr) {
                *error_code = err.code.empty() ? "prepare_failed" : err.code;
            }
            return rows;
        }
        if (!stmt->bind_int64(1, since_unix_ns).ok() || !stmt->bind_int64(2, cap).ok()) {
            if (error_code != nullptr) {
                *error_code = "bind_failed";
            }
            return rows;
        }
        for (;;) {
            store::StoreError step_err;
            const bool has_row = stmt->step(&step_err);
            if (!step_err.ok()) {
                if (error_code != nullptr) {
                    *error_code = step_err.code.empty() ? "query_failed" : step_err.code;
                }
                return {};
            }
            if (!has_row) {
                break;
            }
            Entry &e = merged[stmt->column_text(0)];
            e.display_name = stmt->column_text(1);
            e.path = stmt->column_text(2);
            e.bytes = static_cast<std::uint64_t>(stmt->column_int64(3));
            e.item_index = static_cast<int>(stmt->column_int64(4));
            const std::int64_t discovered_ns = stmt->column_int64(5);
            if (discovered_ns > e.last_ns) {
                e.last_ns = discovered_ns;
            }
        }
    }

    // ---- 合并成 FileRow ----
    rows.reserve(merged.size());
    for (const auto &it : merged) {
        const std::string &key = it.first;
        const Entry &e = it.second;
        application::FileRow row;
        row.id = key;
        row.discovered_at_unix_ns = e.last_ns;
        row.display_name = e.display_name;
        row.path = e.path;
        row.bytes = e.bytes;
        row.error_code = e.reason;
        row.test_item_name = e.item_name;
        row.test_item_index = e.item_index >= 0 ? e.item_index : e.legacy_index;

        const bool has_file_row = !e.display_name.empty() || !e.path.empty();
        if (!has_file_row) {
            const KeyParts parts = split_identity_key(key);
            row.path = parts.path;
            row.display_name = basename_of(parts.path);
            if (row.bytes == 0) {
                row.bytes = parts.size;
            }
        }
        row.parse_state = parse_state_of(e.state, has_file_row);
        row.archive_state = archive_state_of(e.state, has_file_row);
        if (row.error_code.empty() && row.parse_state == application::FileParseState::kFailed) {
            row.error_code = "parse_failed";
        }
        rows.push_back(std::move(row));
    }

    // 时间倒序；同一时刻按身份键倒序（**确定性**：轮询重排会让选中行乱跳）。
    std::stable_sort(rows.begin(), rows.end(),
                     [](const application::FileRow &a, const application::FileRow &b) {
                         if (a.discovered_at_unix_ns != b.discovered_at_unix_ns) {
                             return a.discovered_at_unix_ns > b.discovered_at_unix_ns;
                         }
                         return a.id > b.id;
                     });
    if (rows.size() > limit) {
        rows.resize(limit);
    }
    return rows;
}

} // namespace app
} // namespace dva
