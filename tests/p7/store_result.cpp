// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果写入与崩溃恢复（P7-A2 判据 / 设计 §5.2、§5.9）
//
// ## 这条用例的靶子
//
// 设计 §5.2 的顺序是"载荷先行、行后行、单事务"。顺序错了不会报错，只会留下
// 一种**看起来正常**的坏状态，所以这里逐条制造：
//
//   ① 往返：写进去 → 换一个 `Database` 实例读回 → 逐字段相等（含载荷与特征点）；
//   ② 幂等：同一 `result_id` 再写一次 → 不覆盖（覆盖 = 把一次重算悄悄换成另一次）；
//   ③ 失败原子性：第 2 个载荷写不进去 → 库里 0 行、`payloads/` 下 0 个文件；
//   ④ 崩溃四连：子进程在四个点真 `_Exit(9)`，父进程检查残骸并跑恢复。
//
// ④ 必须是**真进程死亡**：用 `return false` 模拟，测到的是"我们写了清理代码"，
// 不是"崩溃之后数据仍然自洽"。
//
// ## DVA_MUTATION（改哪一行会红）
//
//   * 把载荷写移到 INSERT 之后 → ③ 变红（失败时库里留了行）；
//   * 把 `ON CONFLICT DO NOTHING` 换成 `OR REPLACE` → ② 变红（数据被覆盖）；
//   * 把 `BEGIN IMMEDIATE` 换成 `BEGIN` → ③ 在并发下才会红（单线程测不出来，
//     这条留给 A4 的并发用例，这里只用断言说明为什么换）。

#include "dva/store/Database.h"
#include "dva/store/Migration.h"
#include "dva/store/Payload.h"
#include "dva/store/Recovery.h"
#include "dva/store/ResultRepository.h"
#include "dva/store/Schema.h"

#include "evidence.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#if defined(_WIN32)
#  include <process.h>
#else
#  include <sys/wait.h>
#  include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace dva::store;

namespace {

dva::test::Evidence evidence(DVA_TEST_ID);

int g_failures = 0;
int g_assertions = 0;

void check(bool condition, const char *what)
{
    evidence.add_assertions(1);
    ++g_assertions;
    if (!condition) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %s\n", what);
    }
}

struct TempDir
{
    fs::path path;
    TempDir()
    {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path()
                / ("dva_p7_result_" + std::to_string(static_cast<long long>(stamp)));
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

std::size_t count_payload_files(const fs::path &result_dir)
{
    const fs::path dir = result_dir / "payloads";
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) {
        return 0;
    }
    std::size_t n = 0;
    for (fs::recursive_directory_iterator it(dir, ec), end; it != end; it.increment(ec)) {
        if (ec) {
            break;
        }
        const std::string name = it->path().filename().u8string();
        if (name.size() > 5 && name.compare(name.size() - 5, 5, ".dvpy") == 0) {
            ++n;
        }
    }
    return n;
}

ResultRecord make_record(std::int64_t id)
{
    ResultRecord r;
    r.result_id = id;
    r.task_id = 11;
    r.request_id = 12;
    r.channel_id = 3;
    r.op_id = "feature.analysis";
    r.op_version = "0.1.0-p4";
    r.parameters_json = R"({"feature_id":11,"l":1024})";
    r.input_fingerprint = "blake3-256:abcd";
    r.quality = 1;
    r.terminal_state = 4;
    r.persistence = 2;
    r.finished_unix_ms = 1'767'225'600'000;
    r.segment_start_s = 12.5;
    r.feature_id = 11;
    r.operator_name = "admin";
    r.test_item_name = "B790-XXX";
    r.channel_name = "通道5";

    OutputRecord series;
    series.output_id = "feature";
    series.dims_json = "[10]";
    series.unit = "";
    series.unit_unknown = true;
    series.axis_json = R"({"kind":1,"sample_rate_hz":25600})";
    series.dim_labels_json = "[]";
    series.element_count = 10;
    series.data = { 0.87, 0.99, 0.95, 0.93, 0.91, 0.90, 0.88, 0.86, 0.85, 0.84 };

    OutputRecord diag;
    diag.output_id = "diagnostics";
    diag.dims_json = "[]";
    diag.element_count = 0; // 文本输出：没有载荷（合法的 payload_state=1 那一类）
    diag.quality = std::nullopt;

    r.outputs = { series, diag };

    for (int i = 0; i < 10; ++i) {
        r.points.push_back(FeaturePoint{ i, 0.04 * (i + 1), 0.87 - 0.003 * i });
    }
    return r;
}

/// 子进程入口：写到一半就 `_Exit(9)`，不给任何清理机会。
int child_crash(const char *point, const char *db_path, const char *result_dir,
                std::int64_t result_id)
{
    StoreError err;
    auto db = Database::open(db_path, OpenMode::kReadWrite, defaults(), &err);
    if (!db) {
        std::fprintf(stderr, "child: open failed: %s\n", err.detail.c_str());
        return 2;
    }
    migrate(*db, results_migrations(), &err);

    CrashPoint crash = CrashPoint::kNone;
    const std::string p(point);
    if (p == "after_temp") {
        crash = CrashPoint::kAfterTemp;
    } else if (p == "after_rename") {
        crash = CrashPoint::kAfterRename;
    } else if (p == "after_insert") {
        crash = CrashPoint::kAfterInsert;
    } else if (p == "after_commit") {
        crash = CrashPoint::kAfterCommit;
    }

    const StoreError ins = insert(*db, make_record(result_id), result_dir, crash);
    // 走到这里说明注入点没命中（或插入失败）——父进程会据此报红。
    std::fprintf(stderr, "child: insert returned %s (%s)\n", ins.code.c_str(), ins.detail.c_str());
    return 3;
}

} // namespace

