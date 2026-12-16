// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果仓库的实现（P7-A2）。规则见头注释。

#include "dva/store/ResultRepository.h"

#include <cstdlib>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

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

void bind_opt_int64(Statement &stmt, int index, const std::optional<std::int64_t> &value)
{
    if (value.has_value()) {
        stmt.bind_int64(index, *value);
    } else {
        stmt.bind_null(index);
    }
}

void bind_opt_int(Statement &stmt, int index, const std::optional<int> &value)
{
    if (value.has_value()) {
        stmt.bind_int64(index, *value);
    } else {
        stmt.bind_null(index);
    }
}

void bind_opt_double(Statement &stmt, int index, const std::optional<double> &value)
{
    if (value.has_value()) {
        stmt.bind_double(index, *value);
    } else {
        stmt.bind_null(index);
    }
}

/// 删除本次事务里写出的载荷文件（补偿）。
///
/// 逐个删而不是删整个目录：目录里可能还有**上一次**成功写入的文件
/// （同一个 result_id 重算时），整目录删会连带删掉别人的数据。
void remove_written_payloads(const std::vector<std::string> &paths)
{
    for (const std::string &p : paths) {
        std::error_code ec;
        fs::remove(fs::u8path(p), ec);
    }
}

} // namespace

StoreError insert(Database &db, const ResultRecord &record, const std::string &result_dir_utf8,
                  CrashPoint crash, std::int64_t *existing_result_id)
{
    // ---- 1. 校验（便宜的先做，别等写到一半才发现参数不对）----------------
    if (record.result_id <= 0) {
        return fail(code::kMisuse, "insert: result_id must be positive");
    }
    if (record.op_id.empty()) {
        return fail(code::kMisuse, "insert: op_id must not be empty");
    }
    for (const OutputRecord &out : record.outputs) {
        if (out.element_count != out.data.size() && !out.data.empty()) {
            return fail(code::kMisuse,
                        "insert: output '" + out.output_id + "' element_count != data.size()");
        }
    }

    StoreError err = db.exec("BEGIN IMMEDIATE");
    if (!err.ok()) {
        return err;
    }

    // ---- 2. 插行（幂等：命中冲突则什么都不做）-----------------------------
    {
        auto stmt = db.prepare(
                "INSERT INTO results(result_id, task_id, request_id, batch_id, batch_index,"
                " batch_total, run_id, file_pk, channel_id, input_source, input_fingerprint,"
                " input_ranges, op_id, op_version, parameters, engine_id, engine_version,"
                " app_version, platform, arch, quality, quality_note, terminal_state,"
                " terminal_reason, persistence, archive_state, recomputed_of, started_unix_ms,"
                " finished_unix_ms, elapsed_ms, plan_peak_bytes, rss_peak_bytes, segment_start_s,"
                " feature_id, diagnostics, user_id, operator_name, test_item_index,"
                " test_item_name, test_item_id, test_item_snapshot_id, channel_name,"
                " payload_bytes, payload_state, imported_from, cache_key)"
                " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,"
                "?,?,?,?,?,?,0,0,?,?)"
                " ON CONFLICT DO NOTHING",
                &err);
        if (!stmt) {
            db.exec("ROLLBACK");
            return err;
        }

        int i = 1;
        stmt->bind_int64(i++, record.result_id);
        stmt->bind_int64(i++, record.task_id);
        stmt->bind_int64(i++, record.request_id);
        bind_opt_int64(*stmt, i++, record.batch_id);
        stmt->bind_int64(i++, record.batch_index);
        stmt->bind_int64(i++, record.batch_total);
        bind_opt_int64(*stmt, i++, record.run_id);
        bind_opt_int64(*stmt, i++, record.file_pk);
        stmt->bind_int64(i++, record.channel_id);
        stmt->bind_text(i++, record.input_source);
        stmt->bind_text(i++, record.input_fingerprint);
        stmt->bind_text(i++, record.input_ranges_json);
        stmt->bind_text(i++, record.op_id);
        stmt->bind_text(i++, record.op_version);
        stmt->bind_text(i++, record.parameters_json);
        stmt->bind_text(i++, record.engine_id);
        stmt->bind_text(i++, record.engine_version);
        stmt->bind_text(i++, record.app_version);
        stmt->bind_text(i++, record.platform);
        stmt->bind_text(i++, record.arch);
        stmt->bind_int64(i++, record.quality);
        stmt->bind_text(i++, record.quality_note);
        stmt->bind_int64(i++, record.terminal_state);
        stmt->bind_text(i++, record.terminal_reason);
        stmt->bind_int64(i++, record.persistence);
        stmt->bind_int64(i++, record.archive_state);
        bind_opt_int64(*stmt, i++, record.recomputed_of);
        stmt->bind_int64(i++, record.started_unix_ms);
        stmt->bind_int64(i++, record.finished_unix_ms);
        stmt->bind_int64(i++, record.elapsed_ms);
        stmt->bind_int64(i++, static_cast<std::int64_t>(record.plan_peak_bytes));
        stmt->bind_int64(i++, static_cast<std::int64_t>(record.rss_peak_bytes));
        bind_opt_double(*stmt, i++, record.segment_start_s);
        bind_opt_int(*stmt, i++, record.feature_id);
        stmt->bind_text(i++, record.diagnostics_json);
        bind_opt_int64(*stmt, i++, record.user_id);
        stmt->bind_text(i++, record.operator_name);
        stmt->bind_int64(i++, record.test_item_index);
        stmt->bind_text(i++, record.test_item_name);
        stmt->bind_text(i++, record.test_item_id);
        stmt->bind_text(i++, record.test_item_snapshot_id);
        stmt->bind_text(i++, record.channel_name);
        stmt->bind_text(i++, record.imported_from);
        stmt->bind_text(i++, record.cache_key);

        StoreError step_err;
        stmt->step(&step_err); // INSERT 无行返回，step 返回 false 是正常的
        if (!step_err.ok()) {
            db.exec("ROLLBACK");
            return step_err;
        }

        if (db.last_changes() == 0) {
            // 两种情况都会走到这里，**处置完全不同**：
            //
            //   * `result_id` 已存在 → 幂等重放。不覆盖（覆盖会把一次重算的结果
            //     悄悄换成另一次的数据，而调用方以为自己在"重试"）。
            //   * `cache_key` 撞上已有行 → 同样的输入算过。必须把**已有行**的 id
            //     交回去：调用方手里那个 id 对应的行根本没写进去，拿它去
            //     `find()` 会查不到，症状是"分析成功但结果取不回来"。
            //
            // 用 cache_key 反查而不是猜，是因为两种冲突在 `last_changes()` 上同形。
            if (existing_result_id != nullptr && !record.cache_key.empty()) {
                StoreError probe_err;
                auto probe = db.prepare("SELECT result_id FROM results WHERE cache_key = ?",
                                        &probe_err);
                if (probe) {
                    probe->bind_text(1, record.cache_key);
                    StoreError step_err;
                    if (probe->step(&step_err) && step_err.ok()) {
                        const std::int64_t existing = probe->column_int64(0);
                        if (existing != record.result_id) {
                            *existing_result_id = existing;
                        }
                    }
                }
            }
            return db.exec("COMMIT");
        }
    }

    // ---- 3. 载荷 + 输出行（载荷先行）--------------------------------------
    const fs::path result_dir = fs::u8path(result_dir_utf8);
    std::vector<std::string> written;
    std::uint64_t total_payload_bytes = 0;

    for (std::size_t idx = 0; idx < record.outputs.size(); ++idx) {
        const OutputRecord &out = record.outputs[idx];
        const std::string rel = "payloads/" + std::to_string(record.result_id) + "/"
                + std::to_string(idx) + ".dvpy";
        const std::string absolute = (result_dir / fs::u8path(rel)).u8string();

        // 没有数据的输出**不写载荷文件**：`payload_rel` 留空，`payload_state` 记 1。
        // 写一个 20 字节的空 DVPY 也能读回"0 个点"，但它会让"无载荷"和"有载荷但空"
        // 变成两件看起来一样的事——而 UI 对这两者的文案不同。
        PayloadInfo info;
        std::string rel_for_row = rel;
        if (out.data.empty()) {
            rel_for_row.clear();
        } else {
            const StoreError write_err =
                    write_payload(absolute, out.data.data(), out.data.size(), &info, crash);
            if (!write_err.ok()) {
                remove_written_payloads(written);
                db.exec("ROLLBACK");
                return write_err;
            }
            written.push_back(absolute);
            total_payload_bytes += info.bytes;
        }

        auto stmt = db.prepare(
                "INSERT INTO result_outputs(result_id, output_index, output_id, dims, unit,"
                " unit_unknown, axis, dim_labels, quality, element_count, payload_rel,"
                " payload_bytes, payload_crc32) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)",
                &err);
        if (!stmt) {
            remove_written_payloads(written);
            db.exec("ROLLBACK");
            return err;
        }
        stmt->bind_int64(1, record.result_id);
        stmt->bind_int64(2, static_cast<std::int64_t>(idx));
        stmt->bind_text(3, out.output_id);
        stmt->bind_text(4, out.dims_json);
        stmt->bind_text(5, out.unit);
        stmt->bind_int64(6, out.unit_unknown ? 1 : 0);
        stmt->bind_text(7, out.axis_json);
        stmt->bind_text(8, out.dim_labels_json);
        bind_opt_int(*stmt, 9, out.quality);
        stmt->bind_int64(10, static_cast<std::int64_t>(out.element_count));
        stmt->bind_text(11, rel_for_row);
        stmt->bind_int64(12, static_cast<std::int64_t>(info.bytes));
        stmt->bind_int64(13, static_cast<std::int64_t>(info.crc32));

        StoreError step_err;
        stmt->step(&step_err);
        if (!step_err.ok()) {
            remove_written_payloads(written);
            db.exec("ROLLBACK");
            return step_err;
        }
    }

    // ---- 4. 特征点 --------------------------------------------------------
    for (const FeaturePoint &point : record.points) {
        auto stmt = db.prepare("INSERT INTO feature_points(result_id, point_index, t_s, value)"
                               " VALUES(?,?,?,?)",
                               &err);
        if (!stmt) {
            remove_written_payloads(written);
            db.exec("ROLLBACK");
            return err;
        }
        stmt->bind_int64(1, record.result_id);
        stmt->bind_int64(2, point.index);
        stmt->bind_double(3, point.t_s);
        stmt->bind_double(4, point.value);

        StoreError step_err;
        stmt->step(&step_err);
        if (!step_err.ok()) {
            remove_written_payloads(written);
            db.exec("ROLLBACK");
            return step_err;
        }
    }

    // ---- 5. 提交 ----------------------------------------------------------
    // 崩溃注入：行都在、事务没提交。SQLite 会在下次打开时回滚这个事务，
    // 但载荷文件已经就位——那就是"孤儿"，由启动恢复处理。
    if (crash == CrashPoint::kAfterInsert) {
        std::_Exit(9);
    }

    err = db.exec("COMMIT");
    if (!err.ok()) {
        remove_written_payloads(written);
        db.exec("ROLLBACK");
        return err;
    }

    if (crash == CrashPoint::kAfterCommit) {
        std::_Exit(9);
    }

    // 载荷总量回填（列表页显示"这条占多大"要用）。失败不影响结果已提交这个事实。
    {
        auto upd = db.prepare("UPDATE results SET payload_bytes = ?, payload_state = ?"
                              " WHERE result_id = ?",
                              &err);
        if (upd) {
            upd->bind_int64(1, static_cast<std::int64_t>(total_payload_bytes));
            const bool any_payload = !written.empty();
            upd->bind_int64(2, any_payload ? 0 : 1);
            upd->bind_int64(3, record.result_id);
            StoreError step_err;
            upd->step(&step_err);
        }
    }

    return StoreError{};
}

