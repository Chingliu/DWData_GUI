// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 试验项目上下文持久化的实现（设计 §7）。

#include "test_item_context_store.h"

#include <chrono>
#include <cstdio>

namespace dva {
namespace app {
namespace {

std::int64_t now_unix_ns()
{
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
}

/// 把 `StoreError` 折成一行可观察错误（码 + 细节）。
std::string err_text(const store::StoreError &e, const char *what)
{
    std::string out = what;
    out += "：";
    out += e.code;
    if (!e.detail.empty()) {
        out += "（";
        out += e.detail;
        out += "）";
    }
    return out;
}

/// `UPDATE` 的 WHERE 打不中时 SQLite 仍返回"成功"——那会把"行不存在"
/// 伪装成"状态迁移完成"。三个更新入口都先做**存在性预检**，打不中就报
/// `*_not_found`（FULLMUTEX 下预检与 UPDATE 之间仍可能被别的线程插行，
/// 但那是数据被删的异常路径；预检的职责是把最常见的"ID 错/已清库"变成可读错误）。
bool row_exists(store::Database &db, const char *sql, std::int64_t id, store::StoreError *err)
{
    auto stmt = db.prepare(sql, err);
    if (!stmt) {
        return false;
    }
    stmt->bind_int64(1, id);
    store::StoreError step_err;
    const bool found = stmt->step(&step_err);
    if (!step_err.ok()) {
        if (err != nullptr) {
            *err = step_err;
        }
        return false;
    }
    return found;
}

} // namespace

TestItemContextStore::TestItemContextStore(store::Database &db) : db_(db)
{
}

std::string TestItemContextStore::persist_snapshot(const application::TestItemContext &context,
                                                   std::string *err)
{
    const std::string snapshot_id = application::snapshot_id_of(context);
    const std::string insert = "INSERT INTO test_item_snapshots(snapshot_id, test_item_id,"
                               " legacy_index, name_snapshot, catalog_version, config_digest,"
                               " visible_feature_ids, auto_analysis_feature_ids, created_unix_ns)"
                               " VALUES(?,?,?,?,?,?,?,?,?)"
                               " ON CONFLICT(test_item_id, config_digest) DO NOTHING";
    store::StoreError e;
    auto stmt = db_.prepare(insert, &e);
    if (!stmt) {
        if (err != nullptr) {
            *err = err_text(e, "快照写入失败");
        }
        return std::string();
    }
    int i = 1;
    stmt->bind_text(i++, snapshot_id);
    stmt->bind_text(i++, context.id());
    if (context.legacy_index().has_value()) {
        stmt->bind_int64(i++, static_cast<std::int64_t>(*context.legacy_index()));
    } else {
        stmt->bind_null(i++);
    }
    stmt->bind_text(i++, context.name_snapshot());
    stmt->bind_int64(i++, static_cast<std::int64_t>(context.snapshot.catalog_version));
    stmt->bind_text(i++, context.snapshot.config_digest);
    // 特征列表按**配置顺序**进 JSON 数组（摘要同口径）；auto 为空数组 = 未配置。
    std::string visible = "[";
    for (const application::FeatureId id : context.snapshot.visible_feature_ids) {
        visible += std::to_string(id.value);
        visible += ",";
    }
    visible += "]";
    std::string auto_ids = "[";
    for (const application::FeatureId id : context.snapshot.auto_analysis_feature_ids) {
        auto_ids += std::to_string(id.value);
        auto_ids += ",";
    }
    auto_ids += "]";
    stmt->bind_text(i++, visible);
    stmt->bind_text(i++, auto_ids);
    stmt->bind_int64(i++, context.snapshot.created_at_unix_ns != 0
                                  ? context.snapshot.created_at_unix_ns
                                  : now_unix_ns());

    store::StoreError step_err;
    (void)stmt->step(&step_err); // INSERT 无行返回
    if (!step_err.ok()) {
        if (err != nullptr) {
            *err = err_text(step_err, "快照写入失败");
        }
        return std::string();
    }
    return snapshot_id;
}

std::optional<std::int64_t> TestItemContextStore::begin_monitor_session(
        const std::string &snapshot_id, const std::string &directory, std::string *err)
{
    store::StoreError e;
    auto stmt = db_.prepare("INSERT INTO monitor_sessions(test_item_snapshot_id, directory,"
                            " state, started_unix_ns) VALUES(?,?,'running',?)",
                            &e);
    if (!stmt) {
        if (err != nullptr) {
            *err = err_text(e, "会话写入失败");
        }
        return std::nullopt;
    }
    stmt->bind_text(1, snapshot_id);
    stmt->bind_text(2, directory);
    stmt->bind_int64(3, now_unix_ns());
    store::StoreError step_err;
    (void)stmt->step(&step_err);
    if (!step_err.ok()) {
        if (err != nullptr) {
            *err = err_text(step_err, "会话写入失败");
        }
        return std::nullopt;
    }
    return db_.last_insert_rowid();
}

bool TestItemContextStore::end_monitor_session(std::int64_t session_id, const char *state,
                                               std::string *err)
{
    store::StoreError e;
    if (!row_exists(db_, "SELECT 1 FROM monitor_sessions WHERE session_id = ?", session_id, &e)) {
        if (err != nullptr) {
            *err = e.ok() ? "session_not_found: 会话 " + std::to_string(session_id) + " 不存在"
                          : err_text(e, "会话查询失败");
        }
        return false;
    }
    auto stmt = db_.prepare("UPDATE monitor_sessions SET state = ?, stopped_unix_ns = ?"
                            " WHERE session_id = ?",
                            &e);
    if (!stmt) {
        if (err != nullptr) {
            *err = err_text(e, "会话结束失败");
        }
        return false;
    }
    stmt->bind_text(1, state);
    stmt->bind_int64(2, now_unix_ns());
    stmt->bind_int64(3, session_id);
    store::StoreError step_err;
    (void)stmt->step(&step_err);
    if (!step_err.ok()) {
        if (err != nullptr) {
            *err = err_text(step_err, "会话结束失败");
        }
        return false;
    }
    return true;
}

std::optional<std::int64_t> TestItemContextStore::begin_offline_batch(
        const std::string &snapshot_id, const std::string &operator_id, bool multi_file,
        std::string *err)
{
    store::StoreError e;
    auto stmt = db_.prepare("INSERT INTO offline_import_batches(test_item_snapshot_id,"
                            " operator_id, mode, created_unix_ns) VALUES(?,?,?,?)",
                            &e);
    if (!stmt) {
        if (err != nullptr) {
            *err = err_text(e, "导入批次写入失败");
        }
        return std::nullopt;
    }
    stmt->bind_text(1, snapshot_id);
    stmt->bind_text(2, operator_id);
    stmt->bind_int64(3, multi_file ? 1 : 0);
    stmt->bind_int64(4, now_unix_ns());
    store::StoreError step_err;
    (void)stmt->step(&step_err);
    if (!step_err.ok()) {
        if (err != nullptr) {
            *err = err_text(step_err, "导入批次写入失败");
        }
        return std::nullopt;
    }
    return db_.last_insert_rowid();
}

std::optional<std::int64_t> TestItemContextStore::record_occurrence(
        const application::OccurrenceDraft &draft, std::string *err)
{
    // 来源外键的"恰好一个非空"由 DDL 的 CHECK 兜底，但先在端口侧给出**可读的**
    // 错误码——`constraint` 对用户来说等于"坏了"，这里能说出是哪一半错了。
    const bool monitor_ok = draft.origin == application::SourceOrigin::kMonitor
            && draft.monitor_session_id.has_value() && !draft.import_batch_id.has_value();
    const bool batch_ok = draft.origin != application::SourceOrigin::kMonitor
            && draft.import_batch_id.has_value() && !draft.monitor_session_id.has_value();
    if (!monitor_ok && !batch_ok) {
        if (err != nullptr) {
            *err = std::string("occurrence_origin_invalid: origin=")
                    + std::to_string(static_cast<int>(draft.origin))
                    + " 必须 monitor→session 非空、offline/manual→batch 非空，且恰有一个";
        }
        return std::nullopt;
    }

    store::StoreError e;
    auto stmt = db_.prepare("INSERT INTO source_occurrences(identity_key, file_pk,"
                            " test_item_snapshot_id, origin, monitor_session_id,"
                            " import_batch_id, actor_id_snapshot, discovered_unix_ns,"
                            " state, state_reason) VALUES(?,?,?,?,?,?,?,?,?,?)",
                            &e);
    if (!stmt) {
        if (err != nullptr) {
            *err = err_text(e, "来源事件写入失败");
        }
        return std::nullopt;
    }
    int i = 1;
    stmt->bind_text(i++, draft.identity_key);
    if (draft.file_pk.has_value()) {
        stmt->bind_int64(i++, *draft.file_pk);
    } else {
        stmt->bind_null(i++);
    }
    stmt->bind_text(i++, draft.test_item_snapshot_id);
    stmt->bind_int64(i++, static_cast<std::int64_t>(draft.origin));
    if (draft.monitor_session_id.has_value()) {
        stmt->bind_int64(i++, *draft.monitor_session_id);
    } else {
        stmt->bind_null(i++);
    }
    if (draft.import_batch_id.has_value()) {
        stmt->bind_int64(i++, *draft.import_batch_id);
    } else {
        stmt->bind_null(i++);
    }
    stmt->bind_text(i++, draft.actor_id);
    stmt->bind_int64(i++, draft.discovered_unix_ns != 0 ? draft.discovered_unix_ns : now_unix_ns());
    stmt->bind_text(i++, draft.state.empty() ? std::string("pending") : draft.state);
    stmt->bind_text(i++, draft.state_reason);
    store::StoreError step_err;
    (void)stmt->step(&step_err);
    if (!step_err.ok()) {
        if (err != nullptr) {
            *err = err_text(step_err, "来源事件写入失败");
        }
        return std::nullopt;
    }
    return db_.last_insert_rowid();
}

std::optional<std::int64_t>
TestItemContextStore::find_traced_occurrence(const std::string &identity_key,
                                             const std::string &snapshot_id, std::string *err)
{
    store::StoreError e;
    auto stmt = db_.prepare("SELECT occurrence_id FROM source_occurrences"
                            " WHERE identity_key = ? AND test_item_snapshot_id = ?"
                            " ORDER BY occurrence_id DESC LIMIT 1",
                            &e);
    if (!stmt) {
        if (err != nullptr) {
            *err = err_text(e, "来源事件查询失败");
        }
        return std::nullopt;
    }
    stmt->bind_text(1, identity_key);
    stmt->bind_text(2, snapshot_id);
    store::StoreError step_err;
    if (!stmt->step(&step_err)) {
        // DONE = 没登记过（不是错误）；只有 step 自己失败才报错。
        if (!step_err.ok() && err != nullptr) {
            *err = err_text(step_err, "来源事件查询失败");
        }
        return std::nullopt;
    }
    return stmt->column_int64(0);
}

bool TestItemContextStore::mark_occurrence(std::int64_t occurrence_id, const char *state,
                                           const std::string &reason, std::string *err)
{
    store::StoreError e;
    if (!row_exists(db_, "SELECT 1 FROM source_occurrences WHERE occurrence_id = ?",
                    occurrence_id, &e)) {
        if (err != nullptr) {
            *err = e.ok()
                    ? "occurrence_not_found: 来源事件 " + std::to_string(occurrence_id) + " 不存在"
                    : err_text(e, "来源事件查询失败");
        }
        return false;
    }
    auto stmt = db_.prepare("UPDATE source_occurrences SET state = ?, state_reason = ?"
                            " WHERE occurrence_id = ?",
                            &e);
    if (!stmt) {
        if (err != nullptr) {
            *err = err_text(e, "来源状态更新失败");
        }
        return false;
    }
    stmt->bind_text(1, state);
    stmt->bind_text(2, reason);
    stmt->bind_int64(3, occurrence_id);
    store::StoreError step_err;
    (void)stmt->step(&step_err);
    if (!step_err.ok()) {
        if (err != nullptr) {
            *err = err_text(step_err, "来源状态更新失败");
        }
        return false;
    }
    return true;
}

bool TestItemContextStore::attach_run(std::int64_t occurrence_id, std::int64_t run_id,
                                      std::string *err)
{
    store::StoreError e;
    if (!row_exists(db_, "SELECT 1 FROM source_occurrences WHERE occurrence_id = ?",
                    occurrence_id, &e)) {
        if (err != nullptr) {
            *err = e.ok()
                    ? "occurrence_not_found: 来源事件 " + std::to_string(occurrence_id) + " 不存在"
                    : err_text(e, "来源事件查询失败");
        }
        return false;
    }
    if (!row_exists(db_, "SELECT 1 FROM runs WHERE run_id = ?", run_id, &e)) {
        if (err != nullptr) {
            *err = e.ok() ? "run_not_found: run " + std::to_string(run_id) + " 不在库里"
                          : err_text(e, "Run 查询失败");
        }
        return false;
    }
    auto stmt =
            db_.prepare("UPDATE runs SET source_occurrence_id = ? WHERE run_id = ?", &e);
    if (!stmt) {
        if (err != nullptr) {
            *err = err_text(e, "Run 关联失败");
        }
        return false;
    }
    stmt->bind_int64(1, occurrence_id);
    stmt->bind_int64(2, run_id);
    store::StoreError step_err;
    (void)stmt->step(&step_err);
    if (!step_err.ok()) {
        if (err != nullptr) {
            *err = err_text(step_err, "Run 关联失败");
        }
        return false;
    }
    return true;
}

} // namespace app
} // namespace dva
