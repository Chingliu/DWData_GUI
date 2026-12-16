// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 备份与恢复（P7-A5 / T-STORE-025，设计 §7.3、§11 A5）
//
// ## 这条用例钉的四件事
//
//   ① **三件套**：备份目录里必须有 `dva-results.db` + `payloads/` + `manifest.json`；
//   ② **manifest 最后写**：真 `_Exit(9)` 打在"载荷拷完、manifest 还没写"那一格，
//      子进程死后 `verify()` 必须拒掉这份备份（判据不是"函数返回 false"，是**文件不存在**）；
//   ③ **CRC 真的在比**：改一个载荷的字节 → `verify()` 报 `payload_crc_mismatch`；
//      删一个载荷 → 不是"备份无效"，而是 `payloads_missing=1`，恢复后其余行完好；
//   ④ **WAL 一致快照**：提交后不 checkpoint 就备份 → 备份里的行数仍等于提交后的行数
//      （直接拷 `.db` 会漏掉 `-wal` 里的最后几次提交，而那种库**看起来完全正常**）。
//
// ## DVA_MUTATION
//
//   * 把 manifest 移到载荷之前写 → ② 的子进程用例红（manifest 存在但备份不完整）；
//   * `verify()` 不比 CRC32（只看字节数）→ ③ 的"改一个字节"用例红；
//   * `backup_to` 换成 `fs::copy_file` → ④ 的 WAL 用例红（行数少）。
//
// 数据目录一律 temp，不写仓库。

#include "adapters/backup_service.h"
#include "adapters/sqlite_result_store.h"

#include "dva/application/Result.h"
#include "dva/store/Database.h"
#include "dva/store/Migration.h"
#include "dva/store/Schema.h"

#include "evidence.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#if defined(DVA_OS_WINDOWS) || defined(_WIN32)
#  include <process.h>
#else
#  include <sys/wait.h>
#  include <unistd.h>
#endif

namespace fs = std::filesystem;

using dva::app::BackupCrash;
using dva::app::BackupReport;
using dva::app::BackupService;
using dva::app::RestoreReport;