int main(int argc, char **argv)
{
    if (argc >= 6 && std::string(argv[1]) == "--crash") {
        return child_crash(argv[2], argv[3], argv[4], std::atoll(argv[5]));
    }

    TempDir tmp;
    const std::string db_path = (tmp.path / "dva-results.db").string();
    const std::string result_dir = tmp.path.u8string();

    StoreError err;
    auto db = Database::open(db_path, OpenMode::kReadWrite, defaults(), &err);
    check(db != nullptr, "open: 新库应能创建");
    if (!db) {
        return 1;
    }
    check(migrate(*db, results_migrations(), &err).to_version == results_schema_version(),
          "setup: 迁移到最新版本");

    // ---- ① 往返 ------------------------------------------------------------
    const ResultRecord original = make_record(1);
    check(insert(*db, original, result_dir).ok(), "insert: 首次写入应成功");
    check(count(*db, &err) == 1, "insert: 应有 1 条结果");
    check(count_payload_files(tmp.path) == 1, "insert: 只应为有数据的输出写载荷（文本输出不写）");

    {
        // 换一个连接读：证明数据真在库里，不是内存里的残留。
        StoreError read_err;
        auto db2 = Database::open(db_path, OpenMode::kReadWrite, defaults(), &read_err);
        check(db2 != nullptr, "reopen: 应能重开");
        if (db2) {
            auto back = find(*db2, 1, result_dir, true, &read_err);
            check(back.has_value(), "find: 应能读回");
            if (back) {
                check(back->op_id == original.op_id, "find: op_id 相等");
                check(back->parameters_json == original.parameters_json,
                      "find: parameters 原样保留（.dvres 是丢的）");
                check(back->segment_start_s.has_value()
                              && *back->segment_start_s == *original.segment_start_s,
                      "find: segment_start_s 相等（REAL 不能被当文本存）");
                check(back->feature_id == original.feature_id, "find: feature_id 相等");
                check(back->outputs.size() == 2, "find: 两路输出都在");
                if (back->outputs.size() == 2) {
                    check(back->outputs[0].unit_unknown, "find: unit_unknown 保留");
                    check(back->outputs[0].axis_json == original.outputs[0].axis_json,
                          "find: axis 原样保留");
                    check(back->outputs[0].data == original.outputs[0].data,
                          "find: 载荷逐值相等（10 个点，不是 1 个）");
                    check(!back->outputs[1].quality.has_value(),
                          "find: quality 缺席仍是缺席（不是被默认成 0）");
                }
                // ② 特征点：N-1 的正面防线
                check(back->points.size() == 10, "find: 特征点应为 10 个（防 N-1 回退）");
                bool same = back->points.size() == original.points.size();
                for (std::size_t i = 0; same && i < back->points.size(); ++i) {
                    same = back->points[i].index == original.points[i].index
                            && back->points[i].t_s == original.points[i].t_s
                            && back->points[i].value == original.points[i].value;
                }
                check(same, "find: 特征点逐点相等（t_s 与 value 都是 bit 级）");
            }
        }
    }

    // ---- ② 幂等：不覆盖 ----------------------------------------------------
    {
        ResultRecord again = make_record(1);
        again.outputs[0].data = { 1.0, 2.0 }; // 换一份数据
        again.outputs[0].element_count = 2;
        check(insert(*db, again, result_dir).ok(), "idempotent: 重复写入应返回成功");
        check(count(*db, &err) == 1, "idempotent: 不应多出一行");

        auto back = find(*db, 1, result_dir, true, &err);
        check(back && back->outputs.size() == 2, "idempotent: 原行仍完整");
        check(back && back->outputs[0].data == original.outputs[0].data,
              "idempotent: 数据必须还是第一次那份（不覆盖）");
    }

    // ---- ③ 载荷写失败：库里 0 行、目录 0 文件 -------------------------------
    {
        // 造一个"写不进去"的载荷路径：在 .tmp 该在的位置放一个目录。
        const fs::path blocker = tmp.path / "payloads" / "2" / "0.dvpy.tmp";
        std::error_code ec;
        fs::create_directories(blocker, ec);

        const std::size_t before_rows = static_cast<std::size_t>(count(*db, &err));
        const std::size_t before_files = count_payload_files(tmp.path);

        ResultRecord failing = make_record(2);
        const StoreError ins = insert(*db, failing, result_dir);
        check(!ins.ok(), "atomic: 载荷写不进去时必须报错");

        check(static_cast<std::size_t>(count(*db, &err)) == before_rows,
              "atomic: 失败后不能留下结果行");
        check(count_payload_files(tmp.path) == before_files,
              "atomic: 失败后不能留下载荷文件（本事务写的要删掉）");

        fs::remove_all(blocker, ec);
    }

    // ---- ④ 崩溃四连 --------------------------------------------------------
    {
        // **不经 shell**：`std::system` 要过一层命令解释器，路径带引号时会被它的
        // 引号规则吃掉（实测报"文件名、目录名或卷标语法不正确"）。直接 spawn，
        // 参数一个是一个。
        const std::string exe = fs::absolute(fs::u8path(argv[0])).u8string();
        auto run_child = [&](const char *point, std::int64_t id) {
            const std::string id_text = std::to_string(id);
#if defined(_WIN32)
            const intptr_t rc =
                    _spawnl(_P_WAIT, exe.c_str(), exe.c_str(), "--crash", point, db_path.c_str(),
                            result_dir.c_str(), id_text.c_str(), nullptr);
            return rc == 9;
#else
            const pid_t pid = fork();
            if (pid == 0) {
                execl(exe.c_str(), exe.c_str(), "--crash", point, db_path.c_str(),
                      result_dir.c_str(), id_text.c_str(), static_cast<char *>(nullptr));
                _exit(127); // exec 失败：与"子进程正常退出"区分开
            }
            if (pid < 0) {
                return false;
            }
            int status = 0;
            if (waitpid(pid, &status, 0) < 0) {
                return false;
            }
            return WIFEXITED(status) && WEXITSTATUS(status) == 9;
#endif
        };

        // (a) tmp 后崩：库里没有行，但有一个 .tmp 残留。
        check(run_child("after_temp", 7), "crash/temp: 子进程应以 9 退出");
        {
            StoreError e2;
            auto d = Database::open(db_path, OpenMode::kReadWrite, defaults(), &e2);
            check(d && !find(*d, 7, result_dir, false, &e2).has_value(),
                  "crash/temp: 库中不应有 result 7（事务没提交）");
            std::error_code ec;
            bool has_tmp = false;
            for (fs::recursive_directory_iterator it(tmp.path / "payloads", ec), end;
                 it != end && !ec; it.increment(ec)) {
                const std::string n = it->path().filename().u8string();
                if (n.size() > 4 && n.compare(n.size() - 4, 4, ".tmp") == 0) {
                    has_tmp = true;
                }
            }
            check(has_tmp, "crash/temp: 应留下 .tmp 残骸（这正是要恢复的东西）");
        }

        // (b) rename 后崩：库里没有行，正式载荷已就位 → 孤儿。
        check(run_child("after_rename", 8), "crash/rename: 子进程应以 9 退出");
        check(fs::exists(tmp.path / "payloads" / "8" / "0.dvpy"), "crash/rename: 正式载荷应已就位");

        // (c) INSERT 后崩：行在事务里没提交，重开库后应回滚。
        check(run_child("after_insert", 9), "crash/insert: 子进程应以 9 退出");

        // (d) COMMIT 后崩：行与载荷都该在。
        check(run_child("after_commit", 10), "crash/commit: 子进程应以 9 退出");

        // 恢复一次，检查三类残骸各自的归宿。
        StoreError rec_err;
        auto d = Database::open(db_path, OpenMode::kReadWrite, defaults(), &rec_err);
        check(d != nullptr, "crash: 恢复前应能打开库");
        if (d) {
            const RecoveryReport report = recover(*d, result_dir, &rec_err);
            check(rec_err.ok(), "crash: 恢复应成功");
            check(report.temp_files_removed >= 1, "crash: 应清掉 tmp 残骸");
            check(report.orphan_dirs_moved >= 1, "crash: rename 后崩留下的载荷应被移进 _orphan");

            // commit 点：行与载荷都在，恢复后应判为"齐全"。
            auto committed = find(*d, 10, result_dir, true, &rec_err);
            if (committed) {
                check(committed->outputs.size() == 2, "crash/commit: 输出行完整");
                check(committed->outputs[0].data.size() == 10, "crash/commit: 载荷可读且点数正确");
            } else {
                // 若 7 不存在，说明 commit 点没真正提交——那也要红。
                check(false, "crash/commit: result 10 应在库里（提交点崩了但已提交）");
            }
        }
    }

    // ---- ⑤ erase -----------------------------------------------------------
    {
        check(erase(*db, 1, result_dir).ok(), "erase: 应成功");
        check(!find(*db, 1, result_dir, false, &err).has_value(), "erase: 行应消失");
        std::error_code ec;
        check(!fs::exists(tmp.path / "payloads" / "1"), "erase: 载荷目录应被删掉");
    }

    evidence.set_failures(g_failures);
    evidence.finish();

    std::printf("%s: %d 条断言，%d 条失败\n", g_failures == 0 ? "PASS" : "FAIL", g_assertions,
                g_failures);
    return g_failures == 0 ? 0 : 1;
}
