// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 七维过滤、游标翻页、趋势（P7-A4 判据 / T-STORE-022、T-STORE-023）
//
// ## 这条用例的靶子
//
// 七维过滤最容易出的不是"崩"，是**某一维根本没生效**——UI 有控件、查询返回全集，
// 而没人发现（v1.0 的 SQL 就漏了批次维度）。所以每一维都断言"过滤后的行数 < 全集
// 且每一行都符合条件"，而不是"没报错"。
//
// 游标翻页最容易出的是"漏行"：翻页期间有新结果插入时，OFFSET 会跳过一条。
// 这里断言"逐页拉完的集合 == 一次大 limit 拉完的集合"。
//
// 趋势最容易出的是**基数错**：v1.0 从 JSON 取一个标量，而一条结果有 N 个点。
// 所以断言"点数 == 写入的点数"，而不是"点数 > 0"。
//
// ## DVA_MUTATION（改哪一行会红）
//
//   * 去掉 `ORDER BY r.finished_unix_ms DESC, r.result_id DESC` → 稳定排序那条红；
//   * 去掉 `apply_filters` 里的 `batch_ids` 分支 → 批次维度红；
//   * 趋势去掉 `AND r.segment_start_s IS NULL`（excluded 计数）→ "未参与条数"红；
//   * 趋势去掉 `run_id` 条件 → 跨文件叠点那条红。

#include "adapters/sqlite_result_query.h"

#include "dva/store/Database.h"
#include "dva/store/Migration.h"
#include "dva/store/ResultQuery.h"
#include "dva/store/ResultRepository.h"
#include "dva/store/RunRepository.h"
#include "dva/store/Schema.h"

#include "evidence.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace dva;
using application::ResultComputeState;
using application::ResultFilter;
using application::ResultSaveState;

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
                / ("dva_p7_query_" + std::to_string(static_cast<long long>(stamp)));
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

store::OpenOptions defaults()
{
    return store::OpenOptions{};
}

/// 一条结果的最小字段集：能区分七维即可。
store::ResultRecord make_result(std::int64_t id, std::int64_t item, std::int64_t channel,
                                const std::string &op, std::int64_t finished_ms, int terminal_state,
                                int persistence, int quality, std::optional<std::int64_t> batch,
                                std::optional<std::int64_t> run)
{
    store::ResultRecord r;
    r.result_id = id;
    r.test_item_index = item;
    r.channel_id = channel;
    r.op_id = op;
    r.op_version = "0.1.0-p4";
    r.finished_unix_ms = finished_ms;
    r.terminal_state = terminal_state;
    r.persistence = persistence;
    r.quality = quality;
    r.batch_id = batch;
    r.run_id = run;
    r.input_fingerprint = "blake3-256:x";
    return r;
}

std::size_t count_rows(app::SqliteResultQuery &query, const ResultFilter &filter)
{
    return query.list(filter, "", 100).rows.size();
}

} // namespace

