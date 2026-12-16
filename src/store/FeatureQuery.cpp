// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `feature_points` 的只读查询。与 `ResultQuery.cpp` 同样的两条纪律：
//   ① 条件字符串与绑定值在同一次遍历里生成，避免维度错位；
//   ② 游标是 keyset，不用 OFFSET（点按 t_s 排，同秒可能落多个点）。

#include "dva/store/FeatureQuery.h"

#include <string>

namespace dva {
namespace store {
namespace {

struct Binder
{
    Statement &stmt;
    int index = 1;

    void bind_int(std::int64_t v) { stmt.bind_int64(index++, v); }
    void bind_double(double v) { stmt.bind_double(index++, v); }
};

struct Cursor
{
    double t_s = 0.0;
    std::int64_t result_id = 0;
    std::int64_t point_index = 0;
};

bool parse_cursor(const std::string &text, Cursor *out)
{
    if (text.rfind("v1|", 0) != 0) {
        return false;
    }
    const std::string body = text.substr(3);
    std::size_t pos = 0;
    try {
        double t = std::stod(body, &pos);
        if (pos >= body.size() || body[pos] != '|') {
            return false;
        }
        std::size_t next = 0;
        std::int64_t id = std::stoll(body.substr(pos + 1), &next);
        pos = pos + 1 + next;
        if (pos >= body.size() || body[pos] != '|') {
            return false;
        }
        std::int64_t idx = std::stoll(body.substr(pos + 1), &next);
        if (pos + 1 + next != body.size()) {
            return false;
        }
        out->t_s = t;
        out->result_id = id;
        out->point_index = idx;
        return true;
    } catch (...) {
        return false; // 坏游标 = misuse，不静默从头开始
    }
}

/// 与 `query_feature_points` 一一对应的条件生成（拼 SQL 与绑值同步）。
void apply_filters(const FeaturePointQuerySpec &spec, std::string *sql, Binder *binder)
{
    if (spec.result_id != 0) {
        if (sql != nullptr) {
            *sql += " AND p.result_id = ?";
        }
        if (binder != nullptr) {
            binder->bind_int(spec.result_id);
        }
    }
    if (spec.feature_id.has_value()) {
        if (sql != nullptr) {
            *sql += " AND r.feature_id = ?";
        }
        if (binder != nullptr) {
            binder->bind_int(*spec.feature_id);
        }
    }
    if (spec.t_from_s.has_value()) {
        if (sql != nullptr) {
            *sql += " AND p.t_s >= ?";
        }
        if (binder != nullptr) {
            binder->bind_double(*spec.t_from_s);
        }
    }
    if (spec.t_to_s.has_value()) {
        if (sql != nullptr) {
            *sql += " AND p.t_s <= ?";
        }
        if (binder != nullptr) {
            binder->bind_double(*spec.t_to_s);
        }
    }
    if (spec.value_from.has_value()) {
        if (sql != nullptr) {
            *sql += " AND p.value >= ?";
        }
        if (binder != nullptr) {
            binder->bind_double(*spec.value_from);
        }
    }
    if (spec.value_to.has_value()) {
        if (sql != nullptr) {
            *sql += " AND p.value <= ?";
        }
        if (binder != nullptr) {
            binder->bind_double(*spec.value_to);
        }
    }
}

StoreError misuse(const char *code, const char *detail)
{
    StoreError e;
    e.code = code;
    e.detail = detail;
    return e;
}

} // namespace

StoreError query_feature_points(Database &db, const FeaturePointQuerySpec &spec,
                                FeaturePointQueryPage *out)
{
    if (out == nullptr || spec.limit == 0) {
        return misuse("feature_query_misuse", "out 为空或 limit=0");
    }
    Cursor cursor;
    bool has_cursor = false;
    if (!spec.cursor.empty()) {
        if (!parse_cursor(spec.cursor, &cursor)) {
            return misuse("feature_query_bad_cursor", spec.cursor.c_str());
        }
        has_cursor = true;
    }

    std::string where = " WHERE 1=1";
    apply_filters(spec, &where, nullptr);
    if (has_cursor) {
        where += " AND (p.t_s, p.result_id, p.point_index) > (?, ?, ?)";
    }
    const std::string sql =
            "SELECT p.result_id, p.point_index, COALESCE(r.feature_id,0), p.t_s, p.value"
            " FROM feature_points p"
            " JOIN results r ON r.result_id = p.result_id"
            + where
            + " ORDER BY p.t_s, p.result_id, p.point_index LIMIT ?";

    StoreError err;
    auto stmt = db.prepare(sql, &err);
    if (!stmt) {
        return err;
    }
    Binder binder{ *stmt, 1 };
    apply_filters(spec, nullptr, &binder);
    if (has_cursor) {
        binder.bind_double(cursor.t_s);
        binder.bind_int(cursor.result_id);
        binder.bind_int(cursor.point_index);
    }
    binder.bind_int(static_cast<std::int64_t>(spec.limit) + 1);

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
        FeaturePointQueryRow r;
        r.result_id = stmt->column_int64(0);
        r.point_index = stmt->column_int64(1);
        r.feature_id = static_cast<int>(stmt->column_int64(2));
        r.t_s = stmt->column_double(3);
        r.value = stmt->column_double(4);
        out->rows.push_back(r);
    }

    out->next_cursor.clear();
    if (out->rows.size() > spec.limit) {
        out->rows.pop_back();
        const FeaturePointQueryRow &last = out->rows.back();
        out->next_cursor = "v1|" + std::to_string(last.t_s) + "|"
                + std::to_string(last.result_id) + "|"
                + std::to_string(last.point_index);
    }
    return StoreError{};
}

} // namespace store
} // namespace dva