namespace {

dva::test::Evidence evidence(DVA_TEST_ID);

int g_failures = 0;
int g_assertions = 0;

void check(bool ok, const char *what, const std::string &detail = std::string())
{
    evidence.add_assertions(1);
    ++g_assertions;
    if (ok) {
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
        path = fs::temp_directory_path()
                / ("dva_p7_backup_"
                   + std::to_string(static_cast<long long>(
                           std::chrono::steady_clock::now().time_since_epoch().count())));
        std::error_code ec;
        fs::create_directories(path, ec);
    }
    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

dva::store::OpenOptions defaults()
{
    dva::store::OpenOptions o;
    o.wal = true;
    o.foreign_keys = true;
    return o;
}

/// 造一条结果：两路输出（各 4 个点）+ 一个 0 元素输出（`spectrum.bode` 的形态）。
dva::application::AnalysisResult make_result(std::int64_t id)
{
    using dva::application::AnalysisResult;
    using dva::application::OutputDesc;

    dva::domain::FrequencyAxis f;
    f.f_min_hz = 0.0;
    f.f_max_hz = 3.0;
    f.bins = 4;
    f.resolution_hz = 1.0;
    const dva::domain::AxisSpec axis = dva::domain::AxisSpec::make_frequency(f);

    AnalysisResult r;
    r.result_id = id;
    r.task_id = id;
    r.request_id = id;
    r.channel_id = 0;
    r.op_id = "spectrum.bode";
    r.op_version = "0.1.0-p4";
    r.engine_id = "org.dva.engine.m2c";
    r.engine_version = "0.1.0-p4";
    r.terminal_state = dva::application::TaskState::kSucceeded;
    r.quality = dva::domain::QualityLevel::kExact;
    r.started_unix_ms = 1000;
    r.finished_unix_ms = 1100;

    const auto add = [&r, &axis](const char *unit, double base) {
        OutputDesc o;
        o.unit = unit;
        o.axis = axis;
        o.dims = { 4 };
        o.data = { base, base + 1.0, base + 2.0, base + 3.0 };
        r.outputs.push_back(std::move(o));
    };
    add("Hz", 0.0);
    add("dB", -10.0);
    {
        OutputDesc o; // 0 元素：不写载荷文件（`payload_rel` 留空）
        o.unit_unknown = true;
        o.axis = axis;
        o.dims = { 0 };
        r.outputs.push_back(std::move(o));
    }
    return r;
}

/// 建库 → 迁移 → 写两条结果。返回时库已提交（可能有未 checkpoint 的 WAL）。
std::unique_ptr<dva::store::Database> make_db(const std::string &db_path,
                                              const std::string &result_dir, int count)
{
    dva::store::StoreError err;
    auto db =
            dva::store::Database::open(db_path, dva::store::OpenMode::kReadWrite, defaults(), &err);
    if (!db) {
        return nullptr;
    }
    if (dva::store::migrate(*db, dva::store::results_migrations(), &err).to_version
        != dva::store::results_schema_version()) {
        return nullptr;
    }
    dva::app::SqliteResultStore store(*db, result_dir);
    for (int i = 1; i <= count; ++i) {
        std::string commit_err;
        if (!store.commit(make_result(i), &commit_err)) {
            return nullptr;
        }
    }
    return db;
}

std::int64_t count_results(const fs::path &db_path)
{
    dva::store::StoreError err;
    auto db = dva::store::Database::open(db_path.u8string(), dva::store::OpenMode::kReadOnly,
                                         dva::store::OpenOptions{}, &err);
    if (!db) {
        return -1;
    }
    auto stmt = db->prepare("SELECT COUNT(*) FROM results", &err);
    if (!stmt || !stmt->step(&err)) {
        return -1;
    }
    return stmt->column_int64(0);
}

int run_child(const char *exe, const std::vector<std::string> &args)
{
#if defined(DVA_OS_WINDOWS) || defined(_WIN32)
    std::vector<const char *> argv;
    argv.push_back(exe);
    for (const std::string &a : args) {
        argv.push_back(a.c_str());
    }
    argv.push_back(nullptr);
    const intptr_t rc = _spawnv(_P_WAIT, exe, argv.data());
    return rc < 0 ? -1 : static_cast<int>(rc);
#else
    const pid_t pid = fork();
    if (pid == 0) {
        std::vector<char *> argv;
        argv.push_back(const_cast<char *>(exe));
        for (const std::string &a : args) {
            argv.push_back(const_cast<char *>(a.c_str()));
        }
        argv.push_back(nullptr);
        execv(exe, argv.data());
        _exit(127);
    }
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) < 0) {
        return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

} // namespace

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    // 子进程入口：在指定中断点真死一次，只为让父进程检查"manifest 在不在"。
    // 参数是 `<exe> --crash <point> <dest_dir>`，所以是 `argc >= 4`（第一版写成 5，
    // 于是子进程落进了父路径、把所有用例又跑了一遍并返回 1——"中断点没生效"的假象）。
    if (argc >= 4 && std::string(argv[1]) == "--crash") {
        evidence.disable("子进程（--crash）：故意在备份中途退出，不代表用例结论");
        TempDir tmp;
        const std::string result_dir = (tmp.path / "results").u8string();
        std::error_code mk_ec;
        fs::create_directories(fs::u8path(result_dir), mk_ec);
        const std::string db_path = result_dir + "/dva-results.db";
        auto db = make_db(db_path, result_dir, 1);
        if (!db) {
            return 2;
        }
        const BackupCrash point = std::string(argv[2]) == "after-db" ? BackupCrash::kAfterDb
                                                                     : BackupCrash::kAfterPayloads;
        BackupService::backup(*db, result_dir, argv[3], point);
        return 0; // 中断点没生效 = 变异没打上
    }

    std::printf("== p7.store_backup\n");

