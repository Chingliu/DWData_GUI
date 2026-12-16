// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 源文件台账与 run 历史的实现（P7-A3）。规则见头注释。

#include "dva/store/RunRepository.h"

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

} // namespace

std::optional<std::int64_t> ensure_file(Database &db, const FileRecord &file, StoreError *err)
{
    if (err != nullptr) {
        err->clear();
    }
    if (file.identity_key.empty()) {
        if (err != nullptr) {
            *err = fail(code::kMisuse, "ensure_file: identity_key must not be empty");
        }
        return std::nullopt;
    }

    {
        auto stmt = db.prepare(
                "INSERT INTO files(identity_key, canonical_path, display_name, size_bytes,"
                " mtime_unix_ns, discovered_unix_ns, test_item_index, parsed_unix_ns)"
                " VALUES(?,?,?,?,?,?,?,?)"
                " ON CONFLICT(identity_key) DO NOTHING",
                err);
        if (!stmt) {
            return std::nullopt;
        }
        stmt->bind_text(1, file.identity_key);
        stmt->bind_text(2, file.canonical_path);
        stmt->bind_text(3, file.display_name);
        stmt->bind_int64(4, static_cast<std::int64_t>(file.size_bytes));
        stmt->bind_int64(5, file.mtime_unix_ns);
        stmt->bind_int64(6, file.discovered_unix_ns);
        stmt->bind_int64(7, file.test_item_index);
        if (file.parsed_unix_ns > 0) {
            stmt->bind_int64(8, file.parsed_unix_ns);
        } else {
            stmt->bind_null(8); // 0 = 尚未解析；不能写 0（那是 1970 年）
        }

        StoreError step_err;
        stmt->step(&step_err); // 命中冲突时 step 返回 false，但 step_err 是 ok 的
        if (!step_err.ok()) {
            if (err != nullptr) {
                *err = step_err;
            }
            return std::nullopt;
        }
    }

    auto sel = db.prepare("SELECT file_pk FROM files WHERE identity_key = ?", err);
    if (!sel) {
        return std::nullopt;
    }
    sel->bind_text(1, file.identity_key);
    StoreError step_err;
    if (!sel->step(&step_err)) {
        if (!step_err.ok() && err != nullptr) {
            *err = step_err;
        }
        return std::nullopt;
    }
    return sel->column_int64(0);
}

StoreError record_run(Database &db, const RunRecord &run)
{
    if (run.run_id <= 0) {
        return fail(code::kMisuse, "record_run: run_id must be positive");
    }
    if (run.file_pk <= 0) {
        return fail(code::kMisuse, "record_run: file_pk must be set (ensure_file first)");
    }
    if (!run.epoch_known && run.absolute_unix_ns.has_value()) {
        // schema 的 CHECK 会拒绝，但在这里先拒能给出可读的原因。
        return fail(code::kMisuse, "record_run: absolute_unix_ns set while epoch_known is false");
    }

    StoreError err = db.exec("BEGIN IMMEDIATE");
    if (!err.ok()) {
        return err;
    }

    {
        auto stmt = db.prepare(
                "INSERT INTO runs(run_id, file_pk, test_item_index, source_path, relative_t0_s,"
                " epoch_known, absolute_unix_ns, channel_count, parse_ms, peak_bytes,"
                " app_version, created_unix_ms)"
                " VALUES(?,?,?,?,?,?,?,?,?,?,?,?)"
                " ON CONFLICT(run_id) DO NOTHING",
                &err);
        if (!stmt) {
            db.exec("ROLLBACK");
            return err;
        }
        stmt->bind_int64(1, run.run_id);
        stmt->bind_int64(2, run.file_pk);
        stmt->bind_int64(3, run.test_item_index);
        stmt->bind_text(4, run.source_path);
        stmt->bind_double(5, run.relative_t0_s);
        stmt->bind_int64(6, run.epoch_known ? 1 : 0);
        if (run.absolute_unix_ns.has_value()) {
            stmt->bind_int64(7, *run.absolute_unix_ns);
        } else {
            stmt->bind_null(7);
        }
        stmt->bind_int64(8, static_cast<std::int64_t>(run.channel_count));
        stmt->bind_int64(9, static_cast<std::int64_t>(run.parse_ms));
        stmt->bind_int64(10, static_cast<std::int64_t>(run.peak_bytes));
        stmt->bind_text(11, run.app_version);
        stmt->bind_int64(12, run.created_unix_ms);

        StoreError step_err;
        stmt->step(&step_err);
        if (!step_err.ok()) {
            db.exec("ROLLBACK");
            return step_err;
        }

        if (db.last_changes() == 0) {
            // 幂等命中：这条 run 已经登记过。通道不再重复写（它们属于同一次登记）。
            return db.exec("COMMIT");
        }
    }

    for (const ChannelRecord &channel : run.channels) {
        auto stmt = db.prepare(
                "INSERT INTO channels(run_id, channel_id, name, unit, sample_rate_hz,"
                " sample_count, axis_kind, axis_t0_s, quality) VALUES(?,?,?,?,?,?,?,?,?)",
                &err);
        if (!stmt) {
            db.exec("ROLLBACK");
            return err;
        }
        stmt->bind_int64(1, run.run_id);
        stmt->bind_int64(2, channel.channel_id);
        stmt->bind_text(3, channel.name);
        stmt->bind_text(4, channel.unit);
        stmt->bind_double(5, channel.sample_rate_hz);
        stmt->bind_int64(6, static_cast<std::int64_t>(channel.sample_count));
        stmt->bind_int64(7, channel.axis_kind);
        if (channel.axis_t0_s.has_value()) {
            stmt->bind_double(8, *channel.axis_t0_s);
        } else {
            stmt->bind_null(8);
        }
        stmt->bind_int64(9, channel.quality);

        StoreError step_err;
        stmt->step(&step_err);
        if (!step_err.ok()) {
            db.exec("ROLLBACK");
            return step_err;
        }
    }

    return db.exec("COMMIT");
}

