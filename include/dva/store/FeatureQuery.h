// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `feature_points` 的只读查询。只查库里已落的点，不读载荷、不解析 JSON
// （与 `include/dva/store/ResultQuery.h:24` 的口径一致）。载荷兜底在 app 适配器。

#pragma once

#include "dva/store/Database.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace dva {
namespace store {

struct FeaturePointQuerySpec
{
    std::int64_t result_id = 0; ///< 0 = 不限
    std::optional<int> feature_id; ///< 通过 results.feature_id 过滤
    std::optional<double> t_from_s;
    std::optional<double> t_to_s;
    std::optional<double> value_from;
    std::optional<double> value_to;
    std::string cursor;
    std::size_t limit = 200;
};

struct FeaturePointQueryRow
{
    std::int64_t result_id = 0;
    std::int64_t point_index = 0; ///< 只用于构造下一页游标
    int feature_id = 0;
    double t_s = 0.0;
    double value = 0.0;
};

struct FeaturePointQueryPage
{
    std::vector<FeaturePointQueryRow> rows;
    std::string next_cursor;
};

/// 游标格：`v1|<t_s>|<result_id>|<point_index>`。用三层 keyset 而不是 OFFSET：
/// 同一个 t_s 可能对应多个点（L/fs 不是整数时），只比 t_s 会漏点。
StoreError query_feature_points(Database &db, const FeaturePointQuerySpec &spec,
                                FeaturePointQueryPage *out);

} // namespace store
} // namespace dva
