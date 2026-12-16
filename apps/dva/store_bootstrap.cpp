// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果库装配的实现（P7-A2.5-2 / T-STORE-037）。顺序与理由见头注释。
//
// ③ 之前多了一步 **③' 升级前备份**（T-STORE-044 / 设计 §11 I2a）：
// 只在"库已有版本且本次真的要升级"时触发；新建库没有东西可备，已是最新版本
// 不该为了备份而备份。备份失败 → 不迁移。

#include "store_bootstrap.h"

#include <filesystem>
#include <string>
#include <utility>

#include "adapters/backup_service.h"
#include "dva/store/Migration.h"
#include "dva/store/Recovery.h"
#include "dva/store/Schema.h"

namespace dva {
namespace app {

namespace fs = std::filesystem;

namespace {

constexpr const char *kResultsDbName = "dva-results.db";
constexpr const char *kMigrationBackupsSuffix = ".backups";

/// 结果库文件名。**UTF-8 进、UTF-8 出**（`Database` 只认 UTF-8，DEV-025）。
std::string results_db_path(const std::string &result_dir_utf8)
{
    return (fs::u8path(result_dir_utf8) / kResultsDbName).u8string();
}

/// 迁移前三件套备份的根目录：**结果目录旁**的 `<结果目录名>.backups/`。
///
/// 为什么不放结果目录里面：备份要能用来"回滚"，而回滚是"恢复到另一个目录再切换"；
/// 把备份塞进被备份的目录会让"恢复目标非空"和"备份源被自己改动"两件事纠缠在一起。
/// 放旁边还有个好处：用户在结果目录里删东西时，备份不跟着一起消失。
std::string migration_backup_root(const std::string &result_dir_utf8)
{
    const fs::path result_dir = fs::u8path(result_dir_utf8);
    std::string name = result_dir.filename().u8string();
    if (name.empty()) {
        name = kResultsDbName; // 根目录/尾部分隔符：退化成确定的名字，不产生空名
    }
    return (result_dir.parent_path() / fs::u8path(name + kMigrationBackupsSuffix)).u8string();
}

int highest_migration_version(const std::vector<store::Migration> &migrations)
{
    return migrations.empty() ? 0 : migrations.back().version;
}

} // namespace

struct StoreBootstrap::Impl
{
    std::unique_ptr<store::Database> db;
    std::unique_ptr<SqliteResultStore> results;
    std::unique_ptr<SqliteFileQuery> files;
    std::unique_ptr<SqliteRunHistory> runs;
    std::unique_ptr<SqliteIdSource> ids;
};

StoreBootstrap::StoreBootstrap() : impl_(std::make_unique<Impl>())
{
}

StoreBootstrap::~StoreBootstrap()
{
    // 正常关闭：标记"干净退出"（T-STORE-042）。被 kill / `_Exit` 时析构不会跑，
    // 那一行就留在 `'0'`——这正是"下次开机跑 quick_check"的触发条件。
    // 失败静默：已经在退出路径上，报出来也没人处理。
    if (impl_ && impl_->db) {
        (void)store::mark_clean_shutdown(*impl_->db);
    }
}

store::Database &StoreBootstrap::db()
{
    return *impl_->db;
}

SqliteResultStore &StoreBootstrap::results()
{
    return *impl_->results;
}

SqliteFileQuery &StoreBootstrap::files()
{
    return *impl_->files;
}

SqliteRunHistory &StoreBootstrap::runs()
{
    return *impl_->runs;
}

SqliteIdSource &StoreBootstrap::ids()
{
    return *impl_->ids;
}

std::unique_ptr<StoreBootstrap> StoreBootstrap::open(const std::string &result_dir_utf8,
                                                    StoreBootstrapReport *report,
                                                    application::IDiagnosticsSink *diag)
{
    return open(result_dir_utf8, store::results_migrations(), kMigrationBackupKeep, report, diag);
}

std::unique_ptr<StoreBootstrap> StoreBootstrap::open(
        const std::string &result_dir_utf8, const std::vector<store::Migration> &migrations,
        std::size_t backup_keep, StoreBootstrapReport *report,
        application::IDiagnosticsSink *diag)
{
    StoreBootstrapReport local;
    StoreBootstrapReport &out = report != nullptr ? *report : local;
    out = StoreBootstrapReport{};
    out.result_dir = result_dir_utf8;

    // ① 结果目录没配 → 不装配（D-3）。这不是错误：与"结果只在本会话"的语义一致。
    if (result_dir_utf8.empty()) {
        out.code = kBootstrapNoResultDir;
        out.detail = "设置里没有配置结果目录";
        return nullptr;
    }

    out.db_path = results_db_path(result_dir_utf8);

    // 目录不存在就建。**不静默失败**：建不出来时下一步 open 会报 open_failed，
    // 而那个码对用户来说是"存不了"，比"目录不存在"更接近事实。
    std::error_code ec;
    fs::create_directories(fs::u8path(result_dir_utf8), ec);
    if (ec) {
        out.code = store::code::kOpenFailed;
        out.detail = "结果目录无法创建：" + ec.message();
        return nullptr;
    }

    auto holder = std::unique_ptr<StoreBootstrap>(new StoreBootstrap());

    // ② 打开。失败就停在这里：对着没打开的库跑迁移会得到 `misuse`
    //    （§8.1 里那是"我们的 bug"），把磁盘满误报成代码缺陷。
    store::StoreError err;
    holder->impl_->db = store::Database::open(out.db_path, store::OpenMode::kReadWrite,
                                              store::OpenOptions{}, &err);
    if (!holder->impl_->db) {
        out.code = err.code;
        out.detail = err.detail;
        return nullptr;
    }
    out.wal = holder->impl_->db->journal_mode() == "wal";

    // ③ 迁移（每步一个事务；迁移前自动备份由迁移器自己做，§7.1 规则 3）。
    out.from_version = store::schema_version(*holder->impl_->db, &err);
    if (!err.ok()) {
        // 读版本就失败 = 这个文件不是我们的库（垃圾文件/截断）。这里直接停，
        // 而不是"当成空库重建"——那会把"用户把库拷坏了"变成"库里的结果全没了"，
        // 且没人知道发生过。迁移器其实也会在下一步失败（版本号读不出来），
        // 这条检查是**提前停**：错误码与失败点都在"读版本"，排障时指向更准。
        out.code = err.code;
        out.detail = err.detail;
        return nullptr;
    }
    out.created = out.from_version == 0;

    // ③' 升级前先做三件套备份（T-STORE-044 / 设计 §11 I2a）。
    //
    // `store::migrate()` 自己也备份，但它只看得见 `.db`——回滚后是"有行没载荷"，
    // 而那种库**看起来完全正常**。装配层才知道结果目录里还有 `payloads/`，
    // 所以三件套备份必须在这里、且必须在迁移之前做。
    //
    // 备份失败就**不迁移**：没有退路就不动刀。库停在旧版本，错误可观察。
    const int target_version = highest_migration_version(migrations);
    if (out.from_version > 0 && target_version > out.from_version) {
        const BackupReport backup = BackupService::backup_rotating(
                *holder->impl_->db, result_dir_utf8, migration_backup_root(result_dir_utf8),
                backup_keep);
        out.migration_backup_ok = backup.ok;
        out.migration_backup_dir = backup.dir;
        out.migration_backup_pruned = backup.pruned;
        if (!backup.ok) {
            out.code = backup.code;
            out.detail = "迁移前备份失败，拒绝迁移：" + backup.detail;
            return nullptr;
        }
    }

    const store::MigrationReport migrated =
            store::migrate(*holder->impl_->db, migrations, &err);
    out.to_version = migrated.to_version;
    out.backup_path = migrated.backup_path;
    if (!err.ok()) {
        out.code = err.code;
        out.detail = err.detail;
        return nullptr;
    }
    // ④ 启动恢复（§5.9）。**失败不阻止打开**：数据仍可读，只是库与载荷目录
    //    可能不一致；让应用起不来比"报一句载荷可能缺失"更糟。
    const store::RecoveryReport recovered =
            store::recover(*holder->impl_->db, result_dir_utf8, &err);
    out.recovery_ok = err.ok();
    out.recovery_detail = err.detail;
    out.temp_files_removed = recovered.temp_files_removed;
    out.orphan_dirs_moved = recovered.orphan_dirs_moved;
    out.payloads_missing = recovered.payloads_missing;
    out.unclean_shutdown = recovered.unclean_shutdown;
    out.quick_check_ok = recovered.quick_check_ok;
    out.quick_check_detail = recovered.quick_check_detail;

    // ⑤ 装配。适配器持有 `Database&`，所以它们必须活在这个对象里，
    //    不能单独返回——返回一个引用给调用方，库被销毁后它就是悬垂的。
    holder->impl_->results = std::make_unique<SqliteResultStore>(*holder->impl_->db, result_dir_utf8, diag);
    holder->impl_->files = std::make_unique<SqliteFileQuery>(*holder->impl_->db);
    holder->impl_->runs = std::make_unique<SqliteRunHistory>(*holder->impl_->db);
    holder->impl_->ids = std::make_unique<SqliteIdSource>(*holder->impl_->db);

    out.ok = true;
    out.code = store::code::kOk;
    return holder;
}

} // namespace app
} // namespace dva
