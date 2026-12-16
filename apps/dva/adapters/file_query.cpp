// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `FileQueryAdapter` 的实现（S2-I2）

#include "adapters/file_query.h"

#include <algorithm>

namespace dva {
namespace app {
namespace {

bool parse_state_allowed(const application::FileFilter &f,
                         application::FileParseState s)
{
    if (f.parse_state.empty()) {
        return true;
    }
    return std::find(f.parse_state.begin(), f.parse_state.end(), s) != f.parse_state.end();
}

bool archive_state_allowed(const application::FileFilter &f,
                           application::FileArchiveState s)
{
    if (f.archive_state.empty()) {
        return true;
    }
    return std::find(f.archive_state.begin(), f.archive_state.end(), s) != f.archive_state.end();
}

bool project_allowed(const application::FileFilter &f, int index)
{
    if (f.test_item_index.empty()) {
        return true;
    }
    return std::find(f.test_item_index.begin(), f.test_item_index.end(), index)
           != f.test_item_index.end();
}

/// 游标编码：`<sort_key_number>|<id>`。不透明（UI 不解析），但可逆——
/// 翻页要能回到"上一页最后一行之后"。
std::string encode_cursor(const application::FileRow &row, application::FileSortKey sort)
{
    if (sort == application::FileSortKey::kNameAsc) {
        return "n|" + row.display_name + "|" + row.id;
    }
    return "t|" + std::to_string(row.discovered_at_unix_ns) + "|" + row.id;
}

bool after_cursor(const application::FileRow &row, application::FileSortKey sort,
                  const std::string &cursor)
{
    if (cursor.empty()) {
        return true;
    }
    const std::size_t bar = cursor.find('|');
    if (bar == std::string::npos) {
        return true; // 坏游标当作从头开始，不静默返回空
    }
    const char kind = cursor[0];
    const std::size_t bar2 = cursor.find('|', bar + 1);
    if (bar2 == std::string::npos) {
        return true;
    }
    const std::string key = cursor.substr(bar + 1, bar2 - bar - 1);
    const std::string id = cursor.substr(bar2 + 1);

    if (sort == application::FileSortKey::kNameAsc || kind == 'n') {
        if (row.display_name != key) {
            return row.display_name > key;
        }
        return row.id > id;
    }
    std::int64_t ts = 0;
    try {
        ts = std::stoll(key);
    } catch (...) {
        return true; // 坏游标：从头开始，不静默返回空
    }
    if (row.discovered_at_unix_ns != ts) {
        // 降序：更小的 ts 排在后面；升序：更大的 ts 排在后面。
        return sort == application::FileSortKey::kDiscoveredAtDesc
                   ? row.discovered_at_unix_ns < ts
                   : row.discovered_at_unix_ns > ts;
    }
    return row.id > id;
}

} // namespace

void FileQueryAdapter::upsert(application::FileRow row)
{
    rows_[row.id] = std::move(row);
}

void FileQueryAdapter::set_parse_state(const application::FileId &id,
                                       application::FileParseState state,
                                       const std::string &error_code)
{
    const auto it = rows_.find(id);
    if (it == rows_.end()) {
        return;
    }
    it->second.parse_state = state;
    it->second.error_code = error_code;
}

void FileQueryAdapter::clear()
{
    rows_.clear();
}

void FileQueryAdapter::set_error(application::FileQueryError error)
{
    error_ = std::move(error);
}

void FileQueryAdapter::clear_error()
{
    error_ = application::FileQueryError{};
}

std::size_t FileQueryAdapter::size() const
{
    return rows_.size();
}

application::FileQueryPage FileQueryAdapter::list(const application::FileFilter &filter,
                                                 application::FileSortKey sort,
                                                 const std::string &cursor,
                                                 std::size_t limit)
{
    application::FileQueryPage page;
    page.scope = application::QueryScope::kSession; // S2 只有会话域

    // 注入的错误优先：**不是空列表**（空列表会被读成"没有文件"）。
    if (error_.kind != application::FileQueryError::Kind::kNone) {
        page.error = error_;
        return page;
    }

    std::vector<application::FileRow> matched;
    matched.reserve(rows_.size());
    for (const auto &kv : rows_) {
        const application::FileRow &r = kv.second;
        if (!project_allowed(filter, r.test_item_index)) {
            continue;
        }
        if (!parse_state_allowed(filter, r.parse_state)
            || !archive_state_allowed(filter, r.archive_state)) {
            continue;
        }
        if (filter.discovered_from_unix_ns != 0
            && r.discovered_at_unix_ns < filter.discovered_from_unix_ns) {
            continue;
        }
        if (filter.discovered_to_unix_ns != 0
            && r.discovered_at_unix_ns > filter.discovered_to_unix_ns) {
            continue;
        }
        if (!filter.name_substring.empty()
            && r.display_name.find(filter.name_substring) == std::string::npos) {
            continue;
        }
        matched.push_back(r);
    }

    std::sort(matched.begin(), matched.end(),
              [sort](const application::FileRow &a, const application::FileRow &b) {
                  if (sort == application::FileSortKey::kNameAsc) {
                      if (a.display_name != b.display_name) {
                          return a.display_name < b.display_name;
                      }
                      return a.id < b.id;
                  }
                  if (a.discovered_at_unix_ns != b.discovered_at_unix_ns) {
                      return sort == application::FileSortKey::kDiscoveredAtDesc
                                 ? a.discovered_at_unix_ns > b.discovered_at_unix_ns
                                 : a.discovered_at_unix_ns < b.discovered_at_unix_ns;
                  }
                  // 同时间戳按 id 兜底：否则两行的相对顺序取决于容器遍历，
                  // 翻页会漏/重（CQ-12 的判据）。
                  return a.id < b.id;
              });

    // total 是**过滤后的总数**（精确：本实现全在内存里，扫一遍就是精确值）。
    page.total = matched.size();
    page.total_exact = true;

    const std::size_t cap = limit == 0 ? matched.size() : limit;
    std::size_t skipped = 0;
    for (const application::FileRow &r : matched) {
        if (!after_cursor(r, sort, cursor)) {
            ++skipped;
            continue;
        }
        if (page.rows.size() == cap) {
            break;
        }
        page.rows.push_back(r);
    }
    // 还有剩余才给游标：`skipped + 本页` 小于总数说明后面还有行。
    if (page.rows.size() == cap && skipped + page.rows.size() < page.total) {
        page.next_cursor = encode_cursor(page.rows.back(), sort);
    }
    return page;
}

} // namespace app
} // namespace dva
