// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `TestItemContextStore`（`ITestItemContextSink` 的 SQLite 实现）的直接测试。
//
// ## 为什么必须有这条用例
//
// 设计 §11 I2 的验收里有一条："负向测试证明错误外键/项目不一致/重复
// Occurrence/来源外键二选一被违反时不会假成功"。此前只有 `p7.store_migrate`
// 验"四张表存在"，适配器本身的写入路径零覆盖——CHECK 约束有没有真的兜底、
// 端口侧预检有没有拦住非法 draft、UPDATE 打不中会不会假成功，全都测不出来。
//
// ## DVA_MUTATION（改哪一行会红）
//
//   * 删掉 `record_occurrence` 的端口侧 origin 预检 → ③ 的负向例改由
//     SQLite CHECK 兜底，错误码变成 `constraint`（"来源外键必须可读"的红）；
//   * 删掉 DDL 的 CHECK（两处之一）→ 端口预检放行的"两者皆空/皆有"会写进去 → ③ 红；
//   * 删掉 `persist_snapshot` 的 `ON CONFLICT DO NOTHING` → ① 幂等例变两行 → 红；
//   * 删掉 attach/mark/end 的存在性预检 → ⑥ 的"打不中"负向例假成功 → 红；
//   * 快照主键不用 `<id>@<digest>` → ① 的主键断言红。

#include "adapters/test_item_context_store.h"

#include "dva/application/Feature.h"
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
using dva::app::TestItemContextStore;
using dva::application::OccurrenceDraft;
using dva::application::SourceOrigin;
using dva::application::TestItemContext;
using dva::application::TestItemSnapshot;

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
                / ("dva_p7_ctx_" + std::to_string(static_cast<long long>(stamp)));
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

TestItemContext make_context(const std::string &id, const std::string &digest)
{
    TestItemContext ctx;
    ctx.snapshot.test_item_id = id;
    ctx.snapshot.legacy_index = 3;
    ctx.snapshot.name_snapshot = "中尾减速器疲劳试验";
    ctx.snapshot.catalog_version = 1;
    ctx.snapshot.visible_feature_ids = { dva::application::FeatureId{ 0 },
                                         dva::application::FeatureId{ 1 } };
    ctx.snapshot.config_digest = digest;
    ctx.snapshot.created_at_unix_ns = 1'767'000'000'000'000'000;
    return ctx;
}

/// 造一条 files + runs 行（`runs.file_pk` 有 NOT NULL 外键），返回 run_id。
std::int64_t make_file_and_run(Database &db, const std::string &identity_key)
{
    StoreError err;
    {
        auto stmt = db.prepare("INSERT INTO files(identity_key, canonical_path, display_name,"
                               " size_bytes, mtime_unix_ns, discovered_unix_ns)"
                               " VALUES(?,?,?,?,?,?)",
                               &err);
        stmt->bind_text(1, identity_key);
        stmt->bind_text(2, identity_key);
        stmt->bind_text(3, "文件.bin");
        stmt->bind_int64(4, 109ULL * 1024 * 1024);
        stmt->bind_int64(5, 1'767'000'000'000'000'000);
        stmt->bind_int64(6, 1'767'000'000'000'000'000);
        (void)stmt->step(&err);
        if (!err.ok()) {
            std::fprintf(stderr, "setup: files 插入失败：%s（%s）\n", err.code.c_str(),
                         err.detail.c_str());
            std::abort();
        }
    }
    const std::int64_t file_pk = db.last_insert_rowid();
    {
        auto stmt = db.prepare("INSERT INTO runs(file_pk, test_item_index, source_path,"
                               " created_unix_ms) VALUES(?,?,?,?)",
                               &err);
        stmt->bind_int64(1, file_pk);
        stmt->bind_int64(2, -1);
        stmt->bind_text(3, identity_key);
        stmt->bind_int64(4, 1'767'000'000);
        (void)stmt->step(&err);
        if (!err.ok()) {
            std::fprintf(stderr, "setup: runs 插入失败：%s（%s）\n", err.code.c_str(),
                         err.detail.c_str());
            std::abort();
        }
    }
    return db.last_insert_rowid();
}

std::int64_t scalar(Database &db, const std::string &sql)
{
    StoreError err;
    auto stmt = db.prepare(sql, &err);
    StoreError step_err;
    if (!stmt || !stmt->step(&step_err) || stmt->column_is_null(0)) {
        return -1;
    }
    return stmt->column_int64(0);
}

} // namespace

