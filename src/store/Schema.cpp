// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 迁移清单的组装（P7-A1）
//
// `SchemaV1*Sql.h` 是 CMake 在 configure 期从 `docs/specs/*.sql` 生成的，
// **不在源码树里**（在 build 目录）。所以本文件只能在 CMake 目标里编，
// 单独 `clang++ -fsyntax-only` 会因为找不到生成头而失败——这是有意的：
// 它逼着人承认"DDL 的事实源是那份 .sql"。

#include "dva/store/Schema.h"

#include "SchemaV1ResultsSql.h"
#include "SchemaV1SystemSql.h"
#include "SchemaV2ResultsSql.h"
#include "SchemaV3ResultsSql.h"
#include "SchemaV4ResultsSql.h"
#include "SchemaV5ResultsSql.h"

namespace dva {
namespace store {

const std::vector<Migration> &results_migrations()
{
    static const std::vector<Migration> kMigrations = {
        Migration{ 1, "init", std::string(kSchemaV1ResultsSql) },
        // v2：试验项目上下文（设计 §7）。只加表/加列，不回填旧行（G-2）。
        Migration{ 2, "test_item_context", std::string(kSchemaV2ResultsSql) },
        // v3：来源事件按时间窗聚合的索引（统计卡的"今日"查询，2026-11-06）。
        Migration{ 3, "occurrence_time_index", std::string(kSchemaV3ResultsSql) },
        // v4：数据修正（2026-11-09）——离线导入漏写的终结状态，以及
        // `files.discovered_unix_ns` 被写成毫秒的历史行。纯 UPDATE，幂等。
        Migration{ 4, "repair_offline_state_and_time_unit",
                   std::string(kSchemaV4ResultsSql) },
        // v5：结果缓存键（2026-11-10）。加列 + 部分唯一索引，历史行不回填。
        Migration{ 5, "result_cache_key", std::string(kSchemaV5ResultsSql) },
    };
    return kMigrations;
}

int results_schema_version()
{
    return results_migrations().back().version;
}

const std::vector<Migration> &system_migrations()
{
    static const std::vector<Migration> kMigrations = {
        Migration{ 1, "init", std::string(kSchemaV1SystemSql) },
    };
    return kMigrations;
}

} // namespace store
} // namespace dva