std::optional<RunRecord> find_run(Database &db, std::int64_t run_id, bool with_channels,
                                  StoreError *err)
{
    if (err != nullptr) {
        err->clear();
    }

    RunRecord run;
    {
        auto stmt = db.prepare(
                "SELECT file_pk, test_item_index, source_path, relative_t0_s, epoch_known,"
                " absolute_unix_ns, channel_count, parse_ms, peak_bytes, app_version,"
                " created_unix_ms FROM runs WHERE run_id = ?",
                err);
        if (!stmt) {
            return std::nullopt;
        }
        stmt->bind_int64(1, run_id);
        StoreError step_err;
        if (!stmt->step(&step_err)) {
            if (!step_err.ok() && err != nullptr) {
                *err = step_err;
            }
            return std::nullopt;
        }
        run.run_id = run_id;
        run.file_pk = stmt->column_int64(0);
        run.test_item_index = stmt->column_int64(1);
        run.source_path = stmt->column_text(2);
        run.relative_t0_s = stmt->column_double(3);
        run.epoch_known = stmt->column_int64(4) != 0;
        if (!stmt->column_is_null(5)) {
            run.absolute_unix_ns = stmt->column_int64(5);
        }
        run.channel_count = static_cast<std::uint32_t>(stmt->column_int64(6));
        run.parse_ms = static_cast<std::uint64_t>(stmt->column_int64(7));
        run.peak_bytes = static_cast<std::uint64_t>(stmt->column_int64(8));
        run.app_version = stmt->column_text(9);
        run.created_unix_ms = stmt->column_int64(10);
    }

    if (!with_channels) {
        return run;
    }

    auto stmt = db.prepare(
            "SELECT channel_id, name, unit, sample_rate_hz, sample_count, axis_kind, axis_t0_s,"
            " quality FROM channels WHERE run_id = ? ORDER BY channel_id",
            err);
    if (!stmt) {
        return std::nullopt;
    }
    stmt->bind_int64(1, run_id);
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
        ChannelRecord channel;
        channel.channel_id = stmt->column_int64(0);
        channel.name = stmt->column_text(1);
        channel.unit = stmt->column_text(2);
        channel.sample_rate_hz = stmt->column_double(3);
        channel.sample_count = static_cast<std::uint64_t>(stmt->column_int64(4));
        channel.axis_kind = static_cast<int>(stmt->column_int64(5));
        if (!stmt->column_is_null(6)) {
            channel.axis_t0_s = stmt->column_double(6);
        }
        channel.quality = static_cast<int>(stmt->column_int64(7));
        run.channels.push_back(std::move(channel));
    }
    return run;
}

std::optional<ChannelRecord> find_channel(Database &db, std::int64_t run_id,
                                          std::int64_t channel_id, StoreError *err)
{
    if (err != nullptr) {
        err->clear();
    }
    auto stmt = db.prepare(
            "SELECT name, unit, sample_rate_hz, sample_count, axis_kind, axis_t0_s, quality"
            " FROM channels WHERE run_id = ? AND channel_id = ?",
            err);
    if (!stmt) {
        return std::nullopt;
    }
    stmt->bind_int64(1, run_id);
    stmt->bind_int64(2, channel_id);
    StoreError step_err;
    if (!stmt->step(&step_err)) {
        if (!step_err.ok() && err != nullptr) {
            *err = step_err;
        }
        return std::nullopt;
    }

    ChannelRecord channel;
    channel.channel_id = channel_id;
    channel.name = stmt->column_text(0);
    channel.unit = stmt->column_text(1);
    channel.sample_rate_hz = stmt->column_double(2);
    channel.sample_count = static_cast<std::uint64_t>(stmt->column_int64(3));
    channel.axis_kind = static_cast<int>(stmt->column_int64(4));
    if (!stmt->column_is_null(5)) {
        channel.axis_t0_s = stmt->column_double(5);
    }
    channel.quality = static_cast<int>(stmt->column_int64(6));
    return channel;
}

std::int64_t run_count(Database &db, StoreError *err)
{
    auto stmt = db.prepare("SELECT COUNT(*) FROM runs", err);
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
