// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 持久化 id 分配（P7-A1 判据 / T-STORE-030）
//
// ## 这条用例的靶子
//
// 设计 §5.6 的结论是"两处每进程计数器会撞主键"，而修法只有一条：**一条语句同时
// 完成读与占**。所以这里量的不是"能取到号"，而是三件更容易错的事：
//
//   ① 跨重启单调——关库重开，号必须接着走（这是 `MAX+1` 唯一能解决的那半）；
//   ② 并发唯一——两个连接各取 100 个号，200 个号**互不相同**（这是 `MAX+1`
//      解决不了的那半，也是 v1.0 设计的真实缺口）；
//   ③ 失败要能分清——序列名不存在报 `not_found`，只读库报 `readonly`，
//      损坏库报 `corrupt`。三者混成一个"失败"会让排障方向全错。
//
// ## DVA_MUTATION（改哪一行会红）
//
//   * `allocate_id` 改成 `SELECT next_id` + `UPDATE` 两步（中间不做任何保护）→
//     并发唯一性变红（实测会出现重复号）；
//   * `ensure_sequences` 的 `DO NOTHING` 改成 `DO UPDATE SET next_id=1` →
//     "跨重启单调"变红（号回到 1）；
//   * `allocate_id` 在没有行返回时返回 0 而不是 `kNotFound` →
//     "未知序列名"变红（分不清"没这个序列"与"号是 0"）。

#include "dva/store/Database.h"
#include "dva/store/IdSequence.h"

#include "evidence.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <set>
#include <string>
#include <thread>
#include <vector>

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

/// 一个用完就删的临时目录（带 pid，避免并行跑的用例互相踩）。
struct TempDir
{
    fs::path path;
    TempDir()
    {
        // 用时钟而不是 getpid()：`getpid` 在 Windows 上要 <process.h>、POSIX 要 <unistd.h>，
        // 而这个用例两个平台都要编。时钟后缀足以避免并行用例互踩。
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path()
                / ("dva_p7_store_id_" + std::to_string(static_cast<long long>(stamp)));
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
    OpenOptions options;
    return options;
}

} // namespace

