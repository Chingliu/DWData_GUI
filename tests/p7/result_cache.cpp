// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果缓存（S2，设计 `docs/design/ANALYSIS-OPEN-ASYNC-AND-RESULT-CACHE-DESIGN.md` §3）
//
// ## 这条用例的靶子
//
// 缓存最危险的形态不是"没命中"，而是**命中错的东西**：键太松 → 换了参数却拿到
// 旧图；键太严 → 永远不命中（看起来"缓存没生效"，其实是白写）。所以这里先钉
// 键的规范化（B-1），再钉库侧的三条行为（B-2/B-4/B-5）。
//
//   B-1 键：`l=100` 与 `l=100.0000001` 必须不同；参数插入顺序不同必须相同；
//           身份键为空必须得到空串（= 不缓存，不许进唯一索引）。
//   B-2 命中：写入后按键能取回同一个 id。
//   B-4 并发/重复：同键第二次写入**不新增行**，且把已有行的 id 交回来
//       （不交回去 = "分析成功但结果取不回来"）。
//   B-5 载荷缺失：键在、载荷没了 → 必须**不算命中**（否则画出一张空图）。
//
// ## DVA_MUTATION（改哪一行会红）
//
//   * `%.17g` 改成 `%.6g` → B-1 的 `l=100` / `100.0000001` 变同键 → 红；
//   * `insert` 里去掉 `existing_result_id` 的反查 → B-4 拿到的是自己的 id → 红；
//   * `find_by_cache_key` 去掉 `payload_state = 0` → B-5 命中 → 红。

#include "dva/application/CacheKey.h"
#include "dva/application/TaskStateMachine.h"
#include "dva/store/Database.h"
#include "dva/store/Migration.h"
#include "dva/store/ResultRepository.h"
#include "dva/store/Schema.h"

#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace dva::store;

namespace {

int g_failures = 0;
int g_assertions = 0;

void check(bool condition, const char *what, const std::string &detail = std::string())
{
    ++g_assertions;
    if (condition) {
        std::printf("[PASS] %s\n", what);
        return;
    }
    ++g_failures;
    std::printf("[FAIL] %s", what);
    if (!detail.empty()) {
        std::printf(" —— %s", detail.c_str());
    }
    std::printf("\n");
}

dva::application::ParameterSet feature_params(double l)
{
    dva::application::ParameterSet p;
    p.emplace("feature_id", dva::domain::ParamValue::make_f64(11));
    p.emplace("fs", dva::domain::ParamValue::make_f64(25600));
    p.emplace("l", dva::domain::ParamValue::make_f64(l));
    p.emplace("n", dva::domain::ParamValue::make_f64(50000));
    return p;
}

dva::application::CacheKeyInput key_input(const dva::application::ParameterSet &params)
{
    dva::application::CacheKeyInput in;
    in.identity_key = "v1|D:/data/a.dxd|109086208|1794194998000000000";
    in.channel_id = 0;
    in.op_id = "feature.analysis";
    in.op_version = "0.1.0-p4";
    in.engine_id = "org.dva.engine.m2c";
    in.engine_version = "0.1.0-p4";
    in.start = 0;
    in.count = 50000;
    in.parameters = &params;
    return in;
}

ResultRecord make_record(std::int64_t id, const std::string &cache_key, int terminal_state)
{
    ResultRecord r;
    r.result_id = id;
    r.task_id = 11;
    r.request_id = 12;
    r.channel_id = 0;
    r.op_id = "feature.analysis";
    r.op_version = "0.1.0-p4";
    r.parameters_json = R"({"feature_id":11,"l":100})";
    r.engine_id = "org.dva.engine.m2c";
    r.engine_version = "0.1.0-p4";
    r.terminal_state = terminal_state;
    r.persistence = 2;
    r.finished_unix_ms = 1'767'225'600'000;
    r.cache_key = cache_key;

    OutputRecord series;
    series.output_id = "feature";
    series.dims_json = "[4]";
    series.element_count = 4;
    series.data = { 0.1, 0.2, 0.3, 0.4 };
    r.outputs = { series };
    return r;
}

std::size_t count_results(Database &db)
{
    StoreError err;
    return static_cast<std::size_t>(count(db, &err));
}

} // namespace

