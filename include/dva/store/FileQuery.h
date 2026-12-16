// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 源文件清单查询（P7-A4 / T-STORE-019 的持久域）
//
// ## 与 `IFileQuery` 的差别只有一处：排序键
//
// 端口要求"排序键必须是原始类型，不是显示字符串"（`FileQuery.h:125-126`）。
// 所以游标按排序键分三种编码，而不是一个通用的 `rowid`——用 `rowid` 的话，
// 换排序键时游标语义就变了，而 UI 拿着旧游标会静默翻到错误的位置。
//
// ## `name_substring` 走 LIKE，不走索引
//
// 40 万行全扫约 100 ms（设计 Q-5 已定：本版不做 FTS5）。这是**已知代价**，
// 写在注释里而不是等人来"优化"——真要优化得先加虚表与一套迁移。

#pragma once

#include "dva/store/Database.h"

#include <cstdint>
#include <string>
#include <vector>

namespace dva {
namespace store {

struct FileQuerySpec
{
    std::vector<std::int64_t> test_item_index;
    std::vector<int> parse_states; ///< `FileParseState` 数值
    std::vector<int> archive_states; ///< `FileArchiveState` 数值
    std::int64_t discovered_from_ns = 0; ///< 0 = 不限
    std::int64_t discovered_to_ns = 0;
    std::string name_substring; ///< 空 = 不过滤
    /// 0 = discovered DESC；1 = discovered ASC；2 = name ASC（与 `FileSortKey` 一致）
    int sort_key = 0;
};

struct FileQueryRow
{
    std::int64_t file_pk = 0;
    std::string identity_key;
    std::string display_name;
    std::string canonical_path;
    std::int64_t test_item_index = -1;
    int parse_state = 0;
    int archive_state = 0;
    std::int64_t discovered_unix_ns = 0;
    std::int64_t size_bytes = 0;
    std::string error_code;
};

struct FileQueryResult
{
    std::vector<FileQueryRow> rows;
    std::string next_cursor;
    std::int64_t total = 0;
};

StoreError query_files(Database &db, const FileQuerySpec &spec, const std::string &cursor,
                       std::size_t limit, FileQueryResult *out);

} // namespace store
} // namespace dva