int main()
{
    TempDir tmp;
    const std::string db_path = (tmp.path / "dva-results.db").string();

    // ---- 1. 建序列表：幂等 -------------------------------------------------
    {
        StoreError err;
        auto db = Database::open(db_path, OpenMode::kReadWrite, defaults(), &err);
        check(db != nullptr, "open: 新库应能创建");
        if (!db) {
            std::fprintf(stderr, "detail: %s\n", err.detail.c_str());
            return 1;
        }
        check(db->journal_mode() == "wal", "open: 本地盘上 journal_mode 应为 wal");

        check(ensure_sequences(*db).ok(), "ensure_sequences: 首次应成功");
        check(ensure_sequences(*db).ok(), "ensure_sequences: 再次应成功（幂等）");

        auto stmt = db->prepare("SELECT COUNT(*) FROM id_sequences", &err);
        check(stmt != nullptr, "prepare: 应能查序列表");
        if (stmt) {
            StoreError step_err;
            check(stmt->step(&step_err), "step: COUNT 应有一行");
            check(stmt->column_int64(0) == 2, "ensure_sequences: 应恰好两条（run/result）");
        }
    }

    // ---- 2. 顺序分配 + 未知序列名 ------------------------------------------
    {
        StoreError err;
        auto db = Database::open(db_path, OpenMode::kReadWrite, defaults(), &err);
        check(db != nullptr, "open: 重开应成功");
        if (!db) {
            return 1;
        }

        check(allocate_id(*db, kSeqRun, &err) == 1, "allocate: 首个号应为 1");
        check(allocate_id(*db, kSeqRun, &err) == 2, "allocate: 第二个号应为 2");
        check(allocate_id(*db, kSeqResult, &err) == 1, "allocate: result 序列独立计数");

        err.clear();
        const auto bad = allocate_id(*db, "no_such_sequence", &err);
        check(bad == 0, "allocate: 未知序列应返回 0");
        check(err.code == code::kNotFound, "allocate: 未知序列应报 not_found（不是 ok）");
    }

    // ---- 3. 跨重启单调 -----------------------------------------------------
    {
        StoreError err;
        auto db = Database::open(db_path, OpenMode::kReadWrite, defaults(), &err);
        check(db != nullptr, "open: 第三次打开应成功");
        if (!db) {
            return 1;
        }
        // 关键：`ensure_sequences` 在启动时会被再跑一次，它**不能**把号重置。
        check(ensure_sequences(*db).ok(), "ensure_sequences: 第三次应成功");
        check(allocate_id(*db, kSeqRun, &err) == 3,
              "allocate: 重开并重跑 ensure_sequences 后应接着给 3（不是回到 1）");
    }

    // ---- 4. 两连接并发各取 100 个号 ----------------------------------------
    {
        StoreError err_a;
        StoreError err_b;
        auto a = Database::open(db_path, OpenMode::kReadWrite, defaults(), &err_a);
        auto b = Database::open(db_path, OpenMode::kReadWrite, defaults(), &err_b);
        check(a != nullptr && b != nullptr, "open: 两个连接应能同时打开同一库");
        if (!a || !b) {
            return 1;
        }

        std::vector<std::uint64_t> got_a;
        std::vector<std::uint64_t> got_b;
        got_a.reserve(100);
        got_b.reserve(100);

        std::thread ta([&] {
            for (int i = 0; i < 100; ++i) {
                StoreError err;
                got_a.push_back(allocate_id(*a, kSeqRun, &err));
            }
        });
        std::thread tb([&] {
            for (int i = 0; i < 100; ++i) {
                StoreError err;
                got_b.push_back(allocate_id(*b, kSeqRun, &err));
            }
        });
        ta.join();
        tb.join();

        check(got_a.size() == 100 && got_b.size() == 100, "concurrent: 两边都应取满 100 个");

        std::set<std::uint64_t> all(got_a.begin(), got_a.end());
        all.insert(got_b.begin(), got_b.end());
        check(all.size() == 200, "concurrent: 200 个号必须互不相同（这是本用例的核心判据）");
        check(*all.begin() == 4, "concurrent: 号段应从 4 接上（前面已消耗 1..3）");
        check(*all.rbegin() == 203, "concurrent: 号段应连续到 203（不跳号也不重号）");
    }

    // ---- 5. 只读打开：分配必须报 readonly ----------------------------------
    {
        StoreError err;
        auto db = Database::open(db_path, OpenMode::kReadOnly, defaults(), &err);
        check(db != nullptr, "open: 只读应能打开");
        if (db) {
            StoreError alloc_err;
            const auto value = allocate_id(*db, kSeqRun, &alloc_err);
            check(value == 0, "readonly: 分配应失败并返回 0");
            check(alloc_err.code == code::kReadonly,
                  "readonly: 应报 readonly（不是 misuse/io——三者处置不同）");
        }
    }

    // ---- 6. 损坏库 ---------------------------------------------------------
    {
        const fs::path corrupt_path = tmp.path / "corrupt.db";
        {
            std::FILE *f = std::fopen(corrupt_path.string().c_str(), "wb");
            check(f != nullptr, "corrupt: 应能造一个垃圾文件");
            if (f) {
                const char junk[64] = "this is definitely not a sqlite database file";
                std::fwrite(junk, 1, sizeof(junk), f);
                std::fclose(f);
            }
        }
        StoreError err;
        auto db = Database::open(corrupt_path.string(), OpenMode::kReadWrite, defaults(), &err);
        // SQLite 是惰性的：open 可能成功，错误在第一次真正读库时出现。
        // 两种结果都接受，但**必须**有一次明确报 corrupt。
        bool saw_corrupt = (db == nullptr && err.code == code::kCorrupt);
        if (db) {
            const StoreError exec_err = db->exec("SELECT COUNT(*) FROM sqlite_master");
            saw_corrupt = exec_err.code == code::kCorrupt;
        }
        check(saw_corrupt, "corrupt: 垃圾库必须报 corrupt（不许静默当成空库）");
    }

    // ---- 7. UTF-8 路径（中文目录）------------------------------------------
    {
        // **必须走 u8path/u8string**：Windows 上 `fs::path` 从窄串构造时按 ACP 解释，
        // 直接写 `fs::path("中文目录")` 得到的是乱码目录名——测试照样"通过"，
        // 但它验的不是 UTF-8 路径（DEV-025 的同一类错误）。
        const fs::path zh_dir = tmp.path / fs::u8path("中文目录");
        std::error_code ec;
        fs::create_directories(zh_dir, ec);
        const fs::path zh_file = zh_dir / fs::u8path("结果库.db");
        const std::string zh_db = zh_file.u8string();

        StoreError err;
        auto db = Database::open(zh_db, OpenMode::kReadWrite, defaults(), &err);
        check(db != nullptr, "utf8: 中文目录 + 中文文件名应能打开");
        if (db) {
            check(ensure_sequences(*db).ok(), "utf8: 中文路径上建表应成功");
            check(allocate_id(*db, kSeqRun, &err) == 1, "utf8: 中文路径上分配应成功");
        }
        check(fs::exists(zh_file), "utf8: 文件应真的落在中文目录里（不是别处）");
    }

    evidence.set_failures(g_failures);
    evidence.finish();

    std::printf("%s: %d 条断言，%d 条失败\n", g_failures == 0 ? "PASS" : "FAIL", g_assertions,
                g_failures);
    return g_failures == 0 ? 0 : 1;
}
