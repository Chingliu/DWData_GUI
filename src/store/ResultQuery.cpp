// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果清单与趋势查询的实现（P7-A4）。规则见头注释。
//
// 实现上只有一件事值得说：**WHERE 是拼出来的，但每个值都是绑定的**。
// 拼字符串是为了 IN 列表长度可变；值一律走 `?`，否则一个带引号的项目名就能
// 把整条 SQL 改写掉。

#include "dva/store/ResultQuery.h"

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

/// 按顺序绑参数的小工具：拼 SQL 时数不清占位符是常态，这里让"拼"和"绑"同步进行。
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

/// 把过滤条件拼进 `where`，同时把值绑进 `binder`。
///
/// 顺序必须与 `in_list` 的占位符顺序一致；这是唯一容易错的地方，所以两件事写在
/// 同一个函数里，改一个就必然看见另一个。
/// 把七维条件写进 `sql`（非空时）并/或绑进 `binder`（非空时）。
///
/// **两件事写在同一个函数里**：分开写迟早有一处漏改，而症状是"某个维度的值绑到了
/// 另一个维度上"——查询不报错，结果悄悄不对。
void apply_filters(const ResultQuerySpec &spec, std::string *sql, Binder *binder)
{
    if (!spec.test_item_index.empty()) {
        if (sql != nullptr)
            *sql += " AND r.test_item_index IN (" + in_list(spec.test_item_index.size()) + ")";
        for (std::int64_t v : spec.test_item_index) {
            if (binder != nullptr)
                binder->bind_int(v);
        }
    }
    if (!spec.test_item_ids.empty()) {
        // 稳定 ID 过滤与旧索引过滤是**两个维度**：v2 之前的结果 `test_item_id=''`，
        // 用 ID 过滤时它们不会命中，这是正确的（我们不知道它们属于哪个项目）。
        if (sql != nullptr)
            *sql += " AND r.test_item_id IN (" + in_list(spec.test_item_ids.size()) + ")";
        for (const std::string &v : spec.test_item_ids) {
            if (binder != nullptr)
                binder->bind_text(v);
        }
    }
    if (!spec.file_identity_keys.empty()) {
        // `COALESCE` 与 SELECT 里的写法一致：没有 files 行的结果，行里报的是空串，
        // 过滤也应当能用空串命中它。用裸 `f.identity_key` 时 `NULL IN ('')` 是 NULL，
        // 那些行会**既不在"全部"里也不在任何过滤结果里**——两个视图对不上。
        if (sql != nullptr) {
            *sql += " AND COALESCE(f.identity_key,'') IN ("
                    + in_list(spec.file_identity_keys.size()) + ")";
        }
        for (const std::string &v : spec.file_identity_keys) {
            if (binder != nullptr)
                binder->bind_text(v);
        }
    }
    if (!spec.batch_ids.empty()) {
        if (sql != nullptr)
            *sql += " AND r.batch_id IN (" + in_list(spec.batch_ids.size()) + ")";
        for (std::int64_t v : spec.batch_ids) {
            if (binder != nullptr)
                binder->bind_int(v);
        }
    }
    if (!spec.op_ids.empty()) {
        if (sql != nullptr)
            *sql += " AND r.op_id IN (" + in_list(spec.op_ids.size()) + ")";
        for (const std::string &v : spec.op_ids) {
            if (binder != nullptr)
                binder->bind_text(v);
        }
    }
    if (!spec.channel_ids.empty()) {
        if (sql != nullptr)
            *sql += " AND r.channel_id IN (" + in_list(spec.channel_ids.size()) + ")";
        for (std::int64_t v : spec.channel_ids) {
            if (binder != nullptr)
                binder->bind_int(v);
        }
    }
    if (!spec.terminal_states.empty()) {
        if (sql != nullptr)
            *sql += " AND r.terminal_state IN (" + in_list(spec.terminal_states.size()) + ")";
        for (int v : spec.terminal_states) {
            if (binder != nullptr)
                binder->bind_int(v);
        }
    }
    if (!spec.persistence_states.empty()) {
        if (sql != nullptr)
            *sql += " AND r.persistence IN (" + in_list(spec.persistence_states.size()) + ")";
        for (int v : spec.persistence_states) {
            if (binder != nullptr)
                binder->bind_int(v);
        }
    }
    if (!spec.qualities.empty()) {
        if (sql != nullptr)
            *sql += " AND r.quality IN (" + in_list(spec.qualities.size()) + ")";
        for (int v : spec.qualities) {
            if (binder != nullptr)
                binder->bind_int(v);
        }
    }
    if (spec.from_ms != 0) {
        if (sql != nullptr)
            *sql += " AND r.finished_unix_ms >= ?";
        if (binder != nullptr)
            binder->bind_int(spec.from_ms);
    }
    if (spec.to_ms != 0) {
        if (sql != nullptr)
            *sql += " AND r.finished_unix_ms <= ?";
        if (binder != nullptr)
            binder->bind_int(spec.to_ms);
    }
}

