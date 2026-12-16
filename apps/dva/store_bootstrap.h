// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果库的打开、迁移、恢复与装配（P7-A2.5-2 / T-STORE-037，设计 §10.1）
//
// ## 为什么要有这个类，而不是在 `main.cpp` 里写四行
//
// 顺序是有语义的，写散了必然被改错：
//
//   ① 解析路径 → ② 打开 → ③ **迁移** → ④ **恢复** → ⑤ 装配适配器
//
// * ③ 必须在 ④ 之前：恢复要读 `payload_state` 列，而那一列是迁移建出来的；
// * ④ 必须在 ⑤ 之前：适配器一旦被别处拿到，就可能有人在恢复之前读到一个
//   "库里说有行、盘上没有载荷"的中间态；
// * ② 失败时**不能**继续走 ③——迁移器会对着一个没打开的库报 `misuse`，
//   而那个码在 §8.1 里的含义是"我们的 bug"，会把"磁盘满"误报成代码缺陷。
//
// 所以这里把五步收进一个函数，返回一个**持有者**：`main.cpp` 只调一次，
// 拿到的对象活多久，库就活多久（适配器持有 `Database&`，不能比它长命）。
//
// ## 为什么这个头里没有 Qt
//
// 它要在 `DVA_BUILD_UI=OFF` 的无头构建里也编得过（CI 的默认 job）。所以
// **结果页的 `SqliteResultCatalog` 不在这里装配**——它实现的是 `ui::shell::IResultCatalog`，
// 无头构建里那个头根本不存在。`main.cpp` 在 UI 块里用 `db()` 自己造一个。
// 这不是遗漏，是分层：本类只管"库和四件事"，不管"页面看什么"。

#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "adapters/sqlite_file_query.h"
#include "adapters/sqlite_id_source.h"
#include "adapters/sqlite_result_store.h"
#include "adapters/sqlite_run_history.h"
#include "dva/application/ports/DiagnosticsSink.h"
#include "dva/store/Database.h"
#include "dva/store/Migration.h"

namespace dva {
namespace app {

/// `StoreBootstrapReport::code` 的取值之一：结果目录没配置（**不是错误**，D-3）。
inline constexpr const char *kBootstrapNoResultDir = "no_result_dir";

/// 迁移前三件套备份保留的份数（T-STORE-044；轮转复用 `T-STORE-043`）。
inline constexpr std::size_t kMigrationBackupKeep = 3;

/// 打开结果库时发生了什么。给日志、诊断与"库里出问题时该说什么"用。
struct StoreBootstrapReport
{
    bool ok = false;
    /// `store::code::*` 之一；`ok` 时为 `kOk`。
    std::string code;
    /// 排障细节（可能含 SQLite 英文原话）。**不要直接显示给用户**（§8.1）。
    std::string detail;

    std::string result_dir; ///< 传入的结果目录（UTF-8）
    std::string db_path; ///< `<结果目录>/dva-results.db`

    bool created = false; ///< 本次新建（打开前版本为 0）
    int from_version = 0;
    int to_version = 0;
    std::string backup_path; ///< 迁移器自己的 `.db` 兜底备份；新建库为空（没有东西可备）

    /// 升级前由装配层做的三件套备份（T-STORE-044 / 设计 §11 I2a）。
    /// 新建库或无需升级时为空目录 + `migration_backup_ok == true`（"没备份"不是失败）。
    std::string migration_backup_dir;
    bool migration_backup_ok = true;
    int migration_backup_pruned = 0; ///< 轮转删掉的旧备份份数

    bool wal = false; ///< 实际生效的 `journal_mode`（网络盘上可能不是 wal）

    /// 启动恢复（§5.9）。恢复失败**不阻止打开**：数据仍然可读，
    /// 只是"库与载荷目录可能不一致"，这件事要报出来而不是让应用起不来。
    bool recovery_ok = true;
    std::string recovery_detail;
    int temp_files_removed = 0;
    int orphan_dirs_moved = 0;
    int payloads_missing = 0;

    /// 上次没有正常退出（`schema_meta.clean_shutdown == '0'`，T-STORE-042）。
    /// **不是错误**：只是"这次开机跑了一遍 `quick_check`"的原因。
    bool unclean_shutdown = false;
    bool quick_check_ok = true;
    std::string quick_check_detail;
};

/// 结果库 + 四个适配器的持有者。
class StoreBootstrap
{
public:
    /// 打开并装配。**结果目录为空 → 返回 `nullptr`**，`report->code` 为
    /// `kBootstrapNoResultDir`（D-3：调用方退回 `InMemoryResultStore`）。
    ///
    /// 其余失败（打不开/迁移失败/版本超前）也返回 `nullptr`，`report` 里是稳定错误码。
    /// **不抛异常**：它在启动路径上，抛出去就是"启动即崩"。
    static std::unique_ptr<StoreBootstrap> open(const std::string &result_dir_utf8,
                                                StoreBootstrapReport *report,
                                                application::IDiagnosticsSink *diag = nullptr);

    /// 与 `open()` 相同，但**迁移列表与备份保留份数由调用方给**。
    ///
    /// 生产只用上面那个重载。这个重载是给测试注入「尚未发布的 v2」用的——
    /// 设计 §11 I2a 的判据要求"造一个 v2"，而 v2 故意不发布（`T-STORE-041`）。
    static std::unique_ptr<StoreBootstrap> open(const std::string &result_dir_utf8,
                                                const std::vector<store::Migration> &migrations,
                                                std::size_t backup_keep,
                                                StoreBootstrapReport *report,
                                                application::IDiagnosticsSink *diag = nullptr);

    ~StoreBootstrap();
    StoreBootstrap(const StoreBootstrap &) = delete;
    StoreBootstrap &operator=(const StoreBootstrap &) = delete;

    store::Database &db();
    SqliteResultStore &results();
    SqliteFileQuery &files();
    SqliteRunHistory &runs();
    SqliteIdSource &ids();

private:
    StoreBootstrap();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace app
} // namespace dva
