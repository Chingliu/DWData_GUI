// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `IRunHistoryQuery` 的 SQLite 实现（P7-A3）。
//
// 两个映射上的取舍：
//
// 1. **`axis_t0_s` 只对时间轴写**。`channels` 的 CHECK 明写"非时间轴不得有 t0"，
//    而领域层把 t0 放在 `uniform` / `stamped` 两个变体里——写成"有 t0 就写"会
//    在 `order` / `angle` / `frequency` 通道上撞 CHECK。
// 2. **`sample_rate_hz` 只来自 `uniform_time`**。转速通道（`rpm` 轴）没有 fs，
//    写 0 是诚实的；拿 `1/mean(Δt)` 硬凑一个假 fs 正是旧系统的做法（DEV-034）。

#include "sqlite_run_history.h"

#include "dva/store/RunRepository.h"

#include <chrono>
#include <filesystem>
#include <utility>

namespace fs = std::filesystem;

namespace dva {
namespace app {
namespace {

using application::ChannelMeta;
using application::ParsedRun;
using application::RunMeta;
using domain::AxisSpec;

std::int64_t now_unix_ms()
{
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

/// `files.discovered_unix_ns` 要的是**纳秒**。
///
/// 2026-11-09 之前这里写的是 `now_unix_ms()`：列名带 `_ns`、写进去的是毫秒，
/// 而 `SqliteRecentFiles` 的第二条查询（`sqlite_recent_files.cpp` 的 Q2）拿
/// **纳秒**阈值比这一列——差 10⁶ 倍，Q2 恒 0 行。后果不是"时间列错了"，而是
/// 文件名/大小/归档状态只能从身份键反解，未终结的行一律显示"未知"。
///
/// 单测 `tests/p7/recent_files.cpp` 自己喂纳秒，所以抓不到这个错——判据必须
/// 走真实写入路径（`tests/p7/run_history.cpp` 的 ⑥ 段）。
std::int64_t now_unix_ns()
{
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
}

/// 通道 → 记录。`axis_t0_s` 与 `sample_rate_hz` 的取值规则见文件头。
store::ChannelRecord to_channel(const domain::Channel &channel)
{
    store::ChannelRecord rec;
    rec.channel_id = static_cast<std::int64_t>(channel.id);
    rec.name = channel.name;
    rec.unit = channel.unit;
    rec.sample_count = channel.sample_count;
    rec.quality = static_cast<int>(channel.quality);
    rec.axis_kind = static_cast<int>(channel.axis.kind);

    switch (channel.axis.kind) {
    case AxisSpec::Kind::uniform_time:
        rec.sample_rate_hz = channel.axis.uniform.sample_rate_hz;
        rec.axis_t0_s = channel.axis.uniform.t0_s;
        break;
    case AxisSpec::Kind::timestamped:
        rec.axis_t0_s = channel.axis.stamped.t0_s;
        break;
    default:
        break; // 其余轴没有 t0，也没有 fs
    }
    return rec;
}

ChannelMeta to_meta(const store::ChannelRecord &rec)
{
    ChannelMeta meta;
    meta.id = static_cast<application::ChannelId>(rec.channel_id);
    meta.name = rec.name;
    meta.unit = rec.unit;
    meta.sample_count = rec.sample_count;
    meta.sample_rate_hz = rec.sample_rate_hz;
    meta.axis_kind = static_cast<AxisSpec::Kind>(rec.axis_kind);
    meta.axis_t0_s = rec.axis_t0_s;
    meta.quality = static_cast<domain::ChannelQuality>(rec.quality);
    return meta;
}

} // namespace

SqliteRunHistory::SqliteRunHistory(store::Database &db) : db_(db) { }

bool SqliteRunHistory::record(const ParsedRun &parsed, std::string *err)
{
    if (parsed.run_id == 0) {
        if (err != nullptr) {
            *err = "misuse: run_id must not be 0 (allocate it through IResultIdSource)";
        }
        return false;
    }

    const domain::TestRun &run = parsed.run;

    store::FileRecord file;
    file.identity_key = parsed.identity.key.str();
    file.canonical_path = parsed.identity.key.canonical_path;
    file.display_name = fs::u8path(file.canonical_path).filename().u8string();
    file.size_bytes = parsed.identity.key.size;
    file.mtime_unix_ns = parsed.identity.key.mtime_unix_ns;
    file.discovered_unix_ns = now_unix_ns();
    file.test_item_index = static_cast<std::int64_t>(parsed.test_item_index);

    store::StoreError file_err;
    const auto file_pk = store::ensure_file(db_, file, &file_err);
    if (!file_pk.has_value()) {
        if (err != nullptr) {
            *err = file_err.code + ": " + file_err.detail;
        }
        return false;
    }

    // 文件版本行就位后，把 Occurrence 的 `file_pk` 补上（设计 §3.6）：发现时
    // files 行还不存在（DDL 按 NULL 留白），现在身份键能反查到同一行。
    // best-effort：没有 Occurrence（历史路径）或已补过（重解析共享一行）都
    // 自然是 0 行更新；真失败只丢"文件版本链接"，不挡 Run 登记。
    {
        store::StoreError occ_err;
        auto stmt = db_.prepare("UPDATE source_occurrences SET file_pk = ?"
                                " WHERE identity_key = ? AND file_pk IS NULL",
                                &occ_err);
        if (stmt) {
            stmt->bind_int64(1, *file_pk);
            stmt->bind_text(2, file.identity_key);
            store::StoreError step_err;
            (void)stmt->step(&step_err);
        }
    }

    store::RunRecord record;
    record.run_id = static_cast<std::int64_t>(parsed.run_id);
    record.file_pk = *file_pk;
    record.test_item_index = static_cast<std::int64_t>(parsed.test_item_index);
    record.source_path = parsed.source_path.empty() ? run.source.path : parsed.source_path;
    record.relative_t0_s = run.origin.relative_t0_s;
    record.epoch_known = run.origin.epoch_known;
    if (run.origin.epoch_known && run.origin.absolute.has_value()) {
        record.absolute_unix_ns = run.origin.absolute->unix_ns;
    }
    record.channel_count = static_cast<std::uint32_t>(run.channels.size());
    record.parse_ms = parsed.parse_ms;
    record.peak_bytes = parsed.peak_bytes;
    record.created_unix_ms = now_unix_ms();

    record.channels.reserve(run.channels.size());
    for (const domain::Channel &channel : run.channels) {
        record.channels.push_back(to_channel(channel));
    }

    const store::StoreError e = store::record_run(db_, record);
    if (!e.ok()) {
        if (err != nullptr) {
            *err = e.code + ": " + e.detail;
        }
        return false;
    }
    return true;
}

std::optional<RunMeta> SqliteRunHistory::find_meta(application::TestRunId id) const
{
    store::StoreError err;
    auto rec = store::find_run(db_, static_cast<std::int64_t>(id), true, &err);
    if (!rec) {
        return std::nullopt;
    }

    RunMeta meta;
    meta.run_id = static_cast<application::TestRunId>(rec->run_id);
    meta.source_path = rec->source_path;
    meta.test_item_index = static_cast<int>(rec->test_item_index);
    meta.relative_t0_s = rec->relative_t0_s;
    meta.epoch_known = rec->epoch_known;
    meta.absolute_unix_ns = rec->absolute_unix_ns;
    meta.channel_count = rec->channel_count;
    meta.parse_ms = rec->parse_ms;
    meta.peak_bytes = rec->peak_bytes;
    meta.app_version = rec->app_version;
    meta.created_unix_ms = rec->created_unix_ms;

    // 来源身份（设计 §7.5）：`source_identity_key` 由 `runs.file_pk → files` 取
    // （端口字段早已声明、此前一直没人填）；Occurrence/快照经
    // `runs.source_occurrence_id` 反查，旧行/未关联行三列保持空/`nullopt`。
    {
        store::StoreError probe_err;
        auto stmt = db_.prepare(
                "SELECT f.identity_key, so.occurrence_id, so.origin, so.test_item_snapshot_id"
                " FROM runs ru JOIN files f ON f.file_pk = ru.file_pk"
                " LEFT JOIN source_occurrences so ON so.occurrence_id = ru.source_occurrence_id"
                " WHERE ru.run_id = ?",
                &probe_err);
        if (stmt) {
            stmt->bind_int64(1, static_cast<std::int64_t>(rec->run_id));
            store::StoreError step_err;
            if (stmt->step(&step_err)) {
                meta.source_identity_key = stmt->column_text(0);
                if (!stmt->column_is_null(1)) {
                    meta.source_occurrence_id = stmt->column_int64(1);
                }
                if (!stmt->column_is_null(2)) {
                    meta.origin = static_cast<int>(stmt->column_int64(2));
                }
                meta.test_item_snapshot_id = stmt->column_text(3);
            }
        }
        // 查询失败不挡 meta：身份/来源字段留空是"如实降级"，比丢掉整条元数据好。
    }

    meta.channels.reserve(rec->channels.size());
    for (const store::ChannelRecord &channel : rec->channels) {
        meta.channels.push_back(to_meta(channel));
    }
    return meta;
}

std::optional<ChannelMeta> SqliteRunHistory::find_channel(application::TestRunId run_id,
                                                          application::ChannelId channel) const
{
    store::StoreError err;
    auto rec = store::find_channel(db_, static_cast<std::int64_t>(run_id),
                                   static_cast<std::int64_t>(channel), &err);
    if (!rec) {
        return std::nullopt;
    }
    return to_meta(*rec);
}

std::size_t SqliteRunHistory::size() const
{
    store::StoreError err;
    const std::int64_t n = store::run_count(db_, &err);
    return n < 0 ? 0 : static_cast<std::size_t>(n);
}

} // namespace app
} // namespace dva
