// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 统计卡的持久域实现。设计说明见 `sqlite_daily_stats.cpp` 的头注释。
//
// ## 状态词的来源
//
// `source_occurrences.state` 只有四个值（`TestItemContextStore` 写入侧的同一组
// 字符串）：`pending` / `parsed` / `parse_failed` / `rejected`。本类只读，不发明新词。
//
// 口径：
//   * `discovered` = 不同身份的文件数（发现本身算数，不管后来成败）；
//   * `attention` = `parse_failed` + `rejected`（用户看不到结果、需要人看）。

#pragma once

#include "daily_stats.h"

#include "dva/store/Database.h"

#include <cstdint>

namespace dva {
namespace app {

class SqliteDailyStats final : public IDailyStatsSource
{
public:
    explicit SqliteDailyStats(store::Database &db) : db_(db) { }

    /// `since_unix_ns` = 本地自然日零点（由 `PipelineHost` 用注入的时钟算出）。
    DailyStats today(std::int64_t since_unix_ns) const override;

private:
    store::Database &db_;
};

} // namespace app
} // namespace dva
