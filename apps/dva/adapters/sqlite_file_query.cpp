// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 文件清单的持久域实现（P7-A4）。

#include "sqlite_file_query.h"

#include "dva/store/FileQuery.h"

namespace dva {
namespace app {

SqliteFileQuery::SqliteFileQuery(store::Database &db) : db_(db) { }

application::FileQueryPage SqliteFileQuery::list(const application::FileFilter &filter,
                                                 application::FileSortKey sort,
                                                 const std::string &cursor,
                                                 std::size_t limit)
{
    application::FileQueryPage page;
    page.scope = application::QueryScope::kPersistent;

    if (limit == 0) {
        page.error.kind = application::FileQueryError::Kind::kInvalidRange;
        page.error.code = "limit_zero";
        return page;
    }

    store::FileQuerySpec spec;
    for (int v : filter.test_item_index) {
        spec.test_item_index.push_back(v);
    }
    for (application::FileParseState v : filter.parse_state) {
        spec.parse_states.push_back(static_cast<int>(v));
    }
    for (application::FileArchiveState v : filter.archive_state) {
        spec.archive_states.push_back(static_cast<int>(v));
    }
    spec.discovered_from_ns = filter.discovered_from_unix_ns;
    spec.discovered_to_ns = filter.discovered_to_unix_ns;
    spec.name_substring = filter.name_substring;
    spec.sort_key = static_cast<int>(sort);

    if (spec.discovered_from_ns != 0 && spec.discovered_to_ns != 0
        && spec.discovered_from_ns > spec.discovered_to_ns) {
        page.error.kind = application::FileQueryError::Kind::kInvalidRange;
        page.error.code = "invalid_range";
        return page;
    }

    store::FileQueryResult result;
    const store::StoreError err = store::query_files(db_, spec, cursor, limit, &result);
    if (!err.ok()) {
        page.error.kind = application::FileQueryError::Kind::kInternal;
        page.error.code = err.code;
        page.error.detail = err.detail;
        return page;
    }

    page.rows.reserve(result.rows.size());
    for (const store::FileQueryRow &r : result.rows) {
        application::FileRow row;
        row.id = r.identity_key; // `FileId` 就是 identity_key（`FileQuery.h:35`）
        row.display_name = r.display_name;
        row.path = r.canonical_path;
        row.test_item_index = static_cast<int>(r.test_item_index);
        row.parse_state = static_cast<application::FileParseState>(r.parse_state);
        row.archive_state = static_cast<application::FileArchiveState>(r.archive_state);
        row.discovered_at_unix_ns = r.discovered_unix_ns;
        row.bytes = static_cast<std::uint64_t>(r.size_bytes);
        row.error_code = r.error_code;
        page.rows.push_back(std::move(row));
    }

    page.next_cursor = result.next_cursor;
    page.total = static_cast<std::uint64_t>(result.total < 0 ? 0 : result.total);
    page.total_exact = true; // COUNT(*)，不是估算
    return page;
}

} // namespace app
} // namespace dva