int main()
{
    const fs::path root = fs::temp_directory_path() / "dva_result_cache_test";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);

    // ================= B-1：键的规范化（纯函数）=================
    {
        // 参数集必须是**具名**变量：`CacheKeyInput::parameters` 只存指针，
        // 写成 `key_input(feature_params(100.0))` 会在建键前就析构——悬垂指针，当场段错误。
        const dva::application::ParameterSet params_100 = feature_params(100.0);
        const dva::application::ParameterSet params_100_plus = feature_params(100.0000001);

        const std::string key_100 = dva::application::build_cache_key(key_input(params_100));
        const std::string key_100_plus =
                dva::application::build_cache_key(key_input(params_100_plus));
        check(!key_100.empty(), "B-1 键非空");
        check(key_100 != key_100_plus,
              "B-1 l=100 与 l=100.0000001 是**不同**的键（%.17g 不是 %.6g）",
              key_100 + " vs " + key_100_plus);

        // 插入顺序不同 → 同一个键。`ParameterSet` 是 std::map，遍历即字典序。
        dva::application::ParameterSet reversed;
        reversed.emplace("n", dva::domain::ParamValue::make_f64(50000));
        reversed.emplace("l", dva::domain::ParamValue::make_f64(100));
        reversed.emplace("fs", dva::domain::ParamValue::make_f64(25600));
        reversed.emplace("feature_id", dva::domain::ParamValue::make_f64(11));
        check(dva::application::build_cache_key(key_input(reversed)) == key_100,
              "B-1 参数插入顺序不同 → 同一个键");

        // 区间/通道/引擎任何一项变了都必须换键。
        // 注意这里必须复用**具名**的 `params_100`：`other` 只持有指针。
        dva::application::CacheKeyInput other = key_input(params_100);
        other.start = 1;
        check(dva::application::build_cache_key(other) != key_100,
              "B-1 区间起点变化 → 换键");
        other = key_input(params_100);
        other.engine_version = "0.2.0";
        check(dva::application::build_cache_key(other) != key_100,
              "B-1 引擎版本变化 → 换键（换引擎不许命中旧值）");
        other = key_input(params_100);
        other.identity_key.clear();
        check(dva::application::build_cache_key(other).empty(),
              "B-1 身份键为空 → 空键（不参与缓存）");

        // B-3 的机制面：文件改了（size/mtime 变）→ 身份键变 → 键变 → 必然 miss。
        // 端到端的 "touch 后重开" 需要第二份真文件，放在 offline_flow 里做不值当；
        // 这里钉住"键确实跟着身份键走"，那条链路就没有第二种可能。
        other = key_input(params_100);
        other.identity_key = "v1|D:/data/a.dxd|109086209|1794194998000000000";
        check(dva::application::build_cache_key(other) != key_100,
              "B-3 文件大小/时间变化 → 换键（改了文件不会命中旧结果）");
    }

    // ================= B-2 / B-4 / B-5：库侧行为 =================
    {
        StoreError db_err;
        const fs::path db_path = root / "results.db";
        auto db = Database::open(db_path.u8string(), OpenMode::kReadWrite, OpenOptions{}, &db_err);
        check(db != nullptr, "B-2 结果库可建", db_err.detail);
        if (db == nullptr) {
            std::printf("\nP7_RESULT_CACHE_FAILED: %d\n", g_failures);
            return 1;
        }
        const MigrationReport report = migrate(*db, results_migrations(), &db_err);
        check(report.to_version == results_schema_version(), "B-2 迁移到当前版本",
              std::to_string(report.to_version));
        check(results_schema_version() >= 5, "B-2 schema 已到 v5（cache_key 列存在）",
              std::to_string(results_schema_version()));

        const std::string result_dir = (root / "results").u8string();
        fs::create_directories(fs::u8path(result_dir), ec);

        const dva::application::ParameterSet params = feature_params(100.0);
        const std::string key = dva::application::build_cache_key(key_input(params));
        const int succeeded = static_cast<int>(dva::application::TaskState::kSucceeded);

        StoreError ins_err = insert(*db, make_record(1, key, succeeded), result_dir);
        check(ins_err.ok(), "B-2 第一条结果写入成功", ins_err.detail);
        check(count_results(*db) == 1, "B-2 库里 1 行", std::to_string(count_results(*db)));

        {
            StoreError q_err;
            const auto hit = find_by_cache_key(*db, key, succeeded, &q_err);
            check(hit.has_value() && *hit == 1, "B-2 按键取回同一个 id",
                  hit.has_value() ? std::to_string(*hit) : std::string("(无)"));
        }

        // B-4：同键再写一条（不同 result_id）→ 不新增行，且把已有 id 交回来。
        {
            std::int64_t existing = 0;
            StoreError dup_err =
                    insert(*db, make_record(2, key, succeeded), result_dir, CrashPoint::kNone,
                           &existing);
            check(dup_err.ok(), "B-4 同键重复写入不报错", dup_err.detail);
            check(count_results(*db) == 1, "B-4 同键只留 1 行（唯一索引仲裁）",
                  std::to_string(count_results(*db)));
            check(existing == 1, "B-4 冲突时交回**已有行**的 id（不是自己的 2）",
                  std::to_string(existing));
        }

        // 失败终态不算命中：缓存只复用"成功"的结果。
        {
            StoreError fail_err =
                    insert(*db, make_record(3, "key-of-failure", static_cast<int>(dva::application::TaskState::kFailed)),
                           result_dir);
            check(fail_err.ok(), "B-2 失败终态行可写入", fail_err.detail);
            StoreError q_err;
            check(!find_by_cache_key(*db, "key-of-failure", succeeded, &q_err).has_value(),
                  "B-2 失败终态不算命中");
        }

        // 空键永不命中。
        {
            StoreError q_err;
            check(!find_by_cache_key(*db, std::string(), succeeded, &q_err).has_value(),
                  "B-2 空键不命中（历史行不参与缓存）");
        }

        // B-5：删掉载荷目录 → 必须不算命中。
        {
            const fs::path payload_dir = fs::u8path(result_dir) / "payloads" / "1";
            fs::remove_all(payload_dir, ec);
            // 载荷缺失要能被 `payload_state` 反映：真实链路是写坏/被清理后
            // 恢复流程把状态标成 2。这里直接改列，模拟"行在、载荷没了"。
            StoreError upd_err = db->exec("UPDATE results SET payload_state = 2 WHERE result_id = 1");
            check(upd_err.ok(), "B-5 造出'载荷缺失'的行", upd_err.detail);
            StoreError q_err;
            check(!find_by_cache_key(*db, key, succeeded, &q_err).has_value(),
                  "B-5 载荷缺失不算命中（否则画空图）");
        }
    }

    fs::remove_all(root, ec);

    if (g_failures == 0) {
        std::printf("\nP7_RESULT_CACHE_PASSED (%d assertions)\n", g_assertions);
        return 0;
    }
    std::printf("\nP7_RESULT_CACHE_FAILED: %d\n", g_failures);
    return 1;
}
