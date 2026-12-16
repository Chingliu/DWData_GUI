// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `IRecentFilesSource` 的 SQLite 实现（"最近文件"的持久域，跨重启的今日明细）。
//
// 设计说明见 `apps/dva/recent_files.h` 的头注释：本类只做两件事——
// ① 按时间窗把 `source_occurrences`（发现/解析结果）与 `files`（文件版本）合起来；
// ② 把 occurrence 的状态翻译成 `FileRow` 的两个状态枚举。
//
// 表都在 v2/v3 迁移里（`docs/specs/schema-v2-results.sql` +
// `schema-v3-results.sql` 的 `ix_occurrences_discovered`）。本类**不做 DDL**：
// 表不存在是"库没升级"，如实报错，不静默建表。

#pragma once

#include "recent_files.h"

#include "dva/store/Database.h"

namespace dva {
namespace app {

class SqliteRecentFiles final : public IRecentFilesSource
{
public:
    /// `db` 不拥有：由 `StoreBootstrap` 持有，生命周期长于本对象。
    explicit SqliteRecentFiles(store::Database &db);

    std::vector<application::FileRow> recent(std::int64_t since_unix_ns, std::size_t limit,
                                             std::string *error_code) const override;

private:
    store::Database &db_;
};

} // namespace app
} // namespace dva