std::optional<ResultRecord> find(Database &db, std::int64_t result_id,
                                 const std::string &result_dir_utf8, bool load_payload,
                                 StoreError *err)
{
    if (err != nullptr) {
        err->clear();
    }

    ResultRecord record;
    {
        auto stmt = db.prepare(
                "SELECT task_id, request_id, batch_id, batch_index, batch_total, run_id,"
                " file_pk, channel_id, input_source, input_fingerprint, input_ranges, op_id,"
                " op_version, parameters, engine_id, engine_version, app_version, platform,"
                " arch, quality, quality_note, terminal_state, terminal_reason, persistence,"
                " archive_state, recomputed_of, started_unix_ms, finished_unix_ms, elapsed_ms,"
                " plan_peak_bytes, rss_peak_bytes, segment_start_s, feature_id, diagnostics,"
                " user_id, operator_name, test_item_index, test_item_name, channel_name,"
                " test_item_id, test_item_snapshot_id, imported_from, cache_key"
                " FROM results WHERE result_id = ?",
                err);
        if (!stmt) {
            return std::nullopt;
        }
        stmt->bind_int64(1, result_id);
        StoreError step_err;
        if (!stmt->step(&step_err)) {
            if (!step_err.ok() && err != nullptr) {
                *err = step_err;
            }
            return std::nullopt;
        }

        record.result_id = result_id;
        int c = 0;
        record.task_id = stmt->column_int64(c++);
        record.request_id = stmt->column_int64(c++);
        if (!stmt->column_is_null(c)) {
            record.batch_id = stmt->column_int64(c);
        }
        ++c;
        record.batch_index = stmt->column_int64(c++);
        record.batch_total = stmt->column_int64(c++);
        if (!stmt->column_is_null(c)) {
            record.run_id = stmt->column_int64(c);
        }
        ++c;
        if (!stmt->column_is_null(c)) {
            record.file_pk = stmt->column_int64(c);
        }
        ++c;
        record.channel_id = stmt->column_int64(c++);
        record.input_source = stmt->column_text(c++);
        record.input_fingerprint = stmt->column_text(c++);
        record.input_ranges_json = stmt->column_text(c++);
        record.op_id = stmt->column_text(c++);
        record.op_version = stmt->column_text(c++);
        record.parameters_json = stmt->column_text(c++);
        record.engine_id = stmt->column_text(c++);
        record.engine_version = stmt->column_text(c++);
        record.app_version = stmt->column_text(c++);
        record.platform = stmt->column_text(c++);
        record.arch = stmt->column_text(c++);
        record.quality = static_cast<int>(stmt->column_int64(c++));
        record.quality_note = stmt->column_text(c++);
        record.terminal_state = static_cast<int>(stmt->column_int64(c++));
        record.terminal_reason = stmt->column_text(c++);
        record.persistence = static_cast<int>(stmt->column_int64(c++));
        record.archive_state = static_cast<int>(stmt->column_int64(c++));
        if (!stmt->column_is_null(c)) {
            record.recomputed_of = stmt->column_int64(c);
        }
        ++c;
        record.started_unix_ms = stmt->column_int64(c++);
        record.finished_unix_ms = stmt->column_int64(c++);
        record.elapsed_ms = stmt->column_int64(c++);
        record.plan_peak_bytes = static_cast<std::uint64_t>(stmt->column_int64(c++));
        record.rss_peak_bytes = static_cast<std::uint64_t>(stmt->column_int64(c++));
        if (!stmt->column_is_null(c)) {
            record.segment_start_s = stmt->column_double(c);
        }
        ++c;
        if (!stmt->column_is_null(c)) {
            record.feature_id = static_cast<int>(stmt->column_int64(c));
        }
        ++c;
        record.diagnostics_json = stmt->column_text(c++);
        if (!stmt->column_is_null(c)) {
            record.user_id = stmt->column_int64(c);
        }
        ++c;
        record.operator_name = stmt->column_text(c++);
        record.test_item_index = stmt->column_int64(c++);
        record.test_item_name = stmt->column_text(c++);
        record.channel_name = stmt->column_text(c++);
        record.test_item_id = stmt->column_text(c++);
        record.test_item_snapshot_id = stmt->column_text(c++);
        record.imported_from = stmt->column_text(c++);
        record.cache_key = stmt->column_text(c++);
    }

    {
        auto stmt =
                db.prepare("SELECT output_id, dims, unit, unit_unknown, axis, dim_labels, quality,"
                           " element_count, payload_rel FROM result_outputs"
                           " WHERE result_id = ? ORDER BY output_index",
                           err);
        if (!stmt) {
            return std::nullopt;
        }
        stmt->bind_int64(1, result_id);
        for (;;) {
            StoreError step_err;
            const bool row = stmt->step(&step_err);
            if (!step_err.ok()) {
                if (err != nullptr) {
                    *err = step_err;
                }
                return std::nullopt;
            }
            if (!row) {
                break;
            }
            OutputRecord out;
            out.output_id = stmt->column_text(0);
            out.dims_json = stmt->column_text(1);
            out.unit = stmt->column_text(2);
            out.unit_unknown = stmt->column_int64(3) != 0;
            out.axis_json = stmt->column_text(4);
            out.dim_labels_json = stmt->column_text(5);
            if (!stmt->column_is_null(6)) {
                out.quality = static_cast<int>(stmt->column_int64(6));
            }
            out.element_count = static_cast<std::uint64_t>(stmt->column_int64(7));
            out.payload_rel = stmt->column_text(8);
            record.outputs.push_back(std::move(out));
        }
    }

    if (load_payload) {
        const fs::path result_dir = fs::u8path(result_dir_utf8);
        for (OutputRecord &out : record.outputs) {
            if (out.payload_rel.empty()) {
                continue;
            }
            StoreError read_err = read_payload(
                    (result_dir / fs::u8path(out.payload_rel)).u8string(), &out.data, nullptr);
            if (!read_err.ok() && err != nullptr) {
                *err = read_err;
            }
            if (!read_err.ok()) {
                return std::nullopt; // 载荷读不出来就别返回半成品
            }
        }
    }

    {
        auto stmt = db.prepare("SELECT point_index, t_s, value FROM feature_points"
                               " WHERE result_id = ? ORDER BY point_index",
                               err);
        if (stmt) {
            stmt->bind_int64(1, result_id);
            for (;;) {
                StoreError step_err;
                const bool row = stmt->step(&step_err);
                if (!step_err.ok() || !row) {
                    break;
                }
                FeaturePoint point;
                point.index = stmt->column_int64(0);
                point.t_s = stmt->column_double(1);
                point.value = stmt->column_double(2);
                record.points.push_back(point);
            }
        }
    }

    return record;
}

