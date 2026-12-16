// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 统计卡"今日"的持久域（2026-11-06 现场事故第 4 步的回归靶子）
//
// ## 事故原样
//
//   重启程序后，源数据页四张卡全 **0**，而当天明明已经分析过文件。
//   原因是四张卡读的是进程内计数器（`pushed` / `parsed_` / `abandoned`），
//   重启即归零，而"今日"这两个字承诺的是跨进程的事实。
//
// ## 这条用例锁死的判据
//
//   ① 今日发现的**文件数**按 `identity_key` 去重：同一文件在两次会话里各被发现
//      一次（重试/重放），"发现"仍然只算 1；
//   ② 解析完成 / 需要关注**也按文件数**（2026-11-09 改）：同一个文件被解析两次
//      只算 1。原口径是"事件行数"，现场造出了"今日发现 7 / 解析完成 15"——
//      一张卡问"今天完成了几个文件"，答"发生了多少次解析"就是错的口径；
//   ③ 昨天的记录不进今天（时间窗是 `>= 今天零点`，不是"全部"）；
//   ④ **重开库**（模拟重启）之后答案不变——数据在盘上，不在内存里；
//   ⑤ 没有库 / 查不到时返回 `kUnavailable`，**不是** 0（0 是"今天确实没有"）。
//
// ## DVA_MUTATION（改哪一行会红）
//
//   * `COUNT(DISTINCT identity_key)` 改成 `COUNT(*)` → ①（discovered）与
//     ②（parsed，A 出现两次）都红；
//   * 时间窗下界写死成 0（不过滤） → ③ 红；
//   * `today()` 自己调 `time()`（忽略入参） → ④ 红（重开库后仍按真实时钟算，
//     用例传的是固定时刻，答案会漂）；
//   * `attention` 漏掉 `rejected` → ② 红（`file_e` 只有 rejected 一种结局，
//     漏掉它就从 2 掉到 1）。

#include "adapters/sqlite_daily_stats.h"
#include "adapters/test_item_context_store.h"

#include "dva/application/Feature.h"
#include "dva/application/ports/TestItemContextSink.h"
#include "dva/store/Database.h"
#include "dva/store/Migration.h"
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

