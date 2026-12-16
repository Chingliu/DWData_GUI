// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 特征明细的**窄端口**（结果记录页双击行后的数据源）。
//
// ## 为什么另开端口而不是塞进 IResultQuery
//
// `IResultQuery::ResultRow` 是元数据行，契约上"不含载荷"（ResultQuery.h:120）。
// 特征序列是一条结果里的 N 个点，基数差一个数量级；把 `points` 塞进 ResultRow
// 会让列表页每次翻页都背上前 500 条结果的全部点。这里按结果 id 单查，
// 游标分页，过滤器显式，列表页和明细页各取所需。
//
// ## 历史行的诚实口径
//
// 老结果可能没有 `feature_points`（写库时没落）。实现方可以**从载荷按目录名
// 直接读出来兜底**，但必须让 UI 标注"来自载荷直读"，不能假装库里有。
// 查不到就是查不到，不造点。

#pragma once

#include "dva/application/Types.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace dva {
namespace application {

struct FeaturePointRow
{
    ResultId result_id = 0;
    int feature_id = 0; ///< 0 = 未记录；透视页按它分列
    double t_s = 0.0;
    double value = 0.0;
};

/// 二次筛选：时间区间、特征值区间，对应旧窗体的两个 nud 区间控件。
/// 空 optional = 不限（不要用 0 当哨兵：0 是合法的时间/特征值）。
struct FeatureQueryFilter
{
    ResultId result_id = 0; ///< 0 = 不限（明细页总是填具体 id）
    int feature_id = 0; ///< 0 = 不限
    std::optional<double> t_from_s;
    std::optional<double> t_to_s;
    std::optional<double> value_from;
    std::optional<double> value_to;
    std::string cursor; ///< 空 = 第一页，对 UI 不透明
    std::size_t limit = 200;
};

struct FeatureQueryPage
{
    std::vector<FeaturePointRow> rows;
    std::string next_cursor; ///< 空 = 没有下一页
    bool truncated = false; ///< 单页被 limit 截断（不是"没有更多"）
    /// true = 库里没有 feature_points，点是按目录输出名从载荷直读的。
    /// UI 必须如实标注，不能让历史行看起来像"库里有特征点"。
    bool from_payload = false;
    std::string error_code; ///< 空 = 查询成功；非空时 UI 显示原因而不是空表
};

struct FeatureSummary
{
    bool has_data = false;
    std::size_t count = 0;
    int feature_id = 0;
    double min = 0.0;
    double max = 0.0;
    double mean = 0.0;
    double last = 0.0;
};

class IFeatureQuery
{
public:
    virtual ~IFeatureQuery() = default;

    /// 按点分页列出，按 (t_s, result_id, point_index) 升序。
    virtual FeatureQueryPage list(const FeatureQueryFilter &filter) = 0;

    /// 同过滤条件下的汇总，忽略 cursor / limit。无点时 has_data=false。
    virtual FeatureSummary summary(const FeatureQueryFilter &filter) = 0;
};

} // namespace application
} // namespace dva