std::optional<std::int64_t> find_by_cache_key(Database &db, const std::string &cache_key,
                                              int succeeded_terminal_state, StoreError *err)
{
    if (err != nullptr) {
        err->clear();
    }
    if (cache_key.empty()) {
        return std::nullopt; // 空键永不命中（历史行与不参与缓存的结果都是空键）
    }

    auto stmt = db.prepare(
            "SELECT result_id FROM results"
            " WHERE cache_key = ?1"
            "   AND terminal_state = ?2"
            "   AND payload_state = 0"
            " LIMIT 1",
            err);
    if (!stmt) {
        return std::nullopt;
    }
    stmt->bind_text(1, cache_key);
    stmt->bind_int64(2, succeeded_terminal_state);

    StoreError step_err;
    if (!stmt->step(&step_err)) {
        if (!step_err.ok() && err != nullptr) {
            *err = step_err;
        }
        return std::nullopt;
    }
    return stmt->column_int64(0);
}

StoreError erase(Database &db, std::int64_t result_id, const std::string &result_dir_utf8)
{
    StoreError err = db.exec("BEGIN IMMEDIATE");
    if (!err.ok()) {
        return err;
    }

    auto stmt = db.prepare("DELETE FROM results WHERE result_id = ?", &err);
    if (!stmt) {
        db.exec("ROLLBACK");
        return err;
    }
    stmt->bind_int64(1, result_id);
    StoreError step_err;
    stmt->step(&step_err);
    if (!step_err.ok()) {
        db.exec("ROLLBACK");
        return step_err;
    }

    err = db.exec("COMMIT");
    if (!err.ok()) {
        db.exec("ROLLBACK");
        return err;
    }

    // 行已经没了，再删目录。反过来的话，删目录成功而事务回滚 → 有行没载荷（错误数据）。
    const fs::path dir = fs::u8path(result_dir_utf8) / "payloads" / std::to_string(result_id);
    std::error_code ec;
    fs::remove_all(dir, ec);
    // 目录删不掉不算失败：孤儿载荷是可清理的垃圾，不是错误数据（§5.9）。
    return StoreError{};
}

std::int64_t count(Database &db, StoreError *err)
{
    auto stmt = db.prepare("SELECT COUNT(*) FROM results", err);
    if (!stmt) {
        return -1;
    }
    StoreError step_err;
    if (!stmt->step(&step_err)) {
        if (!step_err.ok() && err != nullptr) {
            *err = step_err;
        }
        return -1;
    }
    return stmt->column_int64(0);
}

} // namespace store
} // namespace dva
