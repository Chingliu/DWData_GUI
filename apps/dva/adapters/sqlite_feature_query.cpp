// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu

#include "sqlite_feature_query.h"

#include "adapters/op_catalog.h"

#include "dva/application/Result.h"
#include "dva/application/ports/ResultStore.h"
#include "dva/store/FeatureQuery.h"

#include <algorithm>
#include <cmath>

namespace dva {
namespace app {
namespace {

using application::FeaturePointRow;
using application::FeatureQueryFilter;
using application::FeatureQueryPage;
using application::FeatureSummary;

bool in_range(double v, const std::optional<double> &lo, const std::optional<double> &hi)
{
    if (lo.has_value() && v < *lo) {
        return false;
    }
    if (hi.has_value() && v > *hi) {
        return false;
    }
    return true;
}

void apply_memory_filters(const FeatureQueryFilter &filter,
                          std::vector<FeaturePointRow> *points)
{
    points->erase(std::remove_if(points->begin(), points->end(),
                                 [&filter](const FeaturePointRow &p) {
                                     return !in_range(p.t_s, filter.t_from_s, filter.t_to_s)
                                             || !in_range(p.value, filter.value_from,
                                                          filter.value_to);
                                 }),
                  points->end());
}

} // namespace

SqliteFeatureQuery::SqliteFeatureQuery(store::Database &db,
                                       application::IResultStore &results,
                                       const OpCatalogAdapter &catalog)
    : db_(db)
    , results_(results)
    , catalog_(catalog)
{
}

std::vector<FeaturePointRow> SqliteFeatureQuery::from_payload(application::ResultId id) const
{
    std::vector<FeaturePointRow> out;
    std::shared_ptr<const application::AnalysisResult> r = results_.acquire(id);
    if (!r) {
        return out;
    }
    const OpMeta *meta = catalog_.meta(r->op_id);
    if (meta == nullptr) {
        return out;
    }
    std::size_t times_index = meta->output_names.size();
    std::size_t values_index = meta->output_names.size();
    for (std::size_t i = 0; i < meta->output_names.size(); ++i) {
        if (meta->output_names[i] == "time_series") {
            times_index = i;
        } else if (meta->output_names[i] == "feature") {
            values_index = i;
        }
    }
    if (times_index == meta->output_names.size()
        || values_index == meta->output_names.size()
        || times_index >= r->outputs.size() || values_index >= r->outputs.size()) {
        return out;
    }
    const std::vector<double> &times = r->outputs[times_index].data;
    const std::vector<double> &values = r->outputs[values_index].data;
    // 长度不等就不配对：截断对齐会造出一条看起来正常、其实错位的趋势。
    if (times.empty() || times.size() != values.size()) {
        return out;
    }
    int feature_id = 0;
    const auto it = r->parameters.find("feature_id");
    if (it != r->parameters.end()
        && it->second.kind == dva::domain::ParamValue::Kind::f64
        && it->second.scalar >= 1.0 && it->second.scalar <= 35.0) {
        feature_id = static_cast<int>(it->second.scalar);
    }
    out.reserve(times.size());
    for (std::size_t i = 0; i < times.size(); ++i) {
        out.push_back(FeaturePointRow{ id, feature_id, times[i], values[i] });
    }
    return out;
}

FeatureQueryPage SqliteFeatureQuery::list(const FeatureQueryFilter &filter)
{
    FeatureQueryPage page;
    store::FeaturePointQuerySpec spec;
    spec.result_id = static_cast<std::int64_t>(filter.result_id);
    spec.feature_id = filter.feature_id > 0 ? std::optional<int>(filter.feature_id)
                                            : std::nullopt;
    spec.t_from_s = filter.t_from_s;
    spec.t_to_s = filter.t_to_s;
    spec.value_from = filter.value_from;
    spec.value_to = filter.value_to;
    spec.cursor = filter.cursor;
    spec.limit = filter.limit == 0 ? 200 : filter.limit;

    store::FeaturePointQueryPage got;
    const store::StoreError err = store::query_feature_points(db_, spec, &got);
    if (!err.ok()) {
        page.error_code = err.code;
        return page;
    }
    page.rows.reserve(got.rows.size());
    for (const store::FeaturePointQueryRow &p : got.rows) {
        page.rows.push_back(FeaturePointRow{ static_cast<application::ResultId>(p.result_id),
                                             p.feature_id, p.t_s, p.value });
    }
    page.next_cursor = got.next_cursor;
    page.truncated = !got.next_cursor.empty();

    // 历史行没有 feature_points：按目录名从载荷直读，并在页面上如实标注。
    // 只在"单结果查询 + 第一页 + 库里一个点都没有"时兜底，避免列表页逐行读载荷。
    if (page.rows.empty() && filter.result_id != 0 && filter.cursor.empty()) {
        std::vector<FeaturePointRow> fallback = from_payload(filter.result_id);
        apply_memory_filters(filter, &fallback);
        page.from_payload = !fallback.empty();
        page.rows.assign(fallback.begin(),
                         fallback.begin()
                                 + std::min(fallback.size(), spec.limit));
        page.truncated = fallback.size() > spec.limit;
        page.next_cursor.clear();
    }
    return page;
}

FeatureSummary SqliteFeatureQuery::summary(const FeatureQueryFilter &filter)
{
    FeatureSummary out;
    FeatureQueryFilter all = filter;
    all.cursor.clear();
    all.limit = 1'000'000; // 明细页最多展示一条结果的点；防止逐页循环
    const FeatureQueryPage page = list(all);
    if (page.rows.empty()) {
        return out;
    }
    double lo = page.rows.front().value;
    double hi = lo;
    double sum = 0.0;
    for (const FeaturePointRow &p : page.rows) {
        lo = std::min(lo, p.value);
        hi = std::max(hi, p.value);
        sum += p.value;
    }
    out.has_data = true;
    out.count = page.rows.size();
    out.feature_id = filter.feature_id;
    out.min = lo;
    out.max = hi;
    out.mean = sum / static_cast<double>(page.rows.size());
    out.last = page.rows.back().value;
    return out;
}

} // namespace app
} // namespace dva
