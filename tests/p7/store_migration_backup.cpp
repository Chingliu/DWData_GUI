// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 迁移前三件套备份（T-STORE-044 / 设计 DVA-DESIGN-TESTITEM-CONTEXT-001 §11 I2a）
//
// ## 这条用例钉什么
//
// `store::migrate()` 的自动备份只备 `.db`，回滚后是"有行没载荷"——而那种库
// **看起来完全正常**。所以装配层必须在迁移前用 `BackupService` 做三件套备份：
//
//   ① 升级前：结果目录旁出现 `<结果目录名>.backups/<ts>/manifest.json`；
//   ② 备份里的库+载荷可恢复；删掉一个载荷后恢复，该行被 `recover()` 标成
//      `payload_state=2`，其余行完好（ROADMAP 的判据原文）；
//   ③ 备份失败：**不迁移**，库停在旧版本；
//   ④ 已是最新版本：不重复备份。
//
// v2 **不发布**（T-STORE-041），所以这里通过 `open()` 的测试重载注入一个空迁移。
//
// ## DVA_MUTATION
//
//   * 删掉 ③' 的 `BackupService::backup_rotating` 调用 → ① 红（没有 manifest.json）；
//   * 备份失败后仍继续 `migrate()` → ③ 红（版本变成 2）；
//   * 把备份目录放进结果目录内部 → ① 的"结果目录旁"断言红（且会自我包含）。
//
// 数据目录一律 temp，不写仓库。

#include "adapters/backup_service.h"
#include "dva/application/Result.h"
#include "dva/store/Database.h"
#include "dva/store/Migration.h"
#include "dva/store/Schema.h"

#include "evidence.h"
#include "store_bootstrap.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace fs = std::filesystem;

using dva::app::BackupService;
using dva::app::RestoreReport;
using dva::app::StoreBootstrap;
using dva::app::StoreBootstrapReport;
using dva::application::AnalysisResult;
using dva::application::OutputDesc;
using dva::application::PersistenceState;
using dva::application::ResultId;
using dva::application::TaskState;
using dva::domain::AxisSpec;