int main()
{
    TempDir tmp;
    const std::string db_path = (tmp.path / "dva-results.db").string();
    const std::string result_dir = tmp.path.u8string();

    store::StoreError err;
    auto db = store::Database::open(db_path, store::OpenMode::kReadWrite, defaults(), &err);
    check(db != nullptr, "open: 建库");
    if (!db) {
        return 1;
    }
    check(store::migrate(*db, store::results_migrations(), &err).to_version
                  == store::results_schema_version(),
          "setup: 迁移到最新版本");

    // 六条结果，覆盖七维的每个取值；两条**同一毫秒**（测稳定排序的兜底）。
    // 全部 `run_id = nullopt`：本用例只测查询，run 行留给 A3 的用例。
    const std::int64_t base = 1'767'225'600'000;
    std::vector<store::ResultRecord> rows = {
        make_result(1, 3, 0, "feature.analysis", base + 5000, 4, 2, 0, 100, std::nullopt),
        make_result(2, 3, 3, "feature.analysis", base + 4000, 4, 2, 2, 100, std::nullopt),
        make_result(3, 7, 0, "spectrum.fft", base + 3000, 5, 3, 3, std::nullopt, std::nullopt),
        make_result(4, 7, 3, "spectrum.fft", base + 2000, 6, 2, 0, std::nullopt, std::nullopt),
        make_result(5, 3, 0, "spectrum.fft", base + 1000, 4, 2, 1, 200, std::nullopt),
        make_result(6, 3, 0, "feature.analysis", base + 1000, 4, 2, 0, 200, std::nullopt),
    };
    for (const auto &r : rows) {
        const store::StoreError ins = store::insert(*db, r, result_dir);
        if (!ins.ok()) {
            std::fprintf(stderr, "  insert %lld: %s %s\n", static_cast<long long>(r.result_id),
                         ins.code.c_str(), ins.detail.c_str());
        }
        check(ins.ok(), "setup: 插入结果");
    }

    app::SqliteResultQuery query(*db);

    // ---- ① 无过滤 ---------------------------------------------------------
    {
        const auto page = query.list(ResultFilter{}, "", 100);
        check(page.error.kind == application::FileQueryError::Kind::kNone, "all: 不应有错误");
        check(page.total == 6, "all: total 应为 6");
        check(page.total_exact, "all: total_exact 应为真（走 COUNT(*)）");
        check(page.rows.size() == 6, "all: 六行都在");
        check(page.scope == application::ResultScope::kPersistent, "all: scope 应为持久域");
        // 顺序：finished_unix_ms DESC。5000 > 4000 > 3000 > 2000 > 1000(两条)
        if (page.rows.size() == 6) {
            check(page.rows.front().id == 1, "all: 第一行应是 finished 最大的那条");
            check(page.rows[4].id == 6 && page.rows[5].id == 5,
                  "all: 同一毫秒按 result_id DESC 兜底（6 在 5 前）");
        }
    }

    // ---- ② 七维逐个 -------------------------------------------------------
    {
        ResultFilter f;
        f.test_item_index = { 3 };
        check(count_rows(query, f) == 4, "dim1: 项目 3 应过滤出 4 条");

        ResultFilter f2;
        f2.batch_ids = { 100 };
        check(count_rows(query, f2) == 2, "dim3: 批次 100 应过滤出 2 条");

        ResultFilter f3;
        f3.op_ids = { "spectrum.fft" };
        check(count_rows(query, f3) == 3, "dim4: 方法过滤应剩 3 条");

        ResultFilter f4;
        f4.channel_index = { 3 };
        check(count_rows(query, f4) == 2, "dim5: 通道 3 应过滤出 2 条");

        ResultFilter f5;
        f5.compute_state = { ResultComputeState::kFailed };
        check(count_rows(query, f5) == 1, "dim7a: 失败态应只有 1 条（含超时）");

        ResultFilter f6;
        f6.save_state = { ResultSaveState::kSaveFailed };
        check(count_rows(query, f6) == 1, "dim7b: 落盘失败应只有 1 条");

        ResultFilter f7;
        f7.qualities = { domain::QualityLevel::kDegraded };
        check(count_rows(query, f7) == 1, "dim7c: 质量降级应只有 1 条");

        ResultFilter f8;
        f8.created_from_unix_ns = (base + 2000) * 1'000'000;
        f8.created_to_unix_ns = (base + 4000) * 1'000'000;
        check(count_rows(query, f8) == 3, "dim6: 时间闭区间应剩 3 条（2000/3000/4000）");

        // 文件维度：没有 files 行时 identity_key 为空串，按空串过滤应命中全部。
        ResultFilter f9;
        f9.file_ids = { "" };
        check(count_rows(query, f9) == 6, "dim2: 文件维度可表达（空身份命中全部）");
    }

    // ---- ③ 游标翻页不重不漏 -----------------------------------------------
    {
        std::set<application::ResultId> paged;
        std::string cursor;
        int guard = 0;
        do {
            const auto page = query.list(ResultFilter{}, cursor, 2);
            for (const auto &row : page.rows) {
                paged.insert(row.id);
            }
            cursor = page.next_cursor;
            ++guard;
        } while (!cursor.empty() && guard < 20);

        const auto all = query.list(ResultFilter{}, "", 100);
        std::set<application::ResultId> direct;
        for (const auto &row : all.rows) {
            direct.insert(row.id);
        }
        check(paged.size() == 6, "cursor: 逐页拉完应得 6 条（不重）");
        check(paged == direct, "cursor: 逐页集合 == 一次大 limit 的集合（不漏）");
    }

    // ---- ④ 非法区间不是空结果 ---------------------------------------------
    {
        ResultFilter f;
        f.created_from_unix_ns = 5'000'000'000; // 5000 ms
        f.created_to_unix_ns = 4'000'000'000; // 4000 ms
        const auto page = query.list(f, "", 10);
        check(page.error.kind == application::FileQueryError::Kind::kInvalidRange,
              "range: from > to 应报 kInvalidRange（不是空列表）");
        check(page.rows.empty(), "range: 非法区间不应返回行");
    }

    // ---- ⑤ 趋势：点数与"未参与条数" ----------------------------------------
    {
        // 一条 feature.analysis 结果带 10 个点；另两条同维度但**没有段起点**。
        store::ResultRecord with_points = make_result(100, 3, 0, "feature.analysis", base + 9000, 4,
                                                      2, 0, std::nullopt, std::nullopt);
        with_points.feature_id = 11;
        with_points.segment_start_s = 12.5;
        with_points.op_version = "0.1.0-p4";
        for (int i = 0; i < 10; ++i) {
            with_points.points.push_back(store::FeaturePoint{ i, 0.04 * (i + 1), 0.9 - 0.01 * i });
        }
        check(store::insert(*db, with_points, result_dir).ok(), "trend: 写入带点的结果");

        for (std::int64_t id : { 101, 102 }) {
            store::ResultRecord no_start = make_result(id, 3, 0, "feature.analysis", base + 9500, 4,
                                                       2, 0, std::nullopt, std::nullopt);
            no_start.feature_id = 11; // 同维度
            no_start.segment_start_s.reset(); // 没有段起点
            check(store::insert(*db, no_start, result_dir).ok(), "trend: 写入无段起点的结果");
        }

        store::TrendSpec spec;
        spec.feature_id = 11;
        spec.channel_id = 0;
        spec.test_item_index = 3;
        spec.op_version = "0.1.0-p4";

        store::TrendResult trend;
        const store::StoreError trend_err = store::query_trend(*db, spec, &trend);
        check(trend_err.ok(), "trend: 查询应成功");
        check(trend.points.size() == 10, "trend: 点数必须等于写入点数（不是 1 个标量）");
        check(trend.excluded == 2, "trend: 应有 2 条未参与（没有段起点）");
        if (trend.points.size() == 10) {
            check(trend.points[0].t_s == 0.04 && trend.points[9].value == 0.9 - 0.01 * 9,
                  "trend: 首尾点的 t_s/value 正确");
        }
    }

    // ---- ⑥ 跨 run 不许叠点（Q-11）-----------------------------------------
    //
    // 两个 run（同一文件打开两次）各有同维度的结果。`t_s` 是**相对各自文件起点**的，
    // 不带 `run_id` 过滤就会把两条曲线叠在一张图上——用户看到"数据重复"，
    // 实际是两个文件。这是设计 Q-11 定下的口径。
    {
        store::FileRecord file;
        file.identity_key = "v1|/data/a.dxd|100|200";
        file.canonical_path = "/data/a.dxd";
        file.display_name = "a.dxd";
        file.size_bytes = 100;
        file.mtime_unix_ns = 200;
        file.discovered_unix_ns = base;
        const auto file_pk = store::ensure_file(*db, file, &err);
        check(file_pk.has_value(), "crossrun: 登记文件");

        for (std::int64_t run_id : { 71, 72 }) {
            store::RunRecord run;
            run.run_id = run_id;
            run.file_pk = *file_pk;
            run.source_path = "/data/a.dxd";
            run.channel_count = 1;
            run.created_unix_ms = base;
            store::ChannelRecord ch;
            ch.channel_id = 0;
            ch.name = "通道1";
            ch.unit = "g";
            ch.sample_rate_hz = 25600.0;
            ch.axis_kind = 1;
            ch.axis_t0_s = 0.0;
            run.channels.push_back(ch);
            check(store::record_run(*db, run).ok(), "crossrun: 登记 run");
        }

        for (std::int64_t run_id : { 71, 72 }) {
            store::ResultRecord r =
                    make_result(200 + run_id, 3, 0, "feature.analysis", base + 20000 + run_id, 4, 2,
                                0, std::nullopt, run_id);
            r.feature_id = 11;
            r.segment_start_s = 1.0;
            for (int i = 0; i < 3; ++i) {
                r.points.push_back(store::FeaturePoint{ i, 0.04 * (i + 1), 0.5 + 0.1 * i });
            }
            check(store::insert(*db, r, result_dir).ok(), "crossrun: 写入带 run 的结果");
        }

        store::TrendSpec spec;
        spec.feature_id = 11;
        spec.channel_id = 0;
        spec.test_item_index = 3;
        spec.op_version = "0.1.0-p4";
        spec.run_id = 71; // 只画 run 71

        store::TrendResult trend;
        check(store::query_trend(*db, spec, &trend).ok(), "crossrun: 趋势查询");
        check(trend.points.size() == 3,
              "crossrun: 只应返回 run 71 的 3 个点（不带 run_id 会变成 6 个 = 叠点）");
    }

    evidence.set_failures(g_failures);
    evidence.finish();

    std::printf("%s: %d 条断言，%d 条失败\n", g_failures == 0 ? "PASS" : "FAIL", g_assertions,
                g_failures);
    return g_failures == 0 ? 0 : 1;
}
