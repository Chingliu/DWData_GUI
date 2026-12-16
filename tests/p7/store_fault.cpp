// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 四类故障（P7-A2 判据 / 设计 §8.3）
//
// ## 为什么这四条要一起测
//
// 它们对用户的处置**完全不同**，而错误信息很容易被写成同一句"保存失败"：
//
//   * 只读 → 换目录 / 改权限（配置问题）
//   * 满盘 → 清空间（容量问题）
//   * 占用 → 关掉另一个实例 / 等一会儿（并发问题）
//   * 损坏 → 备份重建（数据问题，唯一会丢数据的）
//
// 混成一个 `failed`，现场排障就只能猜。所以这里断言的是**错误码**，不是"失败了"。
//
// ## DVA_MUTATION（改哪一行会红）
//
//   * `map_rc` 里把 `SQLITE_FULL` 也映射成 `kIo` → "满盘"变红；
//   * `map_rc` 里把 `SQLITE_BUSY` 合并进 `kIo` → "占用"变红；
//   * `busy_timeout` 设成 0 → "占用"用例会拿到 `kBusy` 而不是等满 5 秒（本用例
//     故意用短超时，所以那条断言看的是**码**不是耗时）。

#include "dva/store/Database.h"
#include "dva/store/Migration.h"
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
                / ("dva_p7_fault_" + std::to_string(static_cast<long long>(stamp)));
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

} // namespace

int main()
{
    TempDir tmp;

    // ---- 只读 --------------------------------------------------------------
    {
        const std::string path = (tmp.path / "ro.db").string();
        StoreError err;
        auto rw = Database::open(path, OpenMode::kReadWrite, defaults(), &err);
        check(rw != nullptr, "readonly: 先建库");
        if (rw) {
            check(migrate(*rw, results_migrations(), &err).to_version == results_schema_version(),
                  "readonly: 迁移");
        }

        auto ro = Database::open(path, OpenMode::kReadOnly, defaults(), &err);
        check(ro != nullptr, "readonly: 应能只读打开");
        if (ro) {
            const StoreError write = ro->exec("INSERT INTO seen(identity_key, seen_unix_ns)"
                                              " VALUES('x', 1)");
            check(write.code == code::kReadonly,
                  "readonly: 写操作必须报 readonly（不是 io/misuse）");
        }
    }

    // ---- 满盘 --------------------------------------------------------------
    {
        const std::string path = (tmp.path / "full.db").string();
        StoreError err;
        auto db = Database::open(path, OpenMode::kReadWrite, defaults(), &err);
        check(db != nullptr, "full: 建库");
        if (db) {
            migrate(*db, results_migrations(), &err);
            // 把库的最大页数压到很小，然后写一条大记录把它撑满。
            check(db->exec("PRAGMA max_page_count = 32").ok(), "full: 设置页数上限");

            bool saw_full = false;
            for (int i = 0; i < 200 && !saw_full; ++i) {
                const std::string sql = "INSERT INTO seen(identity_key, seen_unix_ns) VALUES('"
                        + std::string(200, 'k') + std::to_string(i) + "', 1)";
                const StoreError ins = db->exec(sql);
                if (!ins.ok()) {
                    saw_full = ins.code == code::kFull;
                }
            }
            check(saw_full, "full: 撑满后必须报 full（不是 io）");
        }
    }

    // ---- 占用 --------------------------------------------------------------
    {
        const std::string path = (tmp.path / "busy.db").string();
        StoreError err;
        auto a = Database::open(path, OpenMode::kReadWrite, defaults(), &err);
        check(a != nullptr, "busy: 连接 A");
        if (a) {
            migrate(*a, results_migrations(), &err);
            check(a->exec("BEGIN IMMEDIATE").ok(), "busy: A 拿到写锁");

            OpenOptions quick;
            quick.busy_timeout_ms = 120; // 别让用例等满 5 秒
            auto b = Database::open(path, OpenMode::kReadWrite, quick, &err);
            check(b != nullptr, "busy: 连接 B 应能打开");
            if (b) {
                const StoreError ins =
                        b->exec("INSERT INTO seen(identity_key, seen_unix_ns) VALUES('b', 1)");
                check(ins.code == code::kBusy, "busy: 应报 busy（不是 io，也不是立刻成功）");
            }
            a->exec("ROLLBACK");
        }
    }

    // ---- 损坏 --------------------------------------------------------------
    {
        const fs::path path = tmp.path / "corrupt.db";
        std::FILE *f = std::fopen(path.string().c_str(), "wb");
        if (f != nullptr) {
            const char junk[80] = "not a database, not even close, just some bytes to confuse it";
            std::fwrite(junk, 1, sizeof(junk), f);
            std::fclose(f);
        }
        StoreError err;
        auto db = Database::open(path.string(), OpenMode::kReadWrite, defaults(), &err);
        bool saw_corrupt = (!db && err.code == code::kCorrupt);
        if (db) {
            saw_corrupt = db->exec("SELECT COUNT(*) FROM sqlite_master").code == code::kCorrupt;
        }
        check(saw_corrupt, "corrupt: 垃圾文件必须报 corrupt（不许当成空库）");
    }

    evidence.set_failures(g_failures);
    evidence.finish();

    std::printf("%s: %d 条断言，%d 条失败\n", g_failures == 0 ? "PASS" : "FAIL", g_assertions,
                g_failures);
    return g_failures == 0 ? 0 : 1;
}