namespace {

dva::test::Evidence evidence(DVA_TEST_ID);

int g_failures = 0;
int g_assertions = 0;

void check(bool condition, const char *what, const std::string &detail = std::string())
{
    evidence.add_assertions(1);
    ++g_assertions;
    if (condition) {
        std::printf("  [ok]   %s\n", what);
        return;
    }
    ++g_failures;
    std::printf("  [FAIL] %s%s%s\n", what, detail.empty() ? "" : " — ", detail.c_str());
}

struct TempDir
{
    fs::path path;
    TempDir()
    {
        // tests/AGENTS.md 规则 2：临时文件只写构建目录，不写源码树、不写系统 temp。
        path = fs::u8path(DVA_TEST_TMP_DIR)
                / ("dva_p7_migration_backup_"
                   + std::to_string(static_cast<long long>(
                           std::chrono::steady_clock::now().time_since_epoch().count())));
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

std::vector<fs::path> payload_files(const fs::path &dir)
{
    std::vector<fs::path> files;
    std::error_code ec;
    const fs::path root = dir / "payloads";
    if (!fs::is_directory(root, ec)) {
        return files;
    }
    for (const auto &entry : fs::recursive_directory_iterator(root, ec)) {
        if (entry.is_regular_file()) {
            files.push_back(entry.path());
        }
    }
    return files;
}

std::size_t backup_dirs(const fs::path &root)
{
    std::size_t n = 0;
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(root, ec)) {
        if (entry.is_directory()) {
            ++n;
        }
    }
    return n;
}

/// 只到 v1 的清单（造"升级前"的库）与完整清单（升级到最新）。
std::vector<dva::store::Migration> v1_only()
{
    return { dva::store::results_migrations().front() };
}

std::vector<dva::store::Migration> migrations_with_v2()
{
    return dva::store::results_migrations();
}

bool read_payload_states(dva::store::Database &db, std::map<std::int64_t, int> *states)
{
    dva::store::StoreError err;
    auto stmt = db.prepare("SELECT result_id, payload_state FROM results ORDER BY result_id", &err);
    if (!stmt) {
        return false;
    }
    for (;;) {
        dva::store::StoreError step_err;
        const bool row = stmt->step(&step_err);
        if (!step_err.ok()) {
            return false;
        }
        if (!row) {
            return true;
        }
        (*states)[stmt->column_int64(0)] = static_cast<int>(stmt->column_int64(1));
    }
}

bool read_schema_version(const std::string &result_dir, int *version)
{
    dva::store::StoreError err;
    auto db = dva::store::Database::open((fs::u8path(result_dir) / "dva-results.db").u8string(),
                                         dva::store::OpenMode::kReadOnly, dva::store::OpenOptions{},
                                         &err);
    if (!db) {
        return false;
    }
    *version = dva::store::schema_version(*db, &err);
    return err.ok();
}

} // namespace

int main()
{
    TempDir tmp;
    const std::string src = (tmp.path / "results").u8string();

    // ---- 0. 造一个 v1 库 + 两条带载荷的结果 ----
    std::vector<ResultId> ids;
    {
        StoreBootstrapReport report;
        auto boot = StoreBootstrap::open(src, v1_only(), 3, &report);
        check(boot != nullptr, "seed: v1 结果库应能打开");
        if (boot == nullptr) {
            std::printf("  detail: %s / %s\n", report.code.c_str(), report.detail.c_str());
            evidence.set_failures(g_failures);
            evidence.finish();
            return 1;
        }
        // 手工种两行结果 + 两个载荷文件（**不走 SqliteResultStore**：v2 起
        // commit 会写 `test_item_id` 等 v2 列，而这里故意只有 v1 schema——
        // 本用例验的是"升级前的备份"，不是 store）。
        for (int i = 0; i < 2; ++i) {
            const ResultId id = boot->ids().next_result();
            const fs::path payload_dir = fs::u8path(src) / "payloads" / std::to_string(id);
            std::error_code ec;
            fs::create_directories(payload_dir, ec);
            const fs::path payload = payload_dir / "0.dvpy";
            {
                std::FILE *f = std::fopen(payload.string().c_str(), "wb");
                if (f != nullptr) {
                    const char bytes[8] = { 'D', 'V', 'P', 'Y', 0, 0, 0, char(id) };
                    std::fwrite(bytes, 1, sizeof(bytes), f);
                    std::fclose(f);
                }
            }
            const std::string insert_results =
                    "INSERT INTO results(result_id, task_id, request_id,"
                    " channel_id, op_id, quality, terminal_state, persistence,"
                    " finished_unix_ms) VALUES("
                    + std::to_string(id) + ", 1, 2, 0, 'spectrum.bode', 0, 4, 2, 1000)";
            check(boot->db().exec(insert_results).ok(), "seed: 结果行应写入");
            const std::string insert_outputs =
                    "INSERT INTO result_outputs(result_id, output_index, output_id,"
                    " element_count, payload_rel, payload_bytes) VALUES("
                    + std::to_string(id) + ", 0, 'magnitude', 2, 'payloads/" + std::to_string(id)
                    + "/0.dvpy', 8)";
            check(boot->db().exec(insert_outputs).ok(), "seed: 输出行应写入");
            ids.push_back(id);
        }
        check(payload_files(fs::u8path(src)).size() == 2, "seed: 应有 2 个载荷文件");
    }

    // ---- 1. v1 → v2：迁移前必须有三件套备份 ----
    const std::vector<dva::store::Migration> migrations = migrations_with_v2();
    std::string backup_dir;
    {
        StoreBootstrapReport report;
        auto boot = StoreBootstrap::open(src, migrations, 3, &report);
        check(boot != nullptr, "upgrade: v2 注入后应能打开");
        if (boot == nullptr) {
            std::printf("  detail: %s / %s\n", report.code.c_str(), report.detail.c_str());
            evidence.set_failures(g_failures);
            evidence.finish();
            return 1;
        }
        // 版本号跟着清单走（加 v3 之后目标是 3）：写死 2 只会让"加了迁移"变成假红。
        check(report.from_version == 1 && report.to_version == dva::store::results_schema_version(),
              "upgrade: 版本必须真的从 1 走到最新");
        check(report.migration_backup_ok, "upgrade: 迁移前备份应成功");
        backup_dir = report.migration_backup_dir;
        check(!backup_dir.empty(), "upgrade: 必须报出备份目录");

        const fs::path backup = fs::u8path(backup_dir);
        check(fs::exists(backup / "dva-results.db"), "backup: 三件套之一——库");
        check(fs::exists(backup / "manifest.json"), "backup: 三件套之二——manifest.json");
        check(payload_files(backup).size() == 2, "backup: 三件套之三——两个载荷");
        check(backup.parent_path().parent_path() == tmp.path,
              "backup: 必须落在结果目录旁，不在结果目录内部");
        check(backup.parent_path().filename().u8string() == "results.backups",
              "backup: 根目录名必须是 <结果目录名>.backups");
    }

    // ---- 2. 已是最新版本：不重复备份 ----
    {
        StoreBootstrapReport report;
        auto boot = StoreBootstrap::open(src, migrations, 3, &report);
        check(boot != nullptr, "reopen: 最新版本的库应能打开");
        check(report.from_version == dva::store::results_schema_version()
                      && report.to_version == dva::store::results_schema_version(),
              "reopen: from == to == 最新版本，不该再迁移");
        check(report.migration_backup_dir.empty(), "reopen: 不升级就不该再做迁移前备份");
        check(backup_dirs(fs::u8path(src).parent_path() / "results.backups") == 1,
              "reopen: 备份目录数必须还是 1（不重复备份）");
    }

    // ---- 3. 删一个载荷再回滚 → 该行 payload_state=2，其余完好 ----
    {
        const fs::path backup = fs::u8path(backup_dir);
        std::vector<fs::path> payloads = payload_files(backup);
        check(payloads.size() == 2, "rollback: 先要有两个载荷可删");
        if (payloads.size() != 2) {
            evidence.set_failures(g_failures);
            evidence.finish();
            return 1;
        }
        const fs::path victim = payloads.front();
        const std::string victim_rel = fs::relative(victim, backup).generic_u8string();
        const std::int64_t victim_id =
                std::stoll(fs::path(victim_rel).parent_path().filename().u8string());
        std::error_code ec;
        fs::remove(victim, ec);
        check(!fs::exists(victim), "rollback: 载荷必须真的被删掉");

        const std::string restored = (tmp.path / "restored").u8string();
        const RestoreReport rr = BackupService::restore(backup_dir, restored);
        check(rr.ok, "rollback: 缺一个载荷不应让整份备份失效");
        check(rr.payloads_missing == 1, "rollback: 恢复报告应说缺 1 个载荷");

        StoreBootstrapReport report;
        auto boot = StoreBootstrap::open(restored, &report);
        check(boot != nullptr, "rollback: 恢复出来的 v1 库应能打开");
        if (boot != nullptr) {
            check(report.payloads_missing == 1, "rollback: recover() 应把缺载荷的那行标出来");
            std::map<std::int64_t, int> states;
            check(read_payload_states(boot->db(), &states), "rollback: 应能读出 payload_state");
            check(states.size() == 2, "rollback: 两条结果都必须还在");
            check(states[victim_id] == 2, "rollback: 被删载荷的那行必须是 payload_state=2");
            for (const ResultId id : ids) {
                if (static_cast<std::int64_t>(id) == victim_id) {
                    continue;
                }
                check(states[static_cast<std::int64_t>(id)] == 0,
                      "rollback: 其余行的 payload_state 必须仍是 0");
            }
        }
    }

    // ---- 4. 备份失败 → 不迁移，库停在旧版本 ----
    {
        const std::string bad = (tmp.path / "bad_results").u8string();
        {
            StoreBootstrapReport report;
            auto boot = StoreBootstrap::open(bad, v1_only(), 3, &report);
            check(boot != nullptr, "no-backup: 先造一个 v1 库");
            if (boot != nullptr) {
                // 同上：v1 schema + 手工 INSERT（commit 会写 v2 列）。
                const ResultId id = boot->ids().next_result();
                check(boot->db()
                              .exec("INSERT INTO results(result_id, task_id, request_id,"
                                    " channel_id, op_id, quality, terminal_state,"
                                    " persistence, finished_unix_ms) VALUES("
                                    + std::to_string(id)
                                    + ", 1, 2, 0, 'spectrum.bode', 0, 4, 2, 1000)")
                              .ok(),
                      "no-backup: 种子结果应能提交");
            }
        }

        // 把备份根目录做成普通文件：backup_rotating 建目录必然失败。
        const fs::path blocker = tmp.path / "bad_results.backups";
        {
            std::ofstream out(blocker, std::ios::binary | std::ios::trunc);
            out << "not a directory";
        }
        check(fs::exists(blocker) && !fs::is_directory(blocker),
              "no-backup: 先要造出「备份根目录不可用」的条件");

        StoreBootstrapReport report;
        auto boot = StoreBootstrap::open(bad, migrations, 3, &report);
        check(boot == nullptr, "no-backup: 备份失败必须拒绝打开（不迁移）");
        check(!report.migration_backup_ok, "no-backup: report 必须说备份失败");
        check(!report.code.empty() && report.code != dva::store::code::kOk,
              "no-backup: 必须给出可观察错误码");

        int version = -1;
        check(read_schema_version(bad, &version), "no-backup: 应能直接打开库读版本");
        check(version == 1, "no-backup: 库必须停在 v1（迁移没发生）");
    }

    evidence.set_failures(g_failures);
    evidence.finish();
    if (g_failures != 0) {
        std::fprintf(stderr, "%d failure(s), %d assertion(s)\n", g_failures, g_assertions);
        return 1;
    }
    std::printf("all %d assertions passed\n", g_assertions);
    return 0;
}
