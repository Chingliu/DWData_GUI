// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 源文件清单查询的实现（P7-A4）。规则见头注释。

#include "dva/store/FileQuery.h"

#include <string>
#include <utility>

namespace dva {
namespace store {
namespace {

StoreError fail(const char *code_value, std::string detail)
{
    StoreError err;
    err.code = code_value;
    err.detail = std::move(detail);
    return err;
}

struct Binder
{
    Statement &stmt;
    int index = 1;

    void bind_int(std::int64_t v) { stmt.bind_int64(index++, v); }
    void bind_text(const std::string &v) { stmt.bind_text(index++, v); }
};

std::string in_list(std::size_t n)
{
    std::string s;
    for (std::size_t i = 0; i < n; ++i) {
        s += (i == 0) ? "?" : ",?";
    }
    return s;
}

/// 条件与绑定写在同一个函数里，两遍调用（一遍只拼、一遍只绑），顺序由构造保证。
void apply_filters(const FileQuerySpec &spec, std::string *sql, Binder *binder)
{
    if (!spec.test_item_index.empty()) {
        if (sql != nullptr) {
            *sql += " AND test_item_index IN (" + in_list(spec.test_item_index.size()) + ")";
        }
        for (std::int64_t v : spec.test_item_index) {
            if (binder != nullptr)
                binder->bind_int(v);
        }
    }
    if (!spec.parse_states.empty()) {
        if (sql != nullptr) {
            *sql += " AND parse_state IN (" + in_list(spec.parse_states.size()) + ")";
        }
        for (int v : spec.parse_states) {
            if (binder != nullptr)
                binder->bind_int(v);
        }
    }
    if (!spec.archive_states.empty()) {
        if (sql != nullptr) {
            *sql += " AND archive_state IN (" + in_list(spec.archive_states.size()) + ")";
        }
        for (int v : spec.archive_states) {
            if (binder != nullptr)
                binder->bind_int(v);
        }
    }
    if (spec.discovered_from_ns != 0) {
        if (sql != nullptr)
            *sql += " AND discovered_unix_ns >= ?";
        if (binder != nullptr)
            binder->bind_int(spec.discovered_from_ns);
    }
    if (spec.discovered_to_ns != 0) {
        if (sql != nullptr)
            *sql += " AND discovered_unix_ns <= ?";
        if (binder != nullptr)
            binder->bind_int(spec.discovered_to_ns);
    }
    if (!spec.name_substring.empty()) {
        // LIKE 的 `%` 只加在两端，转义交给 SQLite（本项目的文件名里没有 % 与 _ 的
        // 约定，出现时按通配符处理是可接受的：这是**搜索**，不是精确匹配）。
        if (sql != nullptr)
            *sql += " AND display_name LIKE ?";
        if (binder != nullptr)
            binder->bind_text("%" + spec.name_substring + "%");
    }
}

const char *order_by(int sort_key)
{
    switch (sort_key) {
    case 1:
        return " ORDER BY discovered_unix_ns ASC, file_pk ASC";
    case 2:
        return " ORDER BY display_name ASC, file_pk ASC";
    default:
        return " ORDER BY discovered_unix_ns DESC, file_pk DESC";
    }
}

/// 游标：三种排序键三种编码。`v1|<主键值>|<file_pk>`。
///
/// 解析失败返回 false —— 不静默从头开始（那会让"翻到第 5 页突然回到第 1 页"
/// 看起来像列表在闪）。
bool parse_cursor(const std::string &cursor, std::int64_t *key, std::int64_t *pk, bool *is_text_key)
{
    if (cursor.rfind("v1|", 0) != 0) {
        return false;
    }
    const std::string rest = cursor.substr(3);
    const auto bar = rest.find('|');
    if (bar == std::string::npos) {
        return false;
    }
    const std::string head = rest.substr(0, bar);
    try {
        *pk = std::stoll(rest.substr(bar + 1));
    } catch (...) {
        return false;
    }
    // 名字排序时 head 是文本，其余是整数。
    *is_text_key = head.empty() || head[0] < '0' || head[0] > '9';
    if (!*is_text_key) {
        try {
            *key = std::stoll(head);
        } catch (...) {
            return false;
        }
    }
    return true;
}

} // namespace

StoreError query_files(Database &db, const FileQuerySpec &spec, const std::string &cursor,
                       std::size_t limit, FileQueryResult *out)
{
    if (out == nullptr) {
        return fail(code::kMisuse, "query_files: out is null");
    }
    if (limit == 0) {
        return fail(code::kMisuse, "query_files: limit must be positive");
    }
    if (spec.discovered_from_ns != 0 && spec.discovered_to_ns != 0
        && spec.discovered_from_ns > spec.discovered_to_ns) {
        return fail(code::kMisuse, "query_files: discovered_from > discovered_to");
    }

    // 游标里要带"文本主键"（名字排序），所以这里用完整游标串而不是只取整数。
    std::string cursor_head;
    std::int64_t cursor_key = 0;
    std::int64_t cursor_pk = 0;
    bool text_key = false;
    const bool has_cursor = !cursor.empty();
    if (has_cursor) {
        if (!parse_cursor(cursor, &cursor_key, &cursor_pk, &text_key)) {
            return fail(code::kMisuse, "query_files: bad cursor '" + cursor + "'");
        }
        const std::string rest = cursor.substr(3);
        cursor_head = rest.substr(0, rest.find('|'));
    }

    const std::string select_list =
            "SELECT file_pk, identity_key, display_name, canonical_path, test_item_index,"
            " parse_state, archive_state, discovered_unix_ns, size_bytes, error_code FROM files";

    std::string where = " WHERE 1=1";
    apply_filters(spec, &where, nullptr);

    // 游标条件：方向必须与排序方向一致，否则翻页会漏行或重行。
    if (has_cursor) {
        switch (spec.sort_key) {
        case 1:
            where += " AND (discovered_unix_ns, file_pk) > (?, ?)";
            break;
        case 2:
            where += " AND (display_name, file_pk) > (?, ?)";
            break;
        default:
            where += " AND (discovered_unix_ns, file_pk) < (?, ?)";
            break;
        }
    }

    StoreError err;
    auto stmt = db.prepare(select_list + where + order_by(spec.sort_key) + " LIMIT ?", &err);
    if (!stmt) {
        return err;
    }

    Binder binder{ *stmt, 1 };
    apply_filters(spec, nullptr, &binder);
    if (has_cursor) {
        if (spec.sort_key == 2) {
            binder.bind_text(cursor_head);
        } else {
            binder.bind_int(cursor_key);
        }
        binder.bind_int(cursor_pk);
    }
    binder.bind_int(static_cast<std::int64_t>(limit) + 1);

    out->rows.clear();
    for (;;) {
        StoreError step_err;
        const bool row = stmt->step(&step_err);
        if (!step_err.ok()) {
            return step_err;
        }
        if (!row) {
            break;
        }
        FileQueryRow r;
        r.file_pk = stmt->column_int64(0);
        r.identity_key = stmt->column_text(1);
        r.display_name = stmt->column_text(2);
        r.canonical_path = stmt->column_text(3);
        r.test_item_index = stmt->column_int64(4);
        r.parse_state = static_cast<int>(stmt->column_int64(5));
        r.archive_state = static_cast<int>(stmt->column_int64(6));
        r.discovered_unix_ns = stmt->column_int64(7);
        r.size_bytes = stmt->column_int64(8);
        r.error_code = stmt->column_text(9);
        out->rows.push_back(std::move(r));
    }

    out->next_cursor.clear();
    if (out->rows.size() > limit) {
        out->rows.pop_back();
        const FileQueryRow &last = out->rows.back();
        const std::string head =
                (spec.sort_key == 2) ? last.display_name : std::to_string(last.discovered_unix_ns);
        out->next_cursor = "v1|" + head + "|" + std::to_string(last.file_pk);
    }

    {
        std::string count_where = " WHERE 1=1";
        apply_filters(spec, &count_where, nullptr);
        auto count_stmt = db.prepare("SELECT COUNT(*) FROM files" + count_where, &err);
        if (!count_stmt) {
            return err;
        }
        Binder count_binder{ *count_stmt, 1 };
        apply_filters(spec, nullptr, &count_binder);
        StoreError step_err;
        out->total = count_stmt->step(&step_err) ? count_stmt->column_int64(0) : 0;
        if (!step_err.ok()) {
            return step_err;
        }
    }
    return StoreError{};
}

} // namespace store
} // namespace dva