int main()
{
    TempDir tmp;
    const std::string db_path = (tmp.path / "dva-results.db").string();
    StoreError err;
    std::string aerr; /* 适配器走 std::string* err，不走 StoreError */
    auto db = Database::open(db_path, OpenMode::kReadWrite, OpenOptions{}, &err);
    check(db != nullptr, "open: 新库应能创建");
    if (!db) {
        return 1;
    }
    const MigrationReport mig = migrate(*db, results_migrations(), &err);
    check(mig.to_version == results_schema_version() && err.ok(), "migrate: 升到最新（含 v2）");

    TestItemContextStore store(*db);

    // ---- ① 快照：主键 = <id>@<digest>，幂等 --------------------------------
    const TestItemContext ctx = make_context("mid_tail_reducer_fatigue", "fnv1a64:abc");
    const std::string snapshot_id = store.persist_snapshot(ctx, &aerr);
    check(snapshot_id == "mid_tail_reducer_fatigue@fnv1a64:abc",
          "snapshot: 主键是 <test_item_id>@<config_digest>", snapshot_id);
    const std::string again = store.persist_snapshot(ctx, &aerr);
    check(again == snapshot_id, "snapshot: 同上下文重复 persist 返回同一主键");
    check(scalar(*db, "SELECT COUNT(*) FROM test_item_snapshots") == 1,
          "snapshot: 幂等——同一 (id, digest) 只有一行（M-02）");
    check(scalar(*db, "SELECT legacy_index FROM test_item_snapshots") == 3,
          "snapshot: legacy_index 随快照保存（新项目才为 NULL）");
    check(scalar(*db, "SELECT catalog_version FROM test_item_snapshots") == 1,
          "snapshot: catalog_version 随快照保存");

    const TestItemContext no_digest = make_context("main_reducer_fatigue", std::string());
    const std::string nodigest_id = store.persist_snapshot(no_digest, &aerr);
    check(nodigest_id == "main_reducer_fatigue@nodigest",
          "snapshot: digest 为空时用 nodigest 占位（不产生歧义主键）", nodigest_id);

    // ---- ② 会话行：Start 建行（running）、end 收尾（stopped） ----------------
    const std::optional<std::int64_t> session =
            store.begin_monitor_session(snapshot_id, "D:/data/monitor", &aerr);
    check(session.has_value(), "session: Start 建行返回 id");
    check(scalar(*db,
                 "SELECT state IS NOT NULL AND state = 'running'"
                 " FROM monitor_sessions WHERE session_id = "
                         + std::to_string(*session))
                  == 1,
          "session: 初始 state = running");
    check(store.end_monitor_session(*session, "stopped", &aerr), "session: end 标 stopped 成功");
    check(scalar(*db,
                 "SELECT state = 'stopped' AND stopped_unix_ns IS NOT NULL"
                 " FROM monitor_sessions WHERE session_id = "
                         + std::to_string(*session))
                  == 1,
          "session: 收尾后 state=stopped 且结束时间非空");
    aerr.clear();
    check(!store.end_monitor_session(999999, "stopped", &aerr),
          "session: 打不中的 end 报错（不假成功）");
    check(aerr.find("session_not_found") != std::string::npos,
          "session: 错误码可读（session_not_found）", aerr);

    // ---- ③ Occurrence：来源外键恰好一个非空（§3.6 / G-1） -------------------
    const std::string identity = "v1|D:/data/a.bin|100|123";
    const std::int64_t run_id = make_file_and_run(*db, identity);

    OccurrenceDraft ok_draft;
    ok_draft.identity_key = identity;
    ok_draft.test_item_snapshot_id = snapshot_id;
    ok_draft.origin = SourceOrigin::kMonitor;
    ok_draft.monitor_session_id = session;
    ok_draft.discovered_unix_ns = 1'767'000'000'000'000'000;
    const std::optional<std::int64_t> occ = store.record_occurrence(ok_draft, &aerr);
    check(occ.has_value(), "occurrence: monitor→session 合法写入成功");

    OccurrenceDraft both = ok_draft;
    both.import_batch_id = 1;
    aerr.clear();
    check(!store.record_occurrence(both, &aerr),
          "occurrence: 两者皆有 → 端口侧拒绝（可读错误，不是 constraint）");
    check(aerr.find("occurrence_origin_invalid") != std::string::npos,
          "occurrence: 两者皆有的错误码可读", aerr);

    OccurrenceDraft none = ok_draft;
    none.monitor_session_id.reset();
    aerr.clear();
    check(!store.record_occurrence(none, &aerr), "occurrence: 两者皆空 → 端口侧拒绝");
    check(aerr.find("occurrence_origin_invalid") != std::string::npos,
          "occurrence: 两者皆空的错误码可读", aerr);

    OccurrenceDraft offline = ok_draft;
    offline.origin = SourceOrigin::kOfflineImport;
    offline.monitor_session_id.reset();
    offline.import_batch_id = 1; // 不存在的批次 → 落到 DDL FK/CHECK
    aerr.clear();
    check(!store.record_occurrence(offline, &aerr),
          "occurrence: offline→不存在的 batch 被拒（DDL 兜底）");

    // ---- ④ 状态迁移：只许动 state/state_reason ------------------------------
    check(store.mark_occurrence(*occ, "parsed", std::string(), &aerr), "mark: parsed 迁移成功");
    check(scalar(*db,
                 "SELECT state = 'parsed' AND state_reason = ''"
                 " FROM source_occurrences WHERE occurrence_id = "
                         + std::to_string(*occ))
                  == 1,
          "mark: state 已迁移、归属字段未动");
    aerr.clear();
    check(!store.mark_occurrence(999999, "parsed", std::string(), &aerr),
          "mark: 打不中的迁移报错（不假成功）");
    check(aerr.find("occurrence_not_found") != std::string::npos,
          "mark: 错误码可读（occurrence_not_found）", aerr);

    // ---- ⑤ Run ↔ Occurrence 关联 --------------------------------------------
    aerr.clear();
    const bool attach_ok = store.attach_run(*occ, run_id, &aerr);
    check(attach_ok, "attach: 合法关联成功", aerr);
    check(scalar(*db,
                 "SELECT runs.source_occurrence_id = " + std::to_string(*occ)
                         + " FROM runs WHERE runs.run_id = " + std::to_string(run_id))
                  == 1,
          "attach: runs.source_occurrence_id 已写上（§3.6）");
    aerr.clear();
    check(!store.attach_run(*occ, 424242, &aerr), "attach: run 不存在 → 拒绝（不静默 0 行）", aerr);
    check(aerr.find("run_not_found") != std::string::npos, "attach: 错误码可读（run_not_found）",
          aerr);
    aerr.clear();
    check(!store.attach_run(424242, run_id, &aerr), "attach: occurrence 不存在 → 拒绝", aerr);

    // ---- ⑥ 一致性探针所依赖的查询面 -----------------------------------------
    // `SqliteResultStore::commit` 的 §7.4 校验用 JOIN 取 Occurrence 快照：
    // 这里验证同一查询在"已关联"与"未关联"两种 Run 上返回的事实是对的。
    const std::int64_t untraced_run = make_file_and_run(*db, "v1|D:/data/b.bin|100|456");
    check(scalar(*db,
                 "SELECT COUNT(*) FROM runs ru"
                 " JOIN source_occurrences so ON so.occurrence_id = ru.source_occurrence_id"
                 " WHERE ru.run_id = "
                         + std::to_string(run_id))
                  == 1,
          "probe: 已关联的 Run 能追到 Occurrence");
    check(scalar(*db,
                 "SELECT COUNT(*) FROM runs ru"
                 " JOIN source_occurrences so ON so.occurrence_id = ru.source_occurrence_id"
                 " WHERE ru.run_id = "
                         + std::to_string(untraced_run))
                  == 0,
          "probe: 未关联的 Run 追不到 Occurrence（校验 2 的数据基础）");

    // ---- ⑦ 按快照反查既有来源事件（详情路径复用凭据，2026-12-01） ------------
    //
    // 详情窗口不新登记来源，但要认**已经登记过的**：按 `identity_key + 快照`
    // 精确反查。三个负向面都得在——不按项目乱接、配置变过不接、没登记过不算错误。
    aerr.clear();
    const auto found = store.find_traced_occurrence(identity, snapshot_id, &aerr);
    check(found.has_value() && *found == *occ, "find: 同一文件 + 同一快照 → 命中那条登记");
    aerr.clear();
    check(!store.find_traced_occurrence(identity, nodigest_id, &aerr).has_value(),
          "find: 同一文件、别的快照 → 不命中（配置变过就不接）");
    aerr.clear();
    check(!store.find_traced_occurrence("v1|D:/data/other.bin|100|123", snapshot_id, &aerr)
                   .has_value(),
          "find: 别的文件、同一快照 → 不命中（不按项目乱接）");
    aerr.clear();
    (void)store.find_traced_occurrence("v1|D:/data/never.bin|1|1", snapshot_id, &aerr);
    check(aerr.empty(), "find: 没登记过不是错误（err 保持空，调用方据此照旧不声称）", aerr);
    // 再登记一条同文件同快照（离线导入）→ 反查必须给**最新**那条，否则详情窗口
    // 会把 Run 接到一条更早的登记上，`snapshot_mismatch`/`file_mismatch` 就来了。
    const std::optional<std::int64_t> batch =
            store.begin_offline_batch(snapshot_id, std::string(), false, &aerr);
    check(batch.has_value(), "find setup: 离线批次", aerr);
    OccurrenceDraft second = ok_draft;
    second.origin = SourceOrigin::kOfflineImport;
    second.monitor_session_id.reset();
    second.import_batch_id = batch;
    const std::optional<std::int64_t> occ2 = store.record_occurrence(second, &aerr);
    check(occ2.has_value(), "find setup: 第二条登记", aerr);
    aerr.clear();
    const auto latest = store.find_traced_occurrence(identity, snapshot_id, &aerr);
    check(latest.has_value() && occ2.has_value() && *latest == *occ2,
          "find: 多条命中取最新一条（ORDER BY 不能省）");

    if (g_failures == 0) {
        evidence.finish();
        std::printf("\nP7_TEST_ITEM_CONTEXT_PASSED: %d 条断言\n", g_assertions);
        return 0;
    }
    evidence.finish();
    std::printf("\nP7_TEST_ITEM_CONTEXT_FAILED: %d/%d\n", g_failures, g_assertions);
    return 1;
}