    // ---- ① 三件套 + 载荷逐个校验 -----------------------------------------
    fs::path backup_dir;
    fs::path result_dir;
    {
        TempDir tmp;
        result_dir = tmp.path / "results";
        std::error_code ec;
        fs::create_directories(result_dir, ec);
        auto db = make_db((result_dir / "dva-results.db").u8string(), result_dir.u8string(), 2);
        check(db != nullptr, "建库 + 两条结果");
        if (!db) {
            evidence.set_failures(g_failures);
            evidence.finish();
            return 1;
        }

        backup_dir = tmp.path / "backup";
        const BackupReport r =
                BackupService::backup(*db, result_dir.u8string(), backup_dir.u8string());
        check(r.ok, "备份成功", r.code + " / " + r.detail);
        check(r.manifest_written, "manifest 已写");
        check(fs::exists(backup_dir / "dva-results.db"), "备份里有库文件");
        check(fs::is_directory(backup_dir / "payloads"), "备份里有 payloads/");
        check(fs::exists(backup_dir / "manifest.json"), "备份里有 manifest.json");
        check(r.payload_count == 4, "2 条结果 × 2 路非空输出 = 4 个载荷",
              std::to_string(r.payload_count));
        check(r.payload_bytes > 0, "载荷字节数 > 0", std::to_string(r.payload_bytes));

        const RestoreReport v = BackupService::verify(backup_dir.u8string());
        check(v.ok, "verify 通过", v.code + " / " + v.detail);
        check(v.payloads_ok == 4, "verify 校验了 4 个载荷", std::to_string(v.payloads_ok));
        check(v.payloads_missing == 0 && v.payloads_bad == 0, "没有缺失/损坏");
        check(v.created_unix_ms == r.created_unix_ms, "manifest 时间戳读回一致");
    }

    // ---- ② 备份中途死：manifest 必须不存在 -------------------------------
    {
        TempDir tmp;
        const fs::path partial = tmp.path / "partial";
        const std::string exe = fs::absolute(fs::u8path(argv[0])).u8string();
        const int rc = run_child(exe.c_str(), { "--crash", "after-payloads", partial.u8string() });
        check(rc == 9, "子进程在 manifest 之前退出（_Exit(9)）", std::to_string(rc));
        check(fs::is_directory(partial / "payloads"), "载荷已经拷过去了（中断点确实在载荷之后）");
        check(!fs::exists(partial / "manifest.json"),
              "**manifest 不存在**（顺序：库 → 载荷 → manifest）");
        const RestoreReport v = BackupService::verify(partial.u8string());
        check(!v.ok && v.code == "backup_incomplete", "verify 拒绝这份备份",
              v.code + " / " + v.detail);
    }

    // ---- ③ 载荷被改一个字节 / 被删 ---------------------------------------
    {
        TempDir tmp;
        const fs::path src = tmp.path / "results";
        std::error_code ec;
        fs::create_directories(src, ec);
        auto db = make_db((src / "dva-results.db").u8string(), src.u8string(), 1);
        if (!db) {
            check(false, "建库（③）");
            evidence.set_failures(g_failures);
            evidence.finish();
            return 1;
        }
        const fs::path dst = tmp.path / "backup";
        check(BackupService::backup(*db, src.u8string(), dst.u8string()).ok, "备份（③）");

        // 改一个字节：CRC 必须报出来。
        const fs::path victim = dst / "payloads" / "1" / "0.dvpy";
        check(fs::exists(victim), "找到载荷 payloads/1/0.dvpy");
        {
            std::fstream f(victim, std::ios::in | std::ios::out | std::ios::binary);
            if (f) {
                f.seekp(20, std::ios::beg);
                const char b = '\x7f';
                f.write(&b, 1);
            }
        }
        const RestoreReport bad = BackupService::verify(dst.u8string());
        check(!bad.ok && bad.code == "payload_crc_mismatch", "改一个字节 → CRC 不符被拒",
              bad.code + " / " + bad.detail);
        check(bad.payloads_bad == 1, "恰好 1 个载荷坏", std::to_string(bad.payloads_bad));

        // 删一个载荷：不是"备份无效"，而是"缺 1 个"，恢复后其余行完好。
        fs::remove(victim, ec);
        const RestoreReport gone = BackupService::verify(dst.u8string());
        check(gone.ok, "缺载荷时 verify 仍通过（缺 ≠ 坏）", gone.code + " / " + gone.detail);
        check(gone.payloads_missing == 1, "报告缺 1 个载荷", std::to_string(gone.payloads_missing));

        const fs::path restored = tmp.path / "restored";
        const RestoreReport rr = BackupService::restore(dst.u8string(), restored.u8string());
        check(rr.ok, "缺载荷也能恢复", rr.code + " / " + rr.detail);
        check(fs::exists(restored / "dva-results.db"), "恢复出了库文件");
        check(!fs::exists(restored / "manifest.json"), "恢复出来的不是一份新备份（无 manifest）");
        check(count_results(restored / "dva-results.db") == 1, "恢复后库里 1 条结果");
    }

