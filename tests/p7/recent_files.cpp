// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 最近文件表的持久域（跨重启的"今日"明细）。
//
// ## 这条用例的靶子
//
// 2026-11-09 现场：四张统计卡写着"今日发现 1"，而"最近文件"表里只有**本次运行**
// 的那一行——重启一次就空。修法是把 `source_occurrences`（发现即写，含解析失败）
// 与 `files`（解析成功才写）按 `identity_key` 合起来。这条用例锁住三件事：
//   ① 时间窗：昨天的不进今天，零点整的**算**今天（闭区间）；
//   ② 去重：同一文件多次发现只一行，且**已终结**的那次优先（重放成的 pending
//      不能把"已解析"盖回去）；
//   ③ 状态推导：解析失败的文件没有 `files` 行，文件名/大小只能从身份键取回，
//      而"归档"发生在解析之前，所以"解析失败"仍然算已归档。
//
// ## DVA_MUTATION（改哪一行会红）
//
//   * `WHERE discovered_unix_ns >= ?1` 改成 `>` → 零点整那条红；
//   * `ORDER BY (o2.state = 'pending')` 去掉 → "重放后仍显示已解析"那条红；
//   * `split_identity_key()` 不做 → 失败行的文件名/大小断言红。

#include "adapters/sqlite_recent_files.h"

#include "adapters/test_item_context_store.h"
#include "daily_stats.h"

#include "dva/store/Database.h"
#include "dva/store/Migration.h"
#include "dva/store/RunRepository.h"
#include "dva/store/Schema.h"

#include "evidence.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>

namespace fs = std::filesystem;
using namespace dva;

namespace {

dva::test::Evidence evidence(DVA_TEST_ID);

int g_failures = 0;
int g_assertions = 0;

void check(bool condition, const char *what, const std::string &detail = std::string())
{
    evidence.add_assertions(1);
    ++g_assertions;
    if (condition) {
        return;
    }
    ++g_failures;
    if (detail.empty()) {
        std::fprintf(stderr, "FAIL: %s\n", what);
    } else {
        std::fprintf(stderr, "FAIL: %s（%s）\n", what, detail.c_str());
    }
}

struct TempDb
{
    fs::path path;
    TempDb()
    {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path()
                / ("dva_p7_recent_" + std::to_string(static_cast<long long>(stamp)) + ".db");
        std::error_code ec;
        fs::remove(path, ec);
    }
    ~TempDb()
    {
        std::error_code ec;
        fs::remove(path, ec);
    }
};

std::unique_ptr<store::Database> open_migrated(const std::string &path)
{
    store::StoreError err;
    auto db = store::Database::open(path, store::OpenMode::kReadWrite, store::OpenOptions{}, &err);
    if (!db) {
        return nullptr;
    }
    if (store::migrate(*db, store::results_migrations(), &err).to_version
        != store::results_schema_version()) {
        return nullptr;
    }
    return db;
}

application::TestItemContext make_context()
{
    application::TestItemContext ctx;
    ctx.snapshot.test_item_id = "recent_files_item";
    ctx.snapshot.legacy_index = 5;
    ctx.snapshot.name_snapshot = "最近文件用例项目";
    ctx.snapshot.catalog_version = 1;
    ctx.snapshot.config_digest = "fnv1a64:recent";
    ctx.snapshot.created_at_unix_ns = 1'767'000'000'000'000'000;
    return ctx;
}

constexpr std::int64_t kSecondNs = 1000000000LL;
constexpr std::int64_t kDayNs = 24 * 3600 * kSecondNs;
constexpr std::int64_t kNowNs = 1'767'000'000LL * kSecondNs;

} // namespace

