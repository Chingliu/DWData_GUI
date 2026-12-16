// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// Schema 版本与迁移器（P7-A1 判据 / T-STORE-017）
//
// ## 这条用例的靶子
//
// 设计 §7.1 的六条规则里，四条只有"制造异常"才能证明：
//
//   ① 空库 → 迁移 → 版本 1，且建出来的表**真的来自那份 .sql**（不是代码里另抄的一份）；
//   ② 已是最新 → 不重复执行、不重复备份（幂等）；
//   ③ 库比程序新 → 拒绝，且**一个字节都没动**（规则 4）；
//   ④ 某一步失败 → 回滚，库停在旧版本，**半截的表不存在**（规则 2）；
//   ⑤ 迁移前有备份，且备份能打开、停在旧版本、数据在（规则 3 + 6 的"回滚=恢复备份"）；
//   ⑥ 版本号不递增 → 直接拒绝（不是"跑到一半才发现"）。
//
// ## DVA_MUTATION（改哪一行会红）
//
//   * 去掉每步的 `BEGIN IMMEDIATE`/`COMMIT` → ④ 变红（失败后 `mig_ok` 表残留）；
//   * 去掉 `backup_to` 调用 → ⑤ 变红（`backup_path` 为空、文件不存在）；
//   * 把 `from_version > code_version` 的判断删掉 → ③ 变红（旧程序会去跑"降级"，
//     而 SQLite 里没有降级这回事，结果是库被写坏）。

#include "dva/store/Database.h"
#include "dva/store/Migration.h"
#include "dva/store/Schema.h"

#include "evidence.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace dva::store;

namespace {

dva::test::Evidence evidence(DVA_TEST_ID);

int g_failures = 0;
int g_assertions = 0;

void check(bool condition, const char *what, const std::string &detail = std::string())
{
    evidence.add_assertions(1);
    ++g_assertions;
    if (!condition) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %s%s%s\n", what, detail.empty() ? "" : " — ", detail.c_str());
    }
}

struct TempDir
{
    fs::path path;
    TempDir()
    {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path()
                / ("dva_p7_migrate_" + std::to_string(static_cast<long long>(stamp)));
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path, ec);
    }
    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

OpenOptions defaults()
{
    return OpenOptions{};
}

/// 只跑到 v1 的迁移清单：用来造"升级前"的库（v2 已进入生产清单）。
std::vector<Migration> v1_only()
{
    const std::vector<Migration> &all = results_migrations();
    return { all.front() };
}

bool table_present(Database &db, const char *name)
{
    StoreError err;
    auto stmt = db.prepare("SELECT 1 FROM sqlite_master WHERE type='table' AND name = ?", &err);
    if (!stmt) {
        return false;
    }
    stmt->bind_text(1, name);
    StoreError step_err;
    return stmt->step(&step_err);
}

} // namespace

