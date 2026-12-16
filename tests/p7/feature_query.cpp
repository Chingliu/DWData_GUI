// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `feature_points` 的二次筛选与游标分页。判据落在**点数与值**上：
// 旧实现从 JSON 里取一个标量，N 个点被压成 1 个；这里一条结果写 5 个点，
// 用 t/value 区间各筛一次，再逐页拉完与一次大 limit 对比。

#include "dva/store/Database.h"
#include "dva/store/FeatureQuery.h"
#include "dva/store/Migration.h"
#include "dva/store/ResultRepository.h"
#include "dva/store/Schema.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace dva;

namespace {

int failures = 0;

void check(bool ok, const char *what)
{
    if (!ok) {
        std::printf("[FAIL] %s\n", what);
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path dir = fs::temp_directory_path()
            / ("dva_feature_query_" + std::to_string(static_cast<long long>(stamp)));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);

    store::StoreError err;
    auto db = store::Database::open((dir / "dva-results.db").string(),
                                    store::OpenMode::kReadWrite, store::OpenOptions{}, &err);
    check(db != nullptr, "建库");
    if (!db) {
        return 1;
    }
    check(store::migrate(*db, store::results_migrations(), &err).to_version
                  == store::results_schema_version(),
          "迁移到当前 schema");

    store::ResultRecord r;
    r.result_id = 42;
    r.op_id = "feature.analysis";
    r.feature_id = 7;
    r.finished_unix_ms = 1'767'225'600'000;
    r.terminal_state = 4;
    r.persistence = 2;
    r.quality = 0;
    for (int i = 0; i < 5; ++i) {
        r.points.push_back(store::FeaturePoint{ i, 0.1 * (i + 1), 10.0 + i });
    }
    const store::StoreError ins = store::insert(*db, r, dir.u8string());
    check(ins.ok(), "写入一条 5 点的特征结果");

    store::FeaturePointQuerySpec spec;
    spec.result_id = 42;
    spec.limit = 100;
    store::FeaturePointQueryPage page;
    const store::StoreError q = store::query_feature_points(*db, spec, &page);
    check(q.ok() && page.rows.size() == 5, "写出的是 5 个点（不是 JSON 里的一个标量）");
    if (page.rows.size() == 5) {
        check(page.rows[0].feature_id == 7 && page.rows[0].t_s == 0.1
                      && page.rows[0].value == 10.0,
              "第一个点的特征号/时间/值逐项对上");
        check(page.rows[4].value == 14.0, "最后一个点的值对上");
    }

    spec.t_from_s = 0.25;
    spec.t_to_s = 0.45;
    const store::StoreError q2 = store::query_feature_points(*db, spec, &page);
    check(q2.ok() && page.rows.size() == 2, "t 区间 [0.25,0.45] 只剩 2 点");

    spec.t_from_s.reset();
    spec.t_to_s.reset();
    spec.value_from = 12.0;
    spec.value_to = 13.0;
    const store::StoreError q3 = store::query_feature_points(*db, spec, &page);
    check(q3.ok() && page.rows.size() == 2, "特征值区间 [12,13] 只剩 2 点");

    // 游标分页：limit=2 逐页拉完，与一次大 limit 的集合相同。
    spec.value_from.reset();
    spec.value_to.reset();
    spec.limit = 2;
    spec.cursor.clear();
    std::set<double> paged;
    std::string cursor;
    for (int guard = 0; guard < 10; ++guard) {
        spec.cursor = cursor;
        store::FeaturePointQueryPage one;
        const store::StoreError e = store::query_feature_points(*db, spec, &one);
        if (!e.ok()) {
            break;
        }
        for (const store::FeaturePointQueryRow &row : one.rows) {
            paged.insert(row.value);
        }
        if (one.next_cursor.empty()) {
            break;
        }
        cursor = one.next_cursor;
    }
    check(paged.size() == 5 && *paged.begin() == 10.0 && *paged.rbegin() == 14.0,
          "游标翻页不漏点（keyset，不是 OFFSET）");

    spec.cursor = "bad-cursor";
    check(!store::query_feature_points(*db, spec, &page).ok(),
          "坏游标报错，不静默从头开始");

    fs::remove_all(dir, ec);
    std::printf("\n%s: %d failures\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
