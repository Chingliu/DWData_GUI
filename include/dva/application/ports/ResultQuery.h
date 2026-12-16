// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果清单查询端口（P7-S0 冻结物 F-3；取代 `P9-T-UI-014-CONTRACT.md` §2 的草案）
//
// ## 与草案的差异（冻结时定稿，逐条都有理由）
//
// 草案只覆盖"本次会话"能提供的东西，而 P7 的持久域多出几列（`runs`/`batches`/质量）。
// 冻结版补了 **1 个过滤维度 + 6 个行字段**，见 `ResultFilter` / `ResultRow` 的注释。
// 不补的后果不是"少显示一列"，而是 **UI 有控件、端口没字段、SQL 有条件**三者脱节——
// 这正是 P7 §6.1 点名的形态。
//
// ## 三个维度不能压缩（P5 §8.2 的延续）
//
// `compute_state` 说"任务怎么结束的"，`save_state` 说"存下来没有"，`quality` 说
// "数值有多可信"。合成一个 bool 的后果是"存不下 = 算错了"，排障方向完全相反。
//
// ## 时间单位：端口是 ns，库里是 ms
//
// 草案的 `created_from/to_unix_ns` 是纳秒，`results.finished_unix_ms` 是毫秒。
// 换算必须**按方向取整**（§6.1）：下界向上、上界向下，否则会多捞相邻毫秒的行。

#pragma once