int main()
{
    TempDir tmp;

    // ---- ① 空库 → v1 ------------------------------------------------------
    const std::string db_path = (tmp.path / "dva-results.db").string();
    {
        StoreError err;
        auto db = Database::open(db_path, OpenMode::kReadWrite, defaults(), &err);
        check(db != nullptr, "open: 新库应能创建");
        if (!db) {
            return 1;
        }

        // 冻结时登记的未验证项 U-1：本机是 3.53，而目标版本是 vendored 3.45。
        // 这条断言把「跑的是 3.45」从假设变成事实——否则"在 3.45 上验过"永远无法证伪。
        check(Database::library_version() == "3.45.0",
              "version: 必须链的是 vendored 3.45.0（U-1）");

        check(schema_version(*db, &err) == 0, "version: 空库应读作 0（表还不存在，不是错误）");

        const MigrationReport report = migrate(*db, results_migrations(), &err);
        check(err.ok(), "migrate: v1 应成功");
        check(report.from_version == 0 && report.to_version == results_schema_version(),
              "migrate: 0 → 最新");
        check(report.applied.size() == results_migrations().size() && report.applied[0] == "1:init",
              "migrate: 应按顺序执行全部迁移（首步 1:init）");
        check(report.backup_path.empty(), "migrate: 新建库不该产生备份（没有东西可备）");

        // 表真的建出来了：抽查三张——一张是核心表、一张是 v1.1 新增的、一张是序列表。
        check(table_present(*db, "results"), "schema: results 表存在");
        check(table_present(*db, "feature_points"), "schema: feature_points 表存在（v1.1 修正）");
        check(table_present(*db, "id_sequences"), "schema: id_sequences 表存在");
        check(schema_version(*db, &err) == results_schema_version(), "version: 迁移后应为最新版本");
        check(table_present(*db, "source_occurrences"), "schema: source_occurrences 表存在（v2）");
        check(table_present(*db, "test_item_snapshots"),
              "schema: test_item_snapshots 表存在（v2）");
        check(table_present(*db, "monitor_sessions"), "schema: monitor_sessions 表存在（v2）");
        check(table_present(*db, "offline_import_batches"),
              "schema: offline_import_batches 表存在（v2）");

        // 给门禁用的 schema 快照：把 `sqlite_master` 里的对象名导出来，
        // 由 `tools/p7_gates.py` 与 `docs/specs/schema-v1-*.sql` 里的 CREATE 语句比对。
        // 为什么要这么绕：DDL 是编译进二进制的，门禁拿不到"编译进去的那份"，
        // 只能让用例把它**实际建出来的东西**吐出来，两边对得上才算同源。
        if (const char *dump = std::getenv("DVA_P7_SCHEMA_DUMP")) {
            std::FILE *f = std::fopen(dump, "wb");
            if (f != nullptr) {
                auto stmt = db->prepare("SELECT type || '|' || name FROM sqlite_master "
                                        "WHERE name NOT LIKE 'sqlite_%' ORDER BY 1",
                                        &err);
                StoreError dump_err;
                while (stmt && stmt->step(&dump_err)) {
                    const std::string line = stmt->column_text(0) + "\n";
                    std::fwrite(line.data(), 1, line.size(), f);
                }
                std::fclose(f);
            }
        }

        // ---- ② 幂等 -------------------------------------------------------
        const MigrationReport again = migrate(*db, results_migrations(), &err);
        check(err.ok(), "migrate: 重复调用应成功");
        check(!again.changed() && again.applied.empty(), "migrate: 已是最新时不应有动作");
        check(again.backup_path.empty(), "migrate: 已是最新时不应备份");
    }

    // ---- ③ 库比程序新：拒绝，且不动库 --------------------------------------
    {
        StoreError err;
        auto db = Database::open(db_path, OpenMode::kReadWrite, defaults(), &err);
        if (!db) {
            return 1;
        }
        const std::string ahead = std::to_string(results_schema_version() + 1);
        check(db->exec("UPDATE schema_meta SET value='" + ahead + "' WHERE key='schema.version'")
                      .ok(),
              "setup: 把版本改成本程序之后的一版（模拟新版程序写过的库）");

        err.clear();
        const MigrationReport report = migrate(*db, results_migrations(), &err);
        check(err.code == code::kVersionAhead, "ahead: 库版本高于程序时必须报 version_ahead");
        check(!report.changed(), "ahead: 不应有任何迁移动作");
        check(schema_version(*db, &err) == results_schema_version() + 1,
              "ahead: 版本必须原样不动（不许被「修」回程序版本）");
        check(table_present(*db, "results"), "ahead: 表结构必须原样");
    }

    // ---- ④ 中途失败：回滚，库停在旧版本 ------------------------------------
    {
        const std::string fresh = (tmp.path / "fail.db").string();
        StoreError err;
        auto db = Database::open(fresh, OpenMode::kReadWrite, defaults(), &err);
        if (!db) {
            return 1;
        }

        std::vector<Migration> bad = {
            Migration{ 1, "half_broken",
                       "CREATE TABLE mig_ok(a INTEGER) STRICT;\n"
                       "CREATE TABLE bad_syntax(a) STRICT, NOT_A_REAL_CONSTRAINT;" },
        };

        err.clear();
        const MigrationReport report = migrate(*db, bad, &err);
        check(!err.ok(), "rollback: 坏 SQL 必须报错（不许静默成功）");
        check(!report.changed(), "rollback: 版本必须停在 0");
        check(schema_version(*db, &err) == 0, "rollback: 版本仍是 0");
        check(!table_present(*db, "mig_ok"),
              "rollback: 同一步里已建的表必须一起回滚（半截 schema 比失败更坏）");
    }

    // ---- ⑤ 有数据的库升级：先备份，备份停在旧版本，数据还在 -----------------
    {
        const std::string live = (tmp.path / "live.db").string();
        StoreError err;
        auto db = Database::open(live, OpenMode::kReadWrite, defaults(), &err);
        if (!db) {
            return 1;
        }
        check(migrate(*db, v1_only(), &err).to_version == 1, "setup: 先升到 v1");
        check(db->exec("INSERT INTO seen(identity_key, seen_unix_ns) VALUES('v1|a', 1)").ok(),
              "setup: 造一行数据");

        err.clear();
        const MigrationReport report = migrate(*db, results_migrations(), &err);
        check(err.ok(), "v2: 升级应成功");
        check(report.from_version == 1 && report.to_version == results_schema_version(),
              "v2: 1 → 最新");
        // "v1 之后每一步都按顺序跑"——步数跟着清单走，不写死。
        // 写死 1 的那版在加 v3 时变成假红（红的是断言，不是产品）。
        check(report.applied.size() == static_cast<std::size_t>(results_schema_version() - 1)
                      && !report.applied.empty() && report.applied[0].rfind("2:", 0) == 0,
              "v2: 从 v1 起按清单顺序执行（先是 v2）");
        check(!report.backup_path.empty(), "v2: 升级前必须有备份（§7.1 规则 3）");
        check(fs::exists(fs::u8path(report.backup_path)), "v2: 备份文件应真的存在");

        // 备份必须停在旧版本，且带着旧数据——这才是"回滚 = 恢复备份"能成立的前提。
        StoreError backup_err;
        auto backup_db =
                Database::open(report.backup_path, OpenMode::kReadOnly, defaults(), &backup_err);
        check(backup_db != nullptr, "v2: 备份应能作为独立库打开");
        if (backup_db) {
            check(schema_version(*backup_db, &backup_err) == 1, "v2: 备份里的版本应是 1");
            auto stmt = backup_db->prepare("SELECT COUNT(*) FROM seen", &backup_err);
            StoreError step_err;
            check(stmt && stmt->step(&step_err) && stmt->column_int64(0) == 1,
                  "v2: 备份里应保留旧数据（不是空库）");
        }

        // 升级后数据仍在。
        auto count = db->prepare("SELECT COUNT(*) FROM seen", &err);
        StoreError step_err;
        check(count && count->step(&step_err) && count->column_int64(0) == 1,
              "v2: 升级后旧数据必须还在");
    }

    // ---- ⑥ 版本号不递增：直接拒绝 -----------------------------------------
    {
        const std::string fresh = (tmp.path / "order.db").string();
        StoreError err;
        auto db = Database::open(fresh, OpenMode::kReadWrite, defaults(), &err);
        if (!db) {
            return 1;
        }
        std::vector<Migration> dup = {
            Migration{ 2, "b", "CREATE TABLE t2(a INTEGER) STRICT" },
            Migration{ 2, "c", "CREATE TABLE t3(a INTEGER) STRICT" },
        };
        err.clear();
        const MigrationReport report = migrate(*db, dup, &err);
        check(err.code == code::kMisuse, "order: 重复版本号必须报 misuse");
        check(!report.changed() && !table_present(*db, "t2"),
              "order: 发现顺序问题时不该已经建了表");
    }

    // ---- ⑦ 系统库清单 -----------------------------------------------------
    {
        const std::string sys_path = (tmp.path / "dva.db").string();
        StoreError err;
        auto db = Database::open(sys_path, OpenMode::kReadWrite, defaults(), &err);
        if (!db) {
            return 1;
        }
        const MigrationReport report = migrate(*db, system_migrations(), &err);
        check(err.ok() && report.to_version == 1, "system: 系统库应能升到 v1");
        check(table_present(*db, "users"), "system: users 表存在");
        check(!table_present(*db, "results"), "system: 系统库不该有结果表（两库分离，DEV-037）");
    }

    // ---- ⑧ 4 万行迁移：行数不变、关键字段不变（P7-A5 / T-STORE-041）-------
    //
    // ⑤ 证的是"机制能跑"（1 行数据）。这条证的是"在**有量的**库上也跑得完且不丢"：
    // 40 万行是设计里的规模上限，这里用 4 万行（1/10）把"迁移是不是逐行扫、
    // 会不会中途超时/丢字段"这类问题照出来。
    {
        const std::string big = (tmp.path / "big.db").string();
        StoreError err;
        auto db = Database::open(big, OpenMode::kReadWrite, defaults(), &err);
        if (!db) {
            check(false, "big: 建库");
            evidence.set_failures(g_failures);
            evidence.finish();
            return 1;
        }
        check(migrate(*db, v1_only(), &err).to_version == 1, "big: 先升到 v1");

        // 一个事务里插 4 万行：逐条 autocommit 会慢到分钟级（每次一次 fsync）。
        constexpr int kRows = 40000;
        check(db->exec("BEGIN IMMEDIATE").ok(), "big: 开事务");
        auto ins = db->prepare("INSERT INTO results(result_id, run_id, file_pk, channel_id,"
                               " op_id, quality, terminal_state, persistence, finished_unix_ms)"
                               " VALUES(?, NULL, NULL, 0, 'spectrum.bode', 0, 4, 2, ?)",
                               &err);
        bool inserted = ins != nullptr;
        for (int i = 1; inserted && i <= kRows; ++i) {
            StoreError step_err;
            ins->bind_int64(1, i);
            ins->bind_int64(2, 1000 + i);
            // **不能看 `step()` 的返回值**：它对 INSERT 恒返回 false（"没有行"），
            // 那是成功而不是失败——第一版就是这么只插进去 1 行的。
            (void)ins->step(&step_err);
            if (!step_err.ok()) {
                inserted = false;
                break;
            }
            ins->reset();
        }
        check(inserted, "big: 插入 4 万行");
        check(db->exec("COMMIT").ok(), "big: 提交");

        const auto scalar = [&db](const char *sql) -> long long {
            StoreError e;
            auto stmt = db->prepare(sql, &e);
            StoreError step_err;
            if (!stmt || !stmt->step(&step_err)) {
                return -1;
            }
            return static_cast<long long>(stmt->column_int64(0));
        };
        check(scalar("SELECT COUNT(*) FROM results") == kRows, "big: 迁移前 4 万行",
              std::to_string(scalar("SELECT COUNT(*) FROM results")));
        // 关键字段的"指纹"：条数之外还要证值没被改写。
        const long long sum_before = scalar("SELECT SUM(finished_unix_ms) FROM results");
        const long long max_before = scalar("SELECT MAX(finished_unix_ms) FROM results");

        err.clear();
        const MigrationReport report = migrate(*db, results_migrations(), &err);
        check(err.ok(), "big: 迁移到最新版本", err.detail);
        check(report.from_version == 1 && report.to_version == results_schema_version(),
              "big: 1 → 最新");
        check(!report.backup_path.empty() && fs::exists(fs::u8path(report.backup_path)),
              "big: 迁移前有备份");

        check(scalar("SELECT COUNT(*) FROM results") == kRows, "big: 迁移后行数不变",
              std::to_string(scalar("SELECT COUNT(*) FROM results")));
        check(scalar("SELECT SUM(finished_unix_ms) FROM results") == sum_before,
              "big: finished_unix_ms 之和不变");
        check(scalar("SELECT MAX(finished_unix_ms) FROM results") == max_before,
              "big: finished_unix_ms 最大值不变");
        check(scalar("SELECT COUNT(DISTINCT op_id) FROM results") == 1, "big: op_id 没被改写");

        // 备份必须停在 v1 且带着这 4 万行——"回滚 = 恢复备份"要能成立。
        StoreError b_err;
        auto backup_db =
                Database::open(report.backup_path, OpenMode::kReadOnly, defaults(), &b_err);
        check(backup_db != nullptr, "big: 备份能作为独立库打开");
        if (backup_db) {
            check(schema_version(*backup_db, &b_err) == 1, "big: 备份停在 v1");
            auto stmt = backup_db->prepare("SELECT COUNT(*) FROM results", &b_err);
            StoreError step_err;
            check(stmt && stmt->step(&step_err) && stmt->column_int64(0) == kRows,
                  "big: 备份里也是 4 万行");
        }
    }

    evidence.set_failures(g_failures);
    evidence.finish();

    std::printf("%s: %d 条断言，%d 条失败\n", g_failures == 0 ? "PASS" : "FAIL", g_assertions,
                g_failures);
    return g_failures == 0 ? 0 : 1;
}
