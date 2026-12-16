// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果清单与趋势查询（P7-A4 / T-STORE-022、T-STORE-023）
//
// ## 七维过滤必须与 SQL 一一对应
//
// 设计 §6.1 列了七个维度（项目 / 文件 / 批次 / 方法 / 通道 / 时间 / 状态），
// 而 v1.0 的 SQL 里**批次维度根本不存在**、状态维度只过滤了 `terminal_state`。
// 那种缺口的症状不是报错，是"UI 有控件、结果永远返回全集"。
// 所以这里的 `ResultQuerySpec` 七个字段一个不少，且每个字段都对应 WHERE 里的一个条件。
//
// ## 状态是三个正交的维度，不是一个
//
// `terminal_state`（怎么结束的）、`persistence`（存下来没有）、`quality`（数值多可信）
// 合成一个枚举就会把"存不下"显示成"算错了"（`ResultStore.h:8-11` 的既有结论）。
//
// ## 游标是 keyset，不是 offset
//
// `ORDER BY finished_unix_ms DESC, result_id DESC` + `(ts,id) < (cur_ts,cur_id)`。
// 用 OFFSET 的话，翻页期间有新结果插入会让第二页漏行——而"漏行"在列表页看起来
// 完全正常（少一条而已）。`result_id` 是兜底：同一毫秒可能有多条。
//
// ## 趋势只取 `feature_points`，不读 JSON
//
// 一条 `feature.analysis` 结果有 N 个点（§4.7b）。v1.0 从 `results.features` 的
// JSON 里 `json_extract` 一个标量，那是"一行一个点"的模型，与真实基数差一个数量级。

#pragma once

#include "dva/store/Database.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace dva {
namespace store {

/// 七维过滤。空 vector = 不过滤（**不是**"过滤成空集"）。
struct ResultQuerySpec
{
    std::vector<std::int64_t> test_item_index; ///< 维度 1（旧索引）
    /// 维度 1'：稳定 `TestItemId`（v2）。与旧索引是**不同维度**，各自独立过滤。
    std::vector<std::string> test_item_ids;
    std::vector<std::string> file_identity_keys; ///< 维度 2（`files.identity_key`，不是路径）
    std::vector<std::int64_t> batch_ids; ///< 维度 3
    std::vector<std::string> op_ids; ///< 维度 4
    std::vector<std::int64_t> channel_ids; ///< 维度 5
    std::vector<int> terminal_states; ///< 维度 7a（`TaskState` 数值）
    std::vector<int> persistence_states; ///< 维度 7b
    std::vector<int> qualities; ///< 维度 7c

    /// 维度 6：时间闭区间（毫秒）。`0` = 不限。
    std::int64_t from_ms = 0;
    std::int64_t to_ms = 0;
};

struct ResultQueryRow
{
    std::int64_t result_id = 0;
    std::string file_identity_key;
    std::string op_id;
    std::string op_version;
    std::int64_t channel_id = 0;
    std::int64_t started_unix_ms = 0;
    std::int64_t finished_unix_ms = 0;
    std::string engine_id;
    std::string engine_version;
    std::string operator_name;
    std::string file_display_name;
    std::int64_t output_count = 0;
    std::optional<int> feature_id;
    int terminal_state = 0;
    int persistence = 0;
    int quality = 0;
    std::int64_t payload_bytes = 0;
    int payload_state = 0;
    std::optional<std::int64_t> run_id;
    std::optional<std::int64_t> batch_id;
    std::string input_fingerprint;
    // v2：项目快照（冗余列，用于查询与历史可解释；空串 = 历史/导入行）。
    std::string test_item_id;
    std::string test_item_name;
    std::string test_item_snapshot_id;
    // v2 来源（设计 §7.5）：经 `run_id → runs.source_occurrence_id` 反查。
    // `source_occurrence_id` 为空 = 历史/导入行（`Legacy/Unknown`）。
    // `origin`：0=monitor 1=offline_import 2=manual；session 与 batch 按 G-1
    // 恰好一个非空——审计/筛选两边都要能查。
    std::optional<std::int64_t> source_occurrence_id;
    std::optional<int> origin;
    std::string occurrence_state;
    std::optional<std::int64_t> monitor_session_id;
    std::optional<std::int64_t> import_batch_id;
};

struct ResultQueryResult
{
    std::vector<ResultQueryRow> rows;
    std::string next_cursor; ///< 空 = 没有下一页
    std::int64_t total = 0; ///< 同 WHERE 的 `COUNT(*)`（不含游标）
};

/// 一页结果。`cursor` 为空 = 第一页。
///
/// `limit` 必须 > 0（<=0 返回 `kMisuse`）：`LIMIT 0` 会返回空页且 `next_cursor` 为空，
/// 看起来像"没有数据"。
StoreError query_results(Database &db, const ResultQuerySpec &spec, const std::string &cursor,
                         std::size_t limit, ResultQueryResult *out);

/// 趋势：某项目 × 某通道 × 某特征 的段序列。
struct TrendSpec
{
    std::int64_t feature_id = 0;
    std::int64_t channel_id = 0;
    std::int64_t test_item_index = -1;
    /// 空 = 不限 run（**不推荐**：不同文件的 `t_s` 都是相对各自起点的，拼起来会叠点）。
    std::optional<std::int64_t> run_id;
    std::string op_version; ///< 空 = 不限版本（同样不推荐：两个版本的峭度不是同一个量）
};

struct TrendPoint
{
    double t_s = 0.0;
    double value = 0.0;
    std::int64_t result_id = 0;
};

struct TrendResult
{
    std::vector<TrendPoint> points;
    /// 同一 (项目, 通道, 特征) 下**没有段起点**的结果条数——UI 必须显示"有 N 条未参与"。
    ///
    /// 不算出来的话，用户看到趋势图少了一段会以为数据丢了；而真相是那些结果
    /// 本来就没有合法的段起点（非均匀轴 / fs=0 / 导入的 `.dvres`）。
    std::int64_t excluded = 0;
};

StoreError query_trend(Database &db, const TrendSpec &spec, TrendResult *out);

} // namespace store
} // namespace dva
