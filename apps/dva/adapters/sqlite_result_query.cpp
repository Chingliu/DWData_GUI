// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果清单查询的实现（P7-A4）。换算规则见头注释。

#include "sqlite_result_query.h"

#include "dva/store/ResultQuery.h"

#include <limits>

namespace dva {
namespace app {
namespace {

using application::ResultComputeState;
using application::ResultFilter;
using application::ResultQueryPage;
using application::ResultRow;
using application::ResultSaveState;
using application::TaskState;
using application::PersistenceState;

/// `ns` 向上取整到 `ms`：下界不能放宽，否则会把范围外的行捞进来。
std::int64_t ceil_div_ms(std::int64_t ns)
{
    if (ns <= 0) {
        return 0;
    }
    return (ns + 999'999) / 1'000'000;
}

/// `ns` 向下取整到 `ms`：上界同样不能放宽。
std::int64_t floor_div_ms(std::int64_t ns)
{
    if (ns <= 0) {
        return 0;
    }
    return ns / 1'000'000;
}

/// UI 口径 → 库里口径。**多对一**：一个 `kRunning` 对应四个未终态。
///
/// 反查表而不是 `switch` 逐值：`TaskState` 加第 9 个值时，漏在表里比漏在 switch 的
/// 某个分支更容易被看见（表是数据，`switch` 是控制流）。
void append_terminal_states(ResultComputeState state, std::vector<int> *out)
{
    switch (state) {
    case ResultComputeState::kRunning:
        out->push_back(static_cast<int>(TaskState::kCreated));
        out->push_back(static_cast<int>(TaskState::kQueued));
        out->push_back(static_cast<int>(TaskState::kRunning));
        out->push_back(static_cast<int>(TaskState::kCancelRequested));
        break;
    case ResultComputeState::kSucceeded:
        out->push_back(static_cast<int>(TaskState::kSucceeded));
        break;
    case ResultComputeState::kFailed:
        out->push_back(static_cast<int>(TaskState::kFailed));
        out->push_back(static_cast<int>(TaskState::kTimedOut)); // 超时对用户就是失败
        break;
    case ResultComputeState::kCancelled:
        out->push_back(static_cast<int>(TaskState::kCancelled));
        break;
    case ResultComputeState::kUnknown:
        break; // 无法表达：不加约束
    }
}

void append_persistence_states(ResultSaveState state, std::vector<int> *out)
{
    switch (state) {
    case ResultSaveState::kNotSaved:
        out->push_back(static_cast<int>(PersistenceState::kNotRequired));
        out->push_back(static_cast<int>(PersistenceState::kPending));
        break;
    case ResultSaveState::kSaved:
        out->push_back(static_cast<int>(PersistenceState::kCommitted));
        break;
    case ResultSaveState::kSaveFailed:
        out->push_back(static_cast<int>(PersistenceState::kFailed));
        break;
    case ResultSaveState::kUnknown:
        break;
    }
}

} // namespace

SqliteResultQuery::SqliteResultQuery(store::Database &db) : db_(db) { }

ResultQueryPage SqliteResultQuery::list(const ResultFilter &filter,
                                        const std::string &cursor,
                                        std::size_t limit)
{
    ResultQueryPage page;
    page.scope = application::ResultScope::kPersistent;

    if (limit == 0) {
        page.error.kind = application::FileQueryError::Kind::kInvalidRange;
        page.error.code = "limit_zero";
        return page;
    }

    store::ResultQuerySpec spec;
    for (int v : filter.test_item_index) {
        spec.test_item_index.push_back(v);
    }
    spec.test_item_ids = filter.test_item_ids;
    spec.file_identity_keys = filter.file_ids;
    for (application::BatchId v : filter.batch_ids) {
        spec.batch_ids.push_back(static_cast<std::int64_t>(v));
    }
    spec.op_ids = filter.op_ids;
    for (int v : filter.channel_index) {
        spec.channel_ids.push_back(v);
    }
    for (ResultComputeState v : filter.compute_state) {
        append_terminal_states(v, &spec.terminal_states);
    }
    for (ResultSaveState v : filter.save_state) {
        append_persistence_states(v, &spec.persistence_states);
    }
    for (domain::QualityLevel v : filter.qualities) {
        spec.qualities.push_back(static_cast<int>(v));
    }

    // 两端都是 0 = 不限；否则按方向取整。
    if (filter.created_from_unix_ns != 0) {
        spec.from_ms = ceil_div_ms(filter.created_from_unix_ns);
    }
    if (filter.created_to_unix_ns != 0) {
        spec.to_ms = floor_div_ms(filter.created_to_unix_ns);
    }
    if (spec.from_ms != 0 && spec.to_ms != 0 && spec.from_ms > spec.to_ms) {
        // 区间不足 1 ms，或调用方填反了。**不是空结果**：空结果是"查了、没有"。
        page.error.kind = application::FileQueryError::Kind::kInvalidRange;
        page.error.code = "invalid_range";
        page.error.detail = "from_ms=" + std::to_string(spec.from_ms)
                            + " to_ms=" + std::to_string(spec.to_ms);
        return page;
    }

    store::ResultQueryResult result;
    const store::StoreError err = store::query_results(db_, spec, cursor, limit, &result);
    if (!err.ok()) {
        page.error.kind = application::FileQueryError::Kind::kInternal;
        page.error.code = err.code;
        page.error.detail = err.detail;
        return page;
    }

    page.rows.reserve(result.rows.size());
    for (const store::ResultQueryRow &r : result.rows) {
        ResultRow row;
        row.id = static_cast<application::ResultId>(r.result_id);
        row.file_id = r.file_identity_key;
        row.op_id = r.op_id;
        row.op_version = r.op_version;
        row.channel_index = static_cast<int>(r.channel_id);
        row.created_at_unix_ns = r.finished_unix_ms * 1'000'000;
        row.started_unix_ms = r.started_unix_ms;
        row.engine_id = r.engine_id;
        row.engine_version = r.engine_version;
        row.operator_name = r.operator_name;
        row.file_display_name = r.file_display_name;
        row.output_count = static_cast<std::uint32_t>(r.output_count);
        row.feature_id = r.feature_id;
        row.compute_state = application::to_compute_state(
                static_cast<TaskState>(r.terminal_state));
        row.save_state = application::to_save_state(
                static_cast<PersistenceState>(r.persistence));
        row.quality = static_cast<domain::QualityLevel>(r.quality);
        row.payload_bytes = static_cast<std::uint64_t>(r.payload_bytes);
        row.payload_missing = r.payload_state == 2;
        // trace_id 是"来源 + 指纹"：文件身份不随内容哈希回填而变（Identity.h:70-72）。
        row.trace_id = r.file_identity_key + "|" + r.input_fingerprint;
        row.run_id = r.run_id.has_value() ? static_cast<application::TestRunId>(*r.run_id) : 0;
        if (r.batch_id.has_value()) {
            row.batch_id = static_cast<application::BatchId>(*r.batch_id);
        }
        row.input_fingerprint = r.input_fingerprint;
        row.test_item_id = r.test_item_id;
        row.test_item_name = r.test_item_name;
        row.test_item_snapshot_id = r.test_item_snapshot_id;
        row.source_occurrence_id = r.source_occurrence_id;
        row.origin = r.origin;
        row.occurrence_state = r.occurrence_state;
        row.monitor_session_id = r.monitor_session_id;
        row.import_batch_id = r.import_batch_id;
        page.rows.push_back(std::move(row));
    }

    page.next_cursor = result.next_cursor;
    page.total = static_cast<std::uint64_t>(result.total < 0 ? 0 : result.total);
    page.total_exact = true; // 走 COUNT(*)，不是估算
    return page;
}

} // namespace app
} // namespace dva
