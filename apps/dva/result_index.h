// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果历史索引（S3）。`IResultStore` 只有 `query(id)`，**没有枚举**——所以
// "历史里有哪几次分析"这个问题在端口上根本无法表达。本类补的就是它。
//
// ## 为什么是"扫目录"而不是"另存一份清单"
//
// 清单（index.json）会与 `.dvres` 目录分叉：文件删了清单还在、清单写坏了文件
// 还在。两种事实源一旦并存，第一个问题就是"到底信哪个"。扫目录的代价是
// O(Σ 文件大小) 的读取，收益是**索引永远不会比文件更旧或更新**。
//
// ## 为什么重建时要把文件整读一遍（含 CRC）
//
// 只读头部字段可以更快，但那样索引里会出现"CRC 坏掉的文件"而看不出来。
// 历史列表的价值之一就是"哪些结果还能用"，所以这里按 `read_file` 走完整校验：
// 坏文件进 `corrupt` 列表并带稳定错误码，**不静默丢弃**。
//
// 代价如实写在这里：重建 = 读一遍全部结果。100 个 × 5 MB ≈ 500 MB，SSD 上
// 是秒级。真到需要更快时，正确做法是给 `.dvres` 加一个**同目录的** sidecar
// 摘要（与文件同生共死），而不是另起一份清单。

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "dva/application/Result.h"
#include "dva/application/Types.h"

namespace dva {
namespace app {

/// 一条历史记录。字段全部来自 `.dvres` 内部，不从文件名猜。
struct ResultIndexEntry
{
    application::ResultId id = 0;
    application::OperatorId op_id;
    application::TestRunId run = 0;
    application::ChannelId channel = 0;
    std::string engine_id;
    std::int64_t finished_unix_ms = 0;
    std::size_t output_count = 0;
    std::uint64_t bytes = 0; ///< 文件大小（磁盘占用，不是载荷大小）
};

/// 读不出来的文件。**保留在索引里**：它是一条"这里曾经有过结果"的事实。
struct ResultIndexBadFile
{
    std::string name;
    std::string error_code; ///< `bad_magic` / `crc_mismatch` / `truncated` …
};

struct ResultFilter
{
    std::string op_id; ///< 空 = 不按算子过滤
    std::optional<application::TestRunId> run;
    std::optional<application::ChannelId> channel;
};

class ResultIndex
{
public:
    explicit ResultIndex(std::string directory);

    /// 扫目录重建。**不会因为个别坏文件失败**：坏文件进 `bad_files()`。
    /// 目录不存在时返回 true 且索引为空（"还没有历史"不是错误）。
    bool rebuild(std::string *err);

    /// 按 `finished_unix_ms` 降序（最新的在前）。稳定排序：时间相同时按 id 降序，
    /// 否则同一毫秒内的两条结果顺序取决于目录遍历顺序，界面上会跳。
    std::vector<ResultIndexEntry> list(const ResultFilter &filter = {}) const;

    std::size_t size() const noexcept { return entries_.size(); }
    const std::vector<ResultIndexBadFile> &bad_files() const noexcept { return bad_; }
    const std::string &directory() const noexcept { return dir_; }
    /// 上一次重建读了多少字节（诊断用：让"重建很慢"这件事可量化）。
    std::uint64_t last_scan_bytes() const noexcept { return last_scan_bytes_; }

private:
    std::string dir_;
    std::vector<ResultIndexEntry> entries_;
    std::vector<ResultIndexBadFile> bad_;
    std::uint64_t last_scan_bytes_ = 0;
};

} // namespace app
} // namespace dva
