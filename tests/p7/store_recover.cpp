// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 启动恢复三态（P7-A1 判据 / T-STORE-032）
//
// ## 这条用例的靶子
//
// 设计 §5.9 的三类残骸，每一类的"正确处理"都不是显然的：
//
//   ① `.tmp` 残留 → **删**（它永远不该跨进程存活）；
//   ② 孤儿载荷目录（库里有没这行）→ **移**到 `_orphan/<ts>/`，不是删
//      （清理动作本身可能是 bug，直接删没有回头路）；
//   ③ 库里有行、载荷没了 → **只标记** `payload_state=2`，不删行
//      （"这条结果还在，图没了"和"这条结果没了"对用户是两件事）。
//
// 还要证明两件容易写错的事：
//   * `payload_rel` 是相对**结果目录**的（含 `payloads/` 前缀），拼错就"全部缺失"；
//   * 恢复**可重入**：连跑两次，第二次不该再移一次、也不该把已标记的又算一遍。
//
// ## 第四条：`payload_rel` 为空 ≠ 载荷缺失（2026-11-02 补）
//
// 0 元素的输出（文本/诊断类）**本来就不写载荷文件**，`ResultRepository` 的约定是
// `payload_rel` 留空。旧实现把空 rel 当缺失，于是任何带文本输出的结果（`spectrum.bode`
// 的第 4 路）每次启动都被标成 `payload_state=2`——页面显示"无法绘图"，而载荷一个不少。
// 这个缺口在 `recover()` 从没被产品调用过的时候不可见（A2.5 的接线缺口），
// 接上之后第一次跑真数据就照出来了。
//
// ## DVA_MUTATION（改哪一行会红）
//
//   * 孤儿目录改成 `fs::remove_all` → "原目录应消失且文件在 _orphan 里" 仍过，
//     但"恢复不该销毁数据"这条断言（检查 `_orphan` 下文件存在）会红；
//   * 缺载荷时改成删除 `results` 行 → "行必须还在" 变红；
//   * `result_dir / rel` 改成 `root / rel`（拼两次前缀）→ 三条状态断言全红；
//   * 把空 `rel` 那一支改回 `missing = true` → "一路有载荷 + 一路空 rel → 0" 变红。

#include "dva/store/Database.h"
#include "dva/store/Migration.h"
#include "dva/store/Recovery.h"
#include "dva/store/Schema.h"

#include "evidence.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>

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
                / ("dva_p7_recover_" + std::to_string(static_cast<long long>(stamp)));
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

void write_file(const fs::path &p, const char *text)
{
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::FILE *f = std::fopen(p.string().c_str(), "wb");
    if (f != nullptr) {
        std::fwrite(text, 1, std::char_traits<char>::length(text), f);
        std::fclose(f);
    }
}

int payload_state(Database &db, std::int64_t id)
{
    StoreError err;
    auto stmt = db.prepare("SELECT payload_state FROM results WHERE result_id = ?", &err);
    if (!stmt) {
        return -1;
    }
    stmt->bind_int64(1, id);
    StoreError step_err;
    if (!stmt->step(&step_err)) {
        return -1;
    }
    return static_cast<int>(stmt->column_int64(0));
}

bool row_exists(Database &db, std::int64_t id)
{
    StoreError err;
    auto stmt = db.prepare("SELECT 1 FROM results WHERE result_id = ?", &err);
    if (!stmt) {
        return false;
    }
    stmt->bind_int64(1, id);
    StoreError step_err;
    return stmt->step(&step_err);
}

} // namespace