/// 游标 `v1|<finished_unix_ms>|<result_id>`。解析失败返回 false（不静默从头开始：
/// 那会让"翻到第 5 页突然回到第 1 页"看起来像列表在闪）。
bool parse_cursor(const std::string &cursor, std::int64_t *ts, std::int64_t *id)
{
    if (cursor.rfind("v1|", 0) != 0) {
        return false;
    }
    const std::string rest = cursor.substr(3);
    const auto bar = rest.find('|');
    if (bar == std::string::npos) {
        return false;
    }
    try {
        *ts = std::stoll(rest.substr(0, bar));
        *id = std::stoll(rest.substr(bar + 1));
    } catch (...) {
        return false;
    }
    return true;
}

} // namespace

StoreError query_results(Database &db, const ResultQuerySpec &spec, const std::string &cursor,
                         std::size_t limit, ResultQueryResult *out)
{
    if (out == nullptr) {
        return fail(code::kMisuse, "query_results: out is null");
    }
    if (limit == 0) {
        // `LIMIT 0` 会返回空页且没有 next_cursor，看起来像"没有数据"。
        return fail(code::kMisuse, "query_results: limit must be positive");
    }
    if (spec.from_ms != 0 && spec.to_ms != 0 && spec.from_ms > spec.to_ms) {
        return fail(code::kMisuse, "query_results: from_ms > to_ms");
    }

    std::int64_t cur_ts = 0;
    std::int64_t cur_id = 0;
    const bool has_cursor = !cursor.empty();
    if (has_cursor && !parse_cursor(cursor, &cur_ts, &cur_id)) {
        return fail(code::kMisuse, "query_results: bad cursor '" + cursor + "'");
    }

    const std::string select_list =
            "SELECT r.result_id, COALESCE(f.identity_key,''), r.op_id, r.op_version,"
            " r.channel_id, r.finished_unix_ms, r.terminal_state, r.persistence,"
            " r.quality, r.payload_bytes, r.payload_state, r.run_id, r.batch_id,"
            " r.input_fingerprint, r.test_item_id, r.test_item_name, r.test_item_snapshot_id,"
            // 来源（设计 §7.5）：经 `run_id → runs.source_occurrence_id` 取，不靠
            // `results.file_pk` 猜。旧行/导入行 run 为 NULL 或没挂 Occurrence →
            // 这几列全 NULL，UI 显示 `Legacy/Unknown`。
            " so.occurrence_id, so.origin, so.state, so.monitor_session_id, so.import_batch_id,"
            // 结果记录页要显示的"实质字段"：只查库里已有的事实，不猜、不读载荷。
            " r.started_unix_ms, COALESCE(r.engine_id,''), COALESCE(r.engine_version,''),"
            " COALESCE(r.operator_name,''), COALESCE(f.display_name,''),"
            " (SELECT COUNT(*) FROM result_outputs o WHERE o.result_id = r.result_id),"
            " r.feature_id"
            " FROM results r"
            " LEFT JOIN files f ON f.file_pk = r.file_pk"
            " LEFT JOIN runs ru ON ru.run_id = r.run_id"
            " LEFT JOIN source_occurrences so ON so.occurrence_id = ru.source_occurrence_id";

    // ---- 拼 WHERE（只拼字符串）--------------------------------------------
    std::string where = " WHERE 1=1";
    apply_filters(spec, &where, nullptr);
    if (has_cursor) {
        where += " AND (r.finished_unix_ms, r.result_id) < (?, ?)";
    }

    StoreError err;
    auto stmt = db.prepare(select_list + where
                                   + " ORDER BY r.finished_unix_ms DESC, r.result_id DESC LIMIT ?",
                           &err);
    if (!stmt) {
        return err;
    }

    // ---- 绑参数（顺序与上面拼字符串的顺序**逐条对应**）---------------------
    //
    // 同一个 `apply_filters` 走两遍：一遍只拼 SQL，一遍只绑值。写成两个函数的话，
    // 迟早有一处漏改——而症状是"某个维度的值绑到了另一个维度上"，查询不报错、
    // 结果悄悄不对。
    Binder binder{ *stmt, 1 };
    apply_filters(spec, nullptr, &binder);
    if (has_cursor) {
        binder.bind_int(cur_ts);
        binder.bind_int(cur_id);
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
        ResultQueryRow r;
        r.result_id = stmt->column_int64(0);
        r.file_identity_key = stmt->column_text(1);
        r.op_id = stmt->column_text(2);
        r.op_version = stmt->column_text(3);
        r.channel_id = stmt->column_int64(4);
        r.finished_unix_ms = stmt->column_int64(5);
        r.terminal_state = static_cast<int>(stmt->column_int64(6));
        r.persistence = static_cast<int>(stmt->column_int64(7));
        r.quality = static_cast<int>(stmt->column_int64(8));
        r.payload_bytes = stmt->column_int64(9);
        r.payload_state = static_cast<int>(stmt->column_int64(10));
        if (!stmt->column_is_null(11)) {
            r.run_id = stmt->column_int64(11);
        }
        if (!stmt->column_is_null(12)) {
            r.batch_id = stmt->column_int64(12);
        }
        r.input_fingerprint = stmt->column_text(13);
        r.test_item_id = stmt->column_text(14);
        r.test_item_name = stmt->column_text(15);
        r.test_item_snapshot_id = stmt->column_text(16);
        if (!stmt->column_is_null(17)) {
            r.source_occurrence_id = stmt->column_int64(17);
        }
        if (!stmt->column_is_null(18)) {
            r.origin = static_cast<int>(stmt->column_int64(18));
        }
        if (!stmt->column_is_null(19)) {
            r.occurrence_state = stmt->column_text(19);
        }
        if (!stmt->column_is_null(20)) {
            r.monitor_session_id = stmt->column_int64(20);
        }
        if (!stmt->column_is_null(21)) {
            r.import_batch_id = stmt->column_int64(21);
        }
        r.started_unix_ms = stmt->column_int64(22);
        r.engine_id = stmt->column_text(23);
        r.engine_version = stmt->column_text(24);
        r.operator_name = stmt->column_text(25);
        r.file_display_name = stmt->column_text(26);
        r.output_count = stmt->column_int64(27);
        if (!stmt->column_is_null(28)) {
            r.feature_id = static_cast<int>(stmt->column_int64(28));
        }
        out->rows.push_back(std::move(r));
    }

    // 多取一行判断"还有没有下一页"。
    out->next_cursor.clear();
    if (out->rows.size() > limit) {
        out->rows.pop_back();
        const ResultQueryRow &last = out->rows.back();
        out->next_cursor = "v1|" + std::to_string(last.finished_unix_ms) + "|"
                + std::to_string(last.result_id);
    }

    // ---- total（同一组 WHERE，但不带游标）---------------------------------
    {
        std::string count_where = " WHERE 1=1";
        apply_filters(spec, &count_where, nullptr);
        auto count_stmt = db.prepare("SELECT COUNT(*) FROM results r"
                                     " LEFT JOIN files f ON f.file_pk = r.file_pk"
                                             + count_where,
                                     &err);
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

StoreError query_trend(Database &db, const TrendSpec &spec, TrendResult *out)
{
    if (out == nullptr) {
        return fail(code::kMisuse, "query_trend: out is null");
    }
    out->points.clear();
    out->excluded = 0;

    std::string where = " WHERE r.feature_id = ? AND r.channel_id = ? AND r.test_item_index = ?";
    if (spec.run_id.has_value()) {
        where += " AND r.run_id = ?";
    }
    if (!spec.op_version.empty()) {
        where += " AND r.op_version = ?";
    }

    StoreError err;
    auto stmt = db.prepare("SELECT p.t_s, p.value, p.result_id FROM feature_points p"
                           " JOIN results r ON r.result_id = p.result_id"
                                   + where + " ORDER BY p.t_s, p.result_id",
                           &err);
    if (!stmt) {
        return err;
    }
    int index = 1;
    stmt->bind_int64(index++, spec.feature_id);
    stmt->bind_int64(index++, spec.channel_id);
    stmt->bind_int64(index++, spec.test_item_index);
    if (spec.run_id.has_value()) {
        stmt->bind_int64(index++, *spec.run_id);
    }
    if (!spec.op_version.empty()) {
        stmt->bind_text(index++, spec.op_version);
    }

    for (;;) {
        StoreError step_err;
        const bool row = stmt->step(&step_err);
        if (!step_err.ok()) {
            return step_err;
        }
        if (!row) {
            break;
        }
        TrendPoint p;
        p.t_s = stmt->column_double(0);
        p.value = stmt->column_double(1);
        p.result_id = stmt->column_int64(2);
        out->points.push_back(p);
    }

    // "有 N 条未参与"：同维度下没有段起点的结果。不显示这个数字，用户会以为数据丢了。
    auto count_stmt = db.prepare(
            "SELECT COUNT(*) FROM results r" + where + " AND r.segment_start_s IS NULL", &err);
    if (count_stmt) {
        int ci = 1;
        count_stmt->bind_int64(ci++, spec.feature_id);
        count_stmt->bind_int64(ci++, spec.channel_id);
        count_stmt->bind_int64(ci++, spec.test_item_index);
        if (spec.run_id.has_value()) {
            count_stmt->bind_int64(ci++, *spec.run_id);
        }
        if (!spec.op_version.empty()) {
            count_stmt->bind_text(ci++, spec.op_version);
        }
        StoreError step_err;
        out->excluded = count_stmt->step(&step_err) ? count_stmt->column_int64(0) : 0;
        if (!step_err.ok()) {
            return step_err;
        }
    }
    return StoreError{};
}

} // namespace store
} // namespace dva
