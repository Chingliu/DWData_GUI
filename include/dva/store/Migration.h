// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// Schema 版本与迁移器（P7-A1 / T-STORE-017，设计 §7.1）
//
// ## 六条规则（设计 §7.1，逐条对应实现）
//
// 1. 版本只存在 `schema_meta('schema.version')`，**不读 `PRAGMA user_version`**。
//    理由：`user_version` 是一个裸整数，没有地方写"这一版叫什么、什么时候升的"；
//    而 `schema_meta` 还能放 `created_unix_ms`、`clean_shutdown`。
// 2. 迁移**只前进**，每步一个事务；任何一步失败 → 回滚该步并停止，库停在旧版本。
// 3. 迁移前**必须**自动备份，**备份失败则不迁移**（"没有退路就不动刀"）。
//
//    3'. **这个自动备份只含 `.db`**——`store` 看不见结果目录的载荷布局（那是 apps 的事），
//        所以它做不出"三件套"（`BackupService` 才行）。真正的迁移前备份必须由**装配层**
//        用 `BackupService` 做，且**先于**本函数；这里的 db 备份是兜底，不是全部。
//        今天这条不会触发（`results_migrations()` 只有 v1，没有升级可做），
//        一旦出现 v2 必须先把装配层的三件套备份接上——否则"回滚 = 恢复备份"会丢载荷
//        （登记为 `T-STORE-044`）。
// 4. 打开时版本 > 代码版本 → 拒绝（`kVersionAhead`），不打开、不写入。
// 5. 每个步骤必须能在**有数据**的库上跑（A5 的判据）。
// 6. **没有 down migration**。已提交的步骤不做逆向 SQL——逆向脚本是第二份 schema
//    事实源，它自己也会有 bug。**回滚 = 恢复迁移前的自动备份 + 用旧版程序打开**。
//    所以备份是迁移的**前置条件**，不是"最好有"。
//
// 第 6 条是这段代码最容易被"改进"掉的地方：一定会有人来加 `down()`。
// 加之前请先想清楚：那份逆向 SQL 谁来测？测不到的东西就是下一份技术债。

#pragma once

#include "dva/store/Database.h"

#include <string>
#include <vector>

namespace dva {
namespace store {

/// 一步迁移。`sql` 可以是多条语句（`Database::exec` 支持多语句）。
struct Migration
{
    int version = 0; ///< 从 1 开始递增；必须严格大于前一步
    std::string name; ///< 短名，写进日志与备份文件名
    std::string sql;
};

struct MigrationReport
{
    int from_version = 0;
    int to_version = 0;
    /// 迁移前的备份路径；空串 = 没备份（新建库，版本 0，没有东西可备份）。
    std::string backup_path;
    /// 实际执行了哪些步骤（`"1:init"` / `"2:add_result_note"`），按执行顺序。
    std::vector<std::string> applied;

    bool changed() const noexcept { return to_version != from_version; }
};

/// 当前库的 schema 版本。`schema_meta` 不存在 → 0（空库/新建库）。
int schema_version(Database &db, StoreError *err);

/// 迁移到 `migrations` 里的最高版本。
///
/// 幂等：已是最新时返回 `from_version == to_version`、`applied` 为空、不备份。
/// 失败时 `err` 非空，且**库停在旧版本**（每步一个事务）。
MigrationReport migrate(Database &db, const std::vector<Migration> &migrations, StoreError *err);

} // namespace store
} // namespace dva