#include "dva/application/Result.h" // PersistenceState（TaskState 经它间接引入）
#include "dva/application/Types.h"
#include "dva/application/ports/FileQuery.h" // FileId / FileQueryError
#include "dva/domain/Diagnostic.h" // QualityLevel

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace dva {
namespace application {

/// 查询作用域。P7 之前只能是 `kSession`，UI **必须**让用户看见"仅本次运行"。
enum class ResultScope { kSession, kPersistent };

/// 任务计算状态（UI 口径，**不是** `TaskState` 的拷贝）。
///
/// 八态折成五态是有意的：`kCreated/kQueued/kRunning/kCancelRequested` 对用户是同一件事
/// ——"还没出结果"。把八个都摆到筛选器里，用户要先理解状态机才能选。
enum class ResultComputeState { kUnknown, kRunning, kSucceeded, kFailed, kCancelled };

/// 落盘状态（UI 口径）。与 `PersistenceState` 的四态对应关系见 `to_save_state()`。
enum class ResultSaveState { kUnknown, kNotSaved, kSaved, kSaveFailed };

/// `TaskState` → UI 口径。**唯一的映射实现**：允许各适配器自己写一份，
/// 就会出现"列表页把超时算失败、详情页算取消"这种同一行两种说法的bug。
inline ResultComputeState to_compute_state(TaskState state) noexcept
{
    switch (state) {
    case TaskState::kCreated:
    case TaskState::kQueued:
    case TaskState::kRunning:
    case TaskState::kCancelRequested:
        return ResultComputeState::kRunning;
    case TaskState::kSucceeded:
        return ResultComputeState::kSucceeded;
    case TaskState::kFailed:
    case TaskState::kTimedOut: // 超时对用户就是"失败了"，原因在 terminal_reason 里
        return ResultComputeState::kFailed;
    case TaskState::kCancelled:
        return ResultComputeState::kCancelled;
    }
    return ResultComputeState::kUnknown;
}

/// `PersistenceState` → UI 口径。
inline ResultSaveState to_save_state(PersistenceState state) noexcept
{
    switch (state) {
    case PersistenceState::kNotRequired: // 纯内存态：对"能不能重开"而言就是没保存
    case PersistenceState::kPending:
        return ResultSaveState::kNotSaved;
    case PersistenceState::kCommitted:
        return ResultSaveState::kSaved;
    case PersistenceState::kFailed:
        return ResultSaveState::kSaveFailed;
    }
    return ResultSaveState::kUnknown;
}

/// 过滤条件。**空 vector = 不过滤**（不是"过滤成空集"）。
///
/// 七个维度与 `ResultFilter` 字段一一对应（P7 §6.4 的表），S3 的判据就是按那张表逐行验。
struct ResultFilter
{
    std::vector<int> test_item_index; ///< 维度 1：旧索引（兼容列，语义 = "旧库项目号"）
    /// 维度 1'：稳定 `TestItemId`（设计 D-17）。**与旧索引是两个维度**：
    /// 用 ID 过滤时，v2 之前的历史行（`test_item_id` 为空）不会命中——
    /// 那是对的，我们不知道它们属于哪个项目，不拿索引去猜。
    std::vector<FileId> file_ids; ///< 维度 2：文件（稳定身份，不是路径）
    std::vector<BatchId> batch_ids; ///< 维度 3：批次（**冻结时新增**）
    std::vector<std::string> op_ids; ///< 维度 4：方法
    std::vector<int> channel_index; ///< 维度 5：通道（= `ChannelId`，不是数组下标）
    std::vector<ResultComputeState> compute_state; ///< 维度 7a：终态
    std::vector<ResultSaveState> save_state; ///< 维度 7b：落盘
    std::vector<domain::QualityLevel> qualities; ///< 维度 7c：质量（**冻结时新增**）
    std::vector<std::string> test_item_ids; ///< 维度 1'：稳定 TestItemId

    /// 维度 6：时间闭区间（ns）。`0` = 不限。
    ///
    /// `from == to` 按调用方约定视为"未选择范围"→ 返回空页（`P9-T-UI-014-CONTRACT.md` CQ-05）；
    /// 这不是"单点查询"。
    std::int64_t created_from_unix_ns = 0;
    std::int64_t created_to_unix_ns = 0;

    bool empty() const noexcept
    {
        return test_item_index.empty() && test_item_ids.empty() && file_ids.empty()
                && batch_ids.empty() && op_ids.empty() && channel_index.empty()
                && compute_state.empty() && save_state.empty() && qualities.empty()
                && created_from_unix_ns == 0 && created_to_unix_ns == 0;
    }
};

/// 列表行：**只含元数据，不含载荷**（要看数据用 `IResultStore::acquire()`）。
struct ResultRow
{
    ResultId id = 0;

    FileId file_id; ///< 空串 = 导入行或文件行缺失（UI 显示 `—`，**不用 id 顶替**）

    std::string op_id;
    std::string op_version; ///< **冻结时新增**：趋势图必须能标版本，列表也要能区分同算子两版
    int channel_index = -1; ///< 原样填 `ChannelId`，不做 `-1` 下标换算

    std::int64_t created_at_unix_ns = 0; ///< 来自 `finished_unix_ms × 1e6`
    /// 开始墙上时间（ms）。0 = 这一行写入时没有记录，UI 必须显示"未记录"，
    /// 不是 1970，也不是拿文件 mtime 冒充。
    std::int64_t started_unix_ms = 0;

    std::string engine_id; ///< 库里的事实；空 = 历史行没记
    std::string engine_version;
    std::string operator_name; ///< 提交时冻结的试验员；空 = 匿名/历史行
    std::string file_display_name; ///< `files.display_name`，空 = 无文件归属
    std::uint32_t output_count = 0; ///< `result_outputs` 行数；0 = 未记录/无输出
    std::optional<int> feature_id; ///< `feature.analysis` 的特征号 1..35

    ResultComputeState compute_state = ResultComputeState::kUnknown;
    ResultSaveState save_state = ResultSaveState::kUnknown;
    domain::QualityLevel quality = domain::QualityLevel::kExact; ///< **冻结时新增**：结果级最弱等级

    std::uint64_t payload_bytes = 0;
    /// **冻结时新增**：`payload_state == 2` 时为真。UI 据此显示"载荷缺失，无法绘图"
    /// ——结果元数据仍然可查，这是"载荷坏了不等于结果没了"的唯一入口。
    bool payload_missing = false;

    std::string trace_id; ///< P5 的追溯块（可复查）

    TestRunId run_id = 0; ///< **冻结时新增**：0 = 无 run（导入行）
    std::optional<BatchId> batch_id; ///< **冻结时新增**：`nullopt` = 非批次
    std::string
            input_fingerprint; ///< **冻结时新增**：详情页追溯块要用（`"blake3-256:…"` / `"nohash"`）

    // 项目归属（设计 §7.5）。空串 = 历史/导入行：UI 显示 `Legacy/Unknown`，
    // **不拿旧索引反推项目名**（那正是"按配置猜历史"）。
    std::string test_item_id; ///< 稳定 ID
    std::string test_item_name; ///< 入口时点的显示名快照（改名后历史仍显示旧名）
    std::string test_item_snapshot_id; ///< 快照主键

    // 来源（设计 §7.5 / §3.6）：经 `run_id → runs.source_occurrence_id` 反查。
    // `nullopt` = 历史/导入行，没有来源事件（显示 `Legacy/Unknown`）。
    std::optional<std::int64_t> source_occurrence_id;
    std::optional<int> origin; ///< 0=monitor 1=offline_import 2=manual
    std::string occurrence_state; ///< pending/parsed/parse_failed/rejected
    /// 按 G-1 恰好一个非空：审计与历史来源筛选两边都要能查。
    std::optional<std::int64_t> monitor_session_id;
    std::optional<std::int64_t> import_batch_id;
};

struct ResultQueryPage
{
    std::vector<ResultRow> rows;
    std::string next_cursor; ///< 空 = 没有下一页。对 UI **不透明**
    bool total_exact = false;
    std::uint64_t total = 0;
    ResultScope scope = ResultScope::kSession; ///< UI 据此显示"仅本次运行"
    FileQueryError error; ///< 与 `IFileQuery` 共用错误语义（错误不是空列表）
};

struct IResultQuery
{
    virtual ~IResultQuery() = default;

    /// 按游标续拉。`cursor` 为空 = 第一页。
    ///
    /// **`kPersistent` 域里 `compute_state == kRunning` 永远查不到**：只有终态结果才入库
    /// （§5.2 的提交条件）。这不是缺陷，是"结果"的定义；UI 若给了这个选项，
    /// 应当在持久域里禁用或标注"仅本次运行"。
    virtual ResultQueryPage list(const ResultFilter &filter, const std::string &cursor,
                                 std::size_t limit) = 0;
};

} // namespace application
} // namespace dva