    // ---- ④ WAL 一致快照：提交后不 checkpoint 就备份 -----------------------
    {
        TempDir tmp;
        const fs::path src = tmp.path / "results";
        std::error_code ec;
        fs::create_directories(src, ec);
        auto db = make_db((src / "dva-results.db").u8string(), src.u8string(), 3);
        if (!db) {
            check(false, "建库（④）");
            evidence.set_failures(g_failures);
            evidence.finish();
            return 1;
        }
        // 库还开着、WAL 里还有未 checkpoint 的页——这正是"直接拷 .db 会漏事务"的现场。
        const fs::path dst = tmp.path / "backup";
        check(BackupService::backup(*db, src.u8string(), dst.u8string()).ok, "库开着时备份");
        check(count_results(dst / "dva-results.db") == 3,
              "备份里的行数 == 提交后的行数（WAL 一致快照）",
              std::to_string(count_results(dst / "dva-results.db")));
    }

    // ---- ⑤ 不覆盖：目标非空 / 往已有备份里再备 ----------------------------
    {
        TempDir tmp;
        const fs::path src = tmp.path / "results";
        std::error_code ec;
        fs::create_directories(src, ec);
        auto db = make_db((src / "dva-results.db").u8string(), src.u8string(), 1);
        if (!db) {
            check(false, "建库（⑤）");
            evidence.set_failures(g_failures);
            evidence.finish();
            return 1;
        }
        const fs::path dst = tmp.path / "backup";
        check(BackupService::backup(*db, src.u8string(), dst.u8string()).ok, "首次备份");
        const BackupReport again = BackupService::backup(*db, src.u8string(), dst.u8string());
        check(!again.ok && again.code == "dest_not_empty", "不往已有备份里叠加",
              again.code + " / " + again.detail);

        const fs::path busy = tmp.path / "busy";
        fs::create_directories(busy, ec);
        std::ofstream(busy / "something.txt") << "x";
        const RestoreReport rr = BackupService::restore(dst.u8string(), busy.u8string());
        check(!rr.ok && rr.code == "dest_not_empty", "恢复不覆盖非空目录",
              rr.code + " / " + rr.detail);
    }

    // ---- ⑥ 轮转：只保留最近 N 份，且不碰别人的目录 ------------------------
    {
        TempDir tmp;
        const fs::path src = tmp.path / "results";
        std::error_code ec;
        fs::create_directories(src, ec);
        auto db = make_db((src / "dva-results.db").u8string(), src.u8string(), 1);
        if (!db) {
            check(false, "建库（⑥）");
            evidence.set_failures(g_failures);
            evidence.finish();
            return 1;
        }
        const fs::path root = tmp.path / "backups";
        for (int i = 1; i <= 5; ++i) {
            const BackupReport r =
                    BackupService::backup_rotating(*db, src.u8string(), root.u8string(), 3);
            check(r.ok, ("轮转备份 #" + std::to_string(i)).c_str(), r.code + " / " + r.detail);
        }
        std::size_t dirs = 0;
        fs::path newest;
        for (const auto &entry : fs::directory_iterator(root, ec)) {
            if (!entry.is_directory()) {
                continue;
            }
            ++dirs;
            if (entry.path() > newest) {
                newest = entry.path();
            }
        }
        check(dirs == 3, "5 次备份后只剩 3 份", std::to_string(dirs));
        check(BackupService::verify(newest.u8string()).ok, "留下的是**最新**那份且可用",
              newest.filename().u8string());

        // 用户往备份根目录里放的东西不许被当成旧备份删掉。
        fs::create_directories(root / "readme", ec);
        std::ofstream(root / "readme" / "note.txt") << "hand-written";
        const BackupReport r =
                BackupService::backup_rotating(*db, src.u8string(), root.u8string(), 3);
        check(r.ok, "再来一次轮转", r.code);
        check(fs::exists(root / "readme" / "note.txt"), "不是备份的目录/文件不许删");
    }

    evidence.set_failures(g_failures);
    evidence.finish();
    if (g_failures != 0) {
        std::printf("p7.store_backup: FAIL: %d / %d 条\n", g_failures, g_assertions);
        return 1;
    }
    std::printf("p7.store_backup: PASS（%d 条断言）\n", g_assertions);
    return 0;
}