int main()
{
    const std::int64_t midnight = app::local_midnight_unix_ns(kNowNs);
    check(midnight > 0 && midnight <= kNowNs, "前置：本地零点可算出", std::to_string(midnight));

    const std::int64_t yesterday = kNowNs - kDayNs;
    TempDb tmp;
    auto db = open_migrated(tmp.path.string());
    check(db != nullptr, "open: 建库并迁移到当前版本");
    if (!db) {
        return 1;
    }

    // 用**生产写路径**造数据（`TestItemContextStore` / `store::ensure_file`）：
    // 直接 INSERT 会撞外键与 CHECK，而且断言的东西正是生产写入的形状。
    app::TestItemContextStore ctx_store(*db);
    std::string seed_err;
    const std::string snapshot_id = ctx_store.persist_snapshot(make_context(), &seed_err);
    check(!snapshot_id.empty(), "seed: 快照写入", seed_err);
    const auto session_row = ctx_store.begin_monitor_session(snapshot_id, "D:/share", &seed_err);
    check(session_row.has_value(), "seed: 监控会话写入", seed_err);

    const auto record = [&](const std::string &key, const std::string &state,
                            std::int64_t discovered_ns) {
        application::OccurrenceDraft draft;
        draft.identity_key = key;
        draft.test_item_snapshot_id = snapshot_id;
        draft.origin = application::SourceOrigin::kMonitor;
        draft.monitor_session_id = session_row;
        draft.discovered_unix_ns = discovered_ns;
        std::string err;
        const auto id = ctx_store.record_occurrence(draft, &err);
        if (!id.has_value()) {
            return false;
        }
        return ctx_store.mark_occurrence(*id, state.c_str(), "", &err);
    };

    // a：解析成功且有 `files` 行（生产里 run 落库时写）。
    const std::string key_a = "v1|/d/a.dxd|1024|111";
    check(record(key_a, "parsed", midnight + 10 * kSecondNs), "seed: a 已解析");
    {
        store::FileRecord file;
        file.identity_key = key_a;
        file.canonical_path = "/d/a.dxd";
        file.display_name = "a.dxd";
        file.size_bytes = 1024;
        file.mtime_unix_ns = 111;
        file.discovered_unix_ns = midnight + 10 * kSecondNs;
        file.test_item_index = 5;
        store::StoreError file_err;
        check(store::ensure_file(*db, file, &file_err).has_value(), "seed: a 的文件版本行",
              file_err.code);
    }

    // b：解析失败，**没有** `files` 行——文件名/大小只能从身份键取回。
    const std::string key_b = "v1|/d/b.dxd|2048|222";
    check(record(key_b, "parse_failed", midnight + 20 * kSecondNs), "seed: b 解析失败");

    // c：先解析成功，之后被重放成 pending——最新一次尝试是 pending，但界面
    // 必须仍显示"已解析"（`pending` 只是"这次还没跑完"，不是新事实）。
    const std::string key_c = "v1|/d/c.dxd|4096|333";
    check(record(key_c, "parsed", midnight + 30 * kSecondNs), "seed: c 已解析");
    check(record(key_c, "pending", midnight + 40 * kSecondNs), "seed: c 之后被重放（pending）");

    // d：昨天的文件（不该进今天）。
    check(record("v1|/d/old.dxd|512|444", "parsed", yesterday + 10 * kSecondNs),
          "seed: 昨天的文件");

    // e：**恰在零点**发现的文件。下界是闭区间（`>=`），它必须算今天——
    // 没有这一行，"零点边界"就只是一句注释（改 `>=` 为 `>` 也不会红）。
    const std::string key_e = "v1|/d/e.dxd|8192|555";
    check(record(key_e, "parsed", midnight), "seed: e 恰在零点发现");

    app::SqliteRecentFiles source(*db);

    // ---- ① 今日窗口 + 去重 + 排序 ----
    std::string error_code;
    const auto rows = source.recent(midnight, 100, &error_code);
    check(error_code.empty(), "① 查询无错误", error_code);
    check(rows.size() == 4, "① 今日 4 个文件（a/b/c/e；昨天的不算，c 的两次只算一个）",
          std::to_string(rows.size()));

    if (rows.size() == 4) {
        // 倒序：c(+40s) → b(+20s) → a(+10s) → e(零点)
        check(rows[0].id == key_c, "① 按最近一次发现时间倒序（c 在前）", rows[0].id);
        check(rows[1].id == key_b, "① 其次 b", rows[1].id);
        check(rows[2].id == key_a, "① 再次 a", rows[2].id);
        check(rows[3].id == key_e, "① 最后是零点整的 e", rows[3].id);

        // ---- ② 状态推导 ----
        check(rows[0].parse_state == application::FileParseState::kParsed,
              "② c 的最近一次是 pending，但仍显示已解析");
        check(rows[0].discovered_at_unix_ns == midnight + 40 * kSecondNs,
              "② c 的发现时间取最近一次（重放也算一次发现）");
        check(rows[0].archive_state == application::FileArchiveState::kArchived,
              "② 解析过 ⇒ 已归档（归档先于解析）");

        check(rows[1].parse_state == application::FileParseState::kFailed, "② b 解析失败");
        check(rows[1].archive_state == application::FileArchiveState::kArchived,
              "② 解析失败也说明归档已完成");
        check(rows[1].display_name == "b.dxd", "② 失败行的文件名从身份键取回",
              rows[1].display_name);
        check(rows[1].path == "/d/b.dxd", "② 失败行的路径从身份键取回", rows[1].path);
        check(rows[1].bytes == 2048, "② 失败行的大小从身份键取回",
              std::to_string(rows[1].bytes));
        check(!rows[1].error_code.empty(), "② 失败行带稳定错误码");

        check(rows[2].display_name == "a.dxd", "② 成功行的文件名来自 files 表",
              rows[2].display_name);
        check(rows[2].bytes == 1024, "② 成功行的大小来自 files 表",
              std::to_string(rows[2].bytes));
        check(rows[2].test_item_index == 5, "② 项目号来自 files 表");
        check(rows[2].test_item_name == "最近文件用例项目",
              "② 项目名来自 test_item_snapshots（不是索引数字）", rows[2].test_item_name);
    }

    // ---- ③ 零点整是闭区间 ----
    {
        std::string code;
        const auto at_midnight = source.recent(midnight, 100, &code);
        bool has_e = false;
        for (const auto &row : at_midnight) {
            has_e = has_e || row.id == key_e;
        }
        check(has_e, "③ 下界是闭区间（零点整发现的文件算今天）");
    }

    // ---- ④ limit 生效 ----
    {
        std::string code;
        const auto two = source.recent(midnight, 2, &code);
        check(two.size() == 2, "④ limit=2 只回 2 行", std::to_string(two.size()));
        const auto none = source.recent(midnight, 0, &code);
        check(none.empty(), "④ limit=0 回空（不是全量）");
    }

    // ---- ⑤ 重开库（模拟重启程序）答案不变 ----
    db.reset();
    db = open_migrated(tmp.path.string());
    check(db != nullptr, "restart: 重开同一个库");
    if (db) {
        app::SqliteRecentFiles again(*db);
        std::string code;
        const auto after = again.recent(midnight, 100, &code);
        check(after.size() == 4, "⑤ 重启后今日仍是 4 个文件（数据在盘上，不在内存里）",
              std::to_string(after.size()));
    }

    if (g_failures == 0) {
        std::printf("\nP7_RECENT_FILES_PASSED (%d assertions)\n", g_assertions);
        return 0;
    }
    std::printf("\nP7_RECENT_FILES_FAILED: %d\n", g_failures);
    return 1;
}