int main()
{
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

    // 四条结果：1 有载荷、2 载荷缺失、3 没有输出（文本输出类算子的形态）、
    // 4 **有输出行但其中一路 `payload_rel` 为空**（`spectrum.bode` 的第 4 路诊断文本
    // 就是这个形态）。第 4 条是 2026-11-02 用真数据跑出来的缺口：它曾被判成"载荷缺失"。
    const char *insert_result =
            "INSERT INTO results(result_id, run_id, file_pk, channel_id, op_id, quality,"
            " terminal_state, persistence, finished_unix_ms)"
            " VALUES(?, NULL, NULL, 0, 'feature.analysis', 0, 4, 2, 1000)";
    for (int id = 1; id <= 4; ++id) {
        auto stmt = db->prepare(insert_result, &err);
        check(stmt != nullptr, "setup: 插入结果");
        if (stmt) {
            stmt->bind_int64(1, id);
            StoreError step_err;
            stmt->step(&step_err);
            check(step_err.ok(), "setup: 插入结果应成功");
        }
    }

    // `output_index` 是主键的一部分（`PRIMARY KEY (result_id, output_index)`）——
    // 同一结果的两路输出必须给不同下标，否则第二行会被唯一约束**静默拒掉**，
    // 于是"空 rel 那一路"根本不存在，用例看起来照样绿（本文件第一版就是这样）。
    const char *insert_output =
            "INSERT INTO result_outputs(result_id, output_index, output_id, payload_rel)"
            " VALUES(?, ?, 'feature', ?)";
    const auto add_output = [&db, insert_output](std::int64_t result_id, int index,
                                                 const char *rel) {
        StoreError e;
        auto stmt = db->prepare(insert_output, &e);
        if (!stmt) {
            check(false, "setup: 准备插入 result_outputs");
            return;
        }
        stmt->bind_int64(1, result_id);
        stmt->bind_int64(2, index);
        stmt->bind_text(3, rel);
        StoreError step_err;
        stmt->step(&step_err);
        check(step_err.ok(), "setup: 插入 result_outputs 应成功");
    };
    add_output(1, 0, "payloads/1/0.dvpy");
    add_output(2, 0, "payloads/2/0.dvpy"); // 文件故意不建
    // 结果 4：两路输出，第一路有载荷、第二路 `payload_rel` 为空（0 元素输出）。
    add_output(4, 0, "payloads/4/0.dvpy");
    add_output(4, 1, "");

    // 造三类残骸。
    write_file(tmp.path / "payloads" / "1" / "0.dvpy", "PAYLOAD-ONE");
    write_file(tmp.path / "payloads" / "1" / "0.dvpy.tmp", "HALF-WRITTEN");
    write_file(tmp.path / "payloads" / "9" / "0.dvpy", "ORPHAN"); // 库里没有 result 9
    write_file(tmp.path / "payloads" / "4" / "0.dvpy", "PAYLOAD-FOUR"); // 结果 4 的实载荷

    // ---- 第一次恢复 --------------------------------------------------------
    err.clear();
    const RecoveryReport first = recover(*db, result_dir, &err);
    check(err.ok(), "recover: 首次应成功");

    check(first.temp_files_removed == 1, "recover: 应删掉 1 个 .tmp");
    check(!fs::exists(tmp.path / "payloads" / "1" / "0.dvpy.tmp"), "recover: .tmp 应真的消失");

    check(first.orphan_dirs_moved == 1, "recover: 应移走 1 个孤儿目录");
    check(!fs::exists(tmp.path / "payloads" / "9"), "recover: 孤儿目录应离开原位");
    check(!first.orphan_root.empty(), "recover: 应报告 _orphan 位置");
    if (!first.orphan_root.empty()) {
        // 关键：数据**还在**，只是换了地方。删掉的话这条断言会红。
        check(fs::exists(fs::u8path(first.orphan_root) / "9" / "0.dvpy"),
              "recover: 孤儿数据必须保留在 _orphan 下（不是删除）");
    }

    check(first.payloads_missing == 1, "recover: 应有 1 条载荷缺失");
    check(first.payloads_present == 2, "recover: 应有 2 条载荷齐全（含「一路空 rel」那条）");

    check(payload_state(*db, 1) == 0, "state: 载荷齐全 → 0");
    check(payload_state(*db, 2) == 2, "state: 文件缺失 → 2");
    check(payload_state(*db, 3) == 1, "state: 没有输出 → 1（合法，不是缺失）");
    // **这一条是 2026-11-02 补的**：有输出行、但其中一路 `payload_rel` 为空
    // （0 元素输出，`spectrum.bode` 的第 4 路诊断文本就是这样）。它不是缺失。
    // 旧实现把空 rel 当缺失 → 每条带文本输出的结果每次启动都被标成"无法绘图"。
    check(payload_state(*db, 4) == 0, "state: 一路有载荷 + 一路空 rel → 0（空 rel 不是缺失）");
    check(row_exists(*db, 2), "state: 缺载荷的行必须还在（只标记，不删行）");

    // ---- 第二次恢复：可重入 ------------------------------------------------
    err.clear();
    const RecoveryReport second = recover(*db, result_dir, &err);
    check(err.ok(), "recover: 第二次应成功");
    check(second.temp_files_removed == 0, "recover: 第二次不该再删 .tmp");
    check(second.orphan_dirs_moved == 0, "recover: 第二次不该再移孤儿（_orphan 不能被当成孤儿）");
    check(second.payloads_missing == 1, "recover: 缺载荷的事实不因重跑而改变");
    check(payload_state(*db, 1) == 0 && payload_state(*db, 2) == 2,
          "recover: 重跑后状态应稳定（幂等）");

    // ---- 健康检查：clean_shutdown + quick_check（P7-A5 / T-STORE-042）------
    //
    // 语义：`recover()` 每次启动把 `clean_shutdown` 写 `'0'`（"使用中"），装配层
    // 正常退出时写 `'1'`。进程被 kill → 析构不跑 → 留在 `'0'` → 下次开机跑 quick_check。
    {
        err.clear();
        check(db->exec("INSERT INTO schema_meta(key, value) VALUES('clean_shutdown','0')"
                       " ON CONFLICT(key) DO UPDATE SET value = excluded.value")
                      .ok(),
              "health: 模拟「上次被 kill」（clean_shutdown='0'）");
        const RecoveryReport r = recover(*db, result_dir, &err);
        check(err.ok(), "health: recover 应成功");
        check(r.unclean_shutdown, "health: 认出上次没有正常退出");
        check(r.quick_check_ran, "health: 跑了一次 quick_check");
        check(r.quick_check_ok, "health: 健康库的自检通过");

        check(mark_clean_shutdown(*db).ok(), "health: 标记正常退出");
        const RecoveryReport r2 = recover(*db, result_dir, &err);
        check(!r2.unclean_shutdown, "health: 干净退出后不再误报");
        // 这一条是"别让每次开机都付这笔钱"：大库的 quick_check 是秒级的。
        check(!r2.quick_check_ran, "health: 干净时**不跑** quick_check");
    }

    // ---- 没有 payloads 目录时不报错 ---------------------------------------
    {
        TempDir empty;
        const std::string empty_db = (empty.path / "e.db").string();
        StoreError e2;
        auto db2 = Database::open(empty_db, OpenMode::kReadWrite, defaults(), &e2);
        if (db2) {
            migrate(*db2, results_migrations(), &e2);
            e2.clear();
            const RecoveryReport r = recover(*db2, empty.path.u8string(), &e2);
            check(e2.ok() && !r.changed(), "recover: 没有 payloads 目录时应是空报告，不是错误");
        }
    }

    evidence.set_failures(g_failures);
    evidence.finish();

    std::printf("%s: %d 条断言，%d 条失败\n", g_failures == 0 ? "PASS" : "FAIL", g_assertions,
                g_failures);
    return g_failures == 0 ? 0 : 1;
}
