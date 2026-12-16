// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 源文件台账与数据集历史（P7-A3 / T-STORE-019、T-STORE-033）
//
// ## 为什么 runs 之前要先有 files
//
// `runs.file_pk` 是 `NOT NULL` + 外键。也就是说"记一次打开"之前必须先有"这个文件"。
// 这不是多余的规范化：同一文件被打开十次是十条 `runs`、一条 `files`——按文件聚合
// （"这个文件算过哪些算子"）只需要扫一张表。
//
// ## `ensure_file` 的幂等键是 `identity_key`，不是路径
//
// `identity_key = "v1|path|size|mtime_ns"`（`Identity.h:42-44`）。同一路径、不同
// size/mtime 是**另一个文件**——按路径去重会把"文件被覆盖"错当成"同一个文件"，
// 这正是旧系统"同名去重"的缺陷（L11/L12）。
//
// ## `record_run` 为什么必须一个事务
//
// `channels` 与 `runs` 是父子关系，而 `results` 又有复合外键指向 `channels`。
// 半条 run（有 run 行、没有通道行）会让随后写入的结果全部被外键拒绝，而错误码是
// `constraint`——看起来像数据坏了。

#pragma once

#include "dva/store/Database.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace dva {
namespace store {

/// `files` 的一行（写入用；读取不在 A3 范围内）。
struct FileRecord
{
    std::string identity_key; ///< `"v1|path|size|mtime_ns"`
    std::string canonical_path;
    std::string display_name;
    std::uint64_t size_bytes = 0;
    std::int64_t mtime_unix_ns = 0;
    std::int64_t discovered_unix_ns = 0;
    std::int64_t test_item_index = -1;
    std::int64_t parsed_unix_ns = 0; ///< 0 = 尚未解析（写库时转成 NULL）
};

/// `channels` 的一行。
struct ChannelRecord
{
    std::int64_t channel_id = 0;
    std::string name;
    std::string unit;
    double sample_rate_hz = 0.0;
    std::uint64_t sample_count = 0;
    int axis_kind = 0; ///< = `domain::AxisSpec::Kind` 的数值
    std::optional<double> axis_t0_s; ///< 只有 uniform_time / timestamped 有值
    int quality = 0;
};

/// `runs` 的一行 + 它的通道。
struct RunRecord
{
    std::int64_t run_id = 0;
    std::int64_t file_pk = 0;
    std::int64_t test_item_index = -1; ///< -1 = 未知（不是 0——0 是合法项目号）
    std::string source_path;
    double relative_t0_s = 0.0;
    bool epoch_known = false;
    std::optional<std::int64_t> absolute_unix_ns;
    std::uint32_t channel_count = 0;
    std::uint64_t parse_ms = 0;
    std::uint64_t peak_bytes = 0;
    std::string app_version;
    std::int64_t created_unix_ms = 0;

    std::vector<ChannelRecord> channels;
};

/// 登记一个源文件，返回 `file_pk`。已存在（同 `identity_key`）则返回既有主键。
///
/// 幂等：重复登记不新增行，也不更新已有行（size/mtime 变了就是另一个 key，
/// 会走新行——这正是要的语义）。
std::optional<std::int64_t> ensure_file(Database &db, const FileRecord &file, StoreError *err);

/// 写一次打开（runs + channels，单事务）。`run_id` 已存在时幂等（不覆盖）。
StoreError record_run(Database &db, const RunRecord &run);

/// 读回。`with_channels` 为假时只读 runs 行（列表页不需要通道）。
std::optional<RunRecord> find_run(Database &db, std::int64_t run_id, bool with_channels,
                                  StoreError *err);

std::optional<ChannelRecord> find_channel(Database &db, std::int64_t run_id,
                                          std::int64_t channel_id, StoreError *err);

/// 已登记的 run 条数（诊断用）。
std::int64_t run_count(Database &db, StoreError *err);

} // namespace store
} // namespace dva