void check(bool ok, const char *what, const std::string &detail = std::string())
{
    evidence.add_assertions(1);
    ++g_assertions;
    if (!ok) {
        std::printf("[FAIL] %s%s%s\n", what, detail.empty() ? "" : " —— ", detail.c_str());
        ++g_failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

void check_u64(std::uint64_t actual, std::uint64_t expected, const char *what)
{
    check(actual == expected, what,
          "实际 " + std::to_string(actual) + "，期望 " + std::to_string(expected));
}

constexpr std::int64_t kSecondNs = 1000000000LL;
// `24 * 3600` 全在 int 里算完再隐式加宽到 int64——数值上没错（86400 装得下），
// 但 clang-tidy 的 `bugprone-implicit-widening-of-multiplication-result` 会拦
// （`-warnings-as-errors`）。写成 LL 让乘法一开始就在 int64 里做。
constexpr std::int64_t kDayNs = 24LL * 3600LL * kSecondNs;

/// 固定的"今天"：2026-11-06 12:00 本地时间（用 `local_midnight_unix_ns` 折出零点，
/// 用例不自己推时区）。取整到小时，避免 DST 边界把断言弄成"偶尔红"。
constexpr std::int64_t kNowNs = 1793950800LL * kSecondNs;

struct TempDb
{
    fs::path dir;
    std::string path;

    TempDb()
    {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        dir = fs::temp_directory_path()
                / ("dva_p7_daily_" + std::to_string(static_cast<long long>(stamp)));
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
        path = (dir / "dva-results.db").string();
    }
    ~TempDb()
    {
        std::error_code ec;
        fs::remove_all(dir, ec);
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

/// 快照 + 会话行（`source_occurrences` 的两个外键，外键约束默认是开的）。
application::TestItemContext make_context()
{
    application::TestItemContext ctx;
    ctx.snapshot.test_item_id = "daily_stats_item";
    ctx.snapshot.legacy_index = 3;
    ctx.snapshot.name_snapshot = "统计卡用例";
    ctx.snapshot.catalog_version = 1;
    ctx.snapshot.config_digest = "fnv1a64:daily";
    ctx.snapshot.created_at_unix_ns = 1'767'000'000'000'000'000;
    return ctx;
}

} // namespace

int main()
{
    const std::int64_t midnight = app::local_midnight_unix_ns(kNowNs);
    check(midnight > 0 && midnight <= kNowNs, "前置：本地零点可算出", std::to_string(midnight));
    check((kNowNs - midnight) < kDayNs, "前置：零点落在当天之内（时区口径正确）");

    const std::int64_t yesterday = kNowNs - kDayNs;
    TempDb tmp;
    auto db = open_migrated(tmp.path);
    check(db != nullptr, "open: 建库并迁移到当前版本");
    if (!db) {
        return 1;
    }

    // 用**生产写路径**造数据（`TestItemContextStore`），不手写 INSERT：
    // 表上有两个外键，直接插会撞约束；而且聚合查询要断言的东西正是生产写入
    // 的形状（`record_occurrence` → `mark_occurrence(state)`）。
    app::TestItemContextStore ctx_store(*db);
    std::string seed_err;
    const std::string snapshot_id = ctx_store.persist_snapshot(make_context(), &seed_err);
    const std::string snapshot_note = std::string("seed: 快照写入（") + seed_err + "）";
    check(!snapshot_id.empty(), snapshot_note.c_str());
    const auto session_row = ctx_store.begin_monitor_session(snapshot_id, "D:/share", &seed_err);
    const std::string session_note = std::string("seed: 监控会话写入（") + seed_err + "）";
    check(session_row.has_value(), session_note.c_str());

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

    // 今天的几条 + 昨天的两条。`same_file_a` 出现两次（两次会话都发现它）。
    // `file_d` 落在零点整：下界是**闭区间**（`>=`），它必须算进今天。
    // `file_c` 有两种结局（失败后又重试被拒），`file_e` 只有 rejected——
    // 后者是"attention 漏掉 rejected"这条变异的唯一探针。
    check(record("same_file_a", "parsed", midnight + 10 * kSecondNs),
          "seed: 文件 A 第一次发现（已解析）");
    check(record("same_file_a", "parsed", midnight + 20 * kSecondNs),
          "seed: 文件 A 第二次发现（重试后解析成功）");
    check(record("file_b", "parsed", midnight + 30 * kSecondNs), "seed: 文件 B 已解析");
    check(record("file_c", "parse_failed", midnight + 40 * kSecondNs), "seed: 文件 C 解析失败");
    check(record("file_c", "rejected", midnight + 50 * kSecondNs),
          "seed: 文件 C 被拒（同一文件的另一种结局）");
    check(record("file_e", "rejected", midnight + 60 * kSecondNs),
          "seed: 文件 E 只有被拒一种结局");
    check(record("file_d", "parsed", midnight), "seed: 文件 D 恰在零点（边界必须算今天）");
    check(record("old_file", "parsed", yesterday + 10 * kSecondNs),
          "seed: 昨天的文件（不该进今天）");

    {
        app::SqliteDailyStats stats(*db);
        const app::DailyStats today = stats.today(midnight);

        check(today.scope == app::DailyStats::Scope::kToday, "①②③ 有库时 scope 是 kToday");
        // 去重后：A、B、C、D、E = 5（A 出现两次只算一个）。
        check_u64(today.discovered, 5, "① 今日发现 = 5 个文件（A 的两次只算一个）");
        // 按**文件**去重：A（两次）+ B + D = 3 个文件。数事件行会得到 4。
        check_u64(today.parsed, 3, "② 今日解析完成 = 3 个文件（A 解析两次只算一个）");
        // 关注：C（失败）+ C（被拒）+ E（被拒）→ 去重后 {C,E} = 2。
        check_u64(today.attention, 2, "② 需要关注 = 2 个文件（C 的两种结局只算一次）");
        // 两张卡必须能互相对照（2026-11-09 现场就是这里崩的：7 / 15）。
        check(today.parsed <= today.discovered,
              "② 解析完成 ≤ 今日发现（同一口径，两卡可互相对照）",
              std::to_string(today.parsed) + " / " + std::to_string(today.discovered));
        check(!today.scope_note.empty(), "脚注说明了统计范围（今日/本地时区）");
    }

    // ---- ④ 重启：关库、重开、再问一次 ----
    db.reset();
    db = open_migrated(tmp.path);
    check(db != nullptr, "restart: 重开同一个库（模拟重启程序）");
    if (db) {
        app::SqliteDailyStats stats(*db);
        const app::DailyStats after = stats.today(midnight);
        check_u64(after.discovered, 5, "④ 重启后今日发现仍是 5（数据在盘上，不在内存里）");
        check_u64(after.parsed, 3, "④ 重启后今日解析仍是 3");
        check_u64(after.attention, 2, "④ 重启后关注数仍是 2");
    }

    // ---- ③ 换一天：明天问"今日"就是 0（不是永远增长的累计）----
    if (db) {
        app::SqliteDailyStats stats(*db);
        const app::DailyStats tomorrow = stats.today(midnight + kDayNs);
        check_u64(tomorrow.discovered, 0, "③ 明天问今日 = 0（窗口是自然日，不是累计）");
        check_u64(tomorrow.parsed, 0, "③ 明天问今日：解析 0");
    }

    // ---- ⑤ 没有来源 = 不可用，不是 0 ----
    {
        const app::DailyStats none;
        check(none.scope == app::DailyStats::Scope::kUnavailable,
              "⑤ 未注入来源时 scope 是 kUnavailable（页面显示 —，不是 0）");
        check(none.discovered == 0, "⑤ 不可用时的数字不作数（页面不显示它）");
    }

    if (g_failures == 0) {
        std::printf("\nP7_DAILY_STATS_PASSED（%d 条断言）\n", g_assertions);
        evidence.set_failures(0);
        evidence.finish();
        return 0;
    }
    std::printf("\nP7_DAILY_STATS_FAILED（%d 条断言，%d 条失败）\n", g_assertions, g_failures);
    evidence.set_failures(g_failures);
    evidence.finish();
    return 1;
}
