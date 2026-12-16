// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果内存契约（P5-S1，对应 P5 详细设计 §8.2、§8.7；A.0 的 `Result`）
//
// P5 只定义**内存**契约，不定义持久化（P7 的事，§8.1）。所以这里没有 SQLite
// 类型、没有序列化，只有一个可移动的值对象 + 它占多少字节。
//
// `byte_size()` 不是装饰：§6.7 的 `kCandidateOutput` / `kPublishedResult` 两类额度
// 都按它记账。**如果它低估**，账本就会允许超卖（F-30 的直接对手）；**如果它高估**，
// 合法请求会被误拒。所以它只统计真正持有的堆内存（各输出 payload 的 capacity），
// 不含 `std::string` 的小字符串优化余量——那部分由 `sizeof` 隐式覆盖。
//
// §8.2 的字段里**有意留到后续切片的**（不在 S1 假装完整）：
//   - `InputFingerprint` 的内容级哈希（S2，M2 算）
//   - `rss_peak_bytes` 的实测（S2，要真跑才有）
//   - `PersistenceState`（S3，A.0 把它归 S3；F-29 也属 S3）
//   - `FeatureId` / `feature_policy_source`（S4，特征策略）

#pragma once

#include "dva/application/Range.h"
#include "dva/application/TaskStateMachine.h"
#include "dva/application/Types.h"
#include "dva/domain/Axis.h"
#include "dva/domain/Diagnostic.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace dva {
namespace application {

/// 质量等级与诊断条目：**ADR-0034 已下沉到 `dva::domain`**（2026-10-29）。
///
/// 为什么下沉：`PlotSpec`（P6）必须在 domain，而它的 `PlotTrace` 要携带
/// `QualityLevel` / `Diagnostic` / `DiagLevel`；`domain.may_include` 只有
/// `domain`/`std`，不放下去就 include 不了自己的字段类型。
///
/// 这里用 `using` 把名字引进 `dva::application`，**P5 的调用点一个字都不用改**。
using domain::Diagnostic;
using domain::QualityLevel;
using domain::to_string;

/// 持久化状态（§8.7 / B8）。**独立维度**：`Succeeded` 只表示"已 promote 到可查询
/// 集合"，不表示已落盘。
///
/// S1 的头注释原写"`PersistenceState` 归 S3"，但 S2-07 的验收行（§11.1.3 E2 ④）
/// 明确要求 `PersistenceState == kCommitted`，所以这个字段在 S2-07 就落地。
/// **只是字段落地**：F-25 的崩溃恢复（重启后 `kPending` 不得当 `kCommitted`）
/// 仍归 S3，那时才有台账。
enum class PersistenceState : std::uint8_t {
    kNotRequired = 0, // 不需要落盘（纯内存态）
    kPending = 1, // 已发布、待落盘
    kCommitted = 2, // 已落盘且可重读
    kFailed = 3, // 落盘失败（**不回写**任务终态，§8.7 规则 F）
};

const char *to_string(PersistenceState state) noexcept;

/// 一个输出：形状 + 单位 + 轴 + 载荷。
///
/// `axis` 用**领域层**的 `AxisSpec`（P3 定义）。T-APP-025 落地前它没有
/// `frequency` / `rpm` 两种 kind——GATE-P5-08 因此恒红，这是已知的上游阻塞，
/// 不允许在 P5 里另造一个轴类型绕过（那会让 A.0 出现同名不同类型）。
struct OutputDesc
{
    std::string output_id;
    /// 目录声明的**语义名**（如 `time_series` / `feature`）。`output_id` 保持
    /// `op_id#index` 稳定形态（绘图与证据都按它索引），语义名单独走这一路：
    /// 特征点配对按它匹配，而不是按 `output_id` 猜——两者历史上对不上，
    /// 导致 `feature_points` 恒空。`execution_backend` 从 `ctx.output_names` 填。
    std::string semantic_id;
    std::vector<std::uint64_t> dims; // 形状（行主序）
    /// 单位。**空串有两种含义**，靠 `unit_unknown` 区分（G12）：
    /// - `unit.empty() && !unit_unknown` = 目录声明**无量纲/不适用**（如 `_rows`）；
    /// - `unit.empty() && unit_unknown` = 目录声明**量纲未定**，图上不得显示单位。
    /// 把两者压成同一个空串，下游（P6 的 Y 轴、P7 的元数据）就只能猜——
    /// 那正是 G12 要消掉的东西。
    std::string unit;
    /// 目录显式声明"量纲未定"（G12 / `OutputUnit::unknown`）。此时 `unit` 必为空。
    bool unit_unknown = false;
    domain::AxisSpec axis;
    std::vector<std::string> dim_labels;
    std::vector<double> data;
    /// 这一路输出的质量等级（P5-S2-06，F-55 ⑧）。
    ///
    /// **`optional` 而不是给个默认值**：缺席的含义是"后端没报"，那时 M11 用引擎
    /// 声明的等级；若默认成 `kExperimental`，一个正常的多输出结果会被静默降级成
    /// "数值不可信"，而默认成 `kExact` 则是**抬高**——两个默认值都是错的。
    /// 结果级质量取所有输出里**最弱**的那一个（v2.2 取的是循环变量逃逸后的最后一个，
    /// 多输出时它只剩最后一路）。
    std::optional<QualityLevel> quality;

    std::uint64_t element_count() const;
};

/// 一次分析的完整可验证输出（§8.2）。
///
/// **三个维度不能压缩成一个 bool**（§8.2 末句）：`terminal_state` 说"任务怎么结束的"，
/// `quality` 说"数值有多可信"，`diagnostics` 说"哪里降级了"。P6 的 UI 三者都要显示。
struct AnalysisResult
{
    // 身份
    ResultId result_id = 0;
    TaskId task_id = 0;
    RequestId request_id = 0;

    // 批次（§3.3）
    std::optional<BatchId> batch_id;
    std::uint32_t batch_index = 0;
    std::uint32_t batch_total = 0;

    // 输入
    TestRunId test_run_id = 0;
    ChannelId channel_id = 0;
    std::string input_source; // 稳定来源标识（不是原始路径，见日志敏感规则）
    std::string input_fingerprint; // "blake3-256:…" / "nohash"（S2 补内容级哈希）
    std::vector<InputRange> input_ranges;

    // 业务归属（设计 DVA-DESIGN-TESTITEM-CONTEXT-001 §6.2 / D-15）
    //
    // 在**提交时**从 `TaskContext` 冻结，不由 Store 或 UI 决定。三个字段一起
    // 才有意义：`test_item_id` 是稳定身份，`test_item_name` 是当时的显示名
    // （改名后历史仍显示旧名），`test_item_snapshot_id` 指向不可变快照。
    /// 稳定 `TestItemId`；空 = 历史/导入行等无来源的结果（显示 `Legacy/Unknown`）。
    std::string test_item_id;
    /// 入口时点的显示名快照。
    std::string test_item_name;
    /// 项目快照主键（v2 `test_item_snapshots.snapshot_id`）；空 = 无快照。
    std::string test_item_snapshot_id;
    /// 操作者**提交时**的 id 快照（D-15）。空 = 无人登录/历史行。
    std::string actor_id;

    // 算子与引擎
    OperatorId op_id;
    std::string op_version;
    ParameterSet parameters;
    std::string engine_id;
    std::string engine_version;

    /// 结果缓存键（S2，schema v5）。空 = 这一行不参与缓存。
    /// 从 `AnalysisRequest::cache_key` 透传，最终落到 `results.cache_key`。
    std::string cache_key;

    // 环境
    std::string app_version;
    std::string platform;
    std::string arch;

    // 输出
    std::vector<OutputDesc> outputs;

    // 质量与诊断
    QualityLevel quality = QualityLevel::kExperimental;
    std::string quality_note; // "downgraded: 降采样 2×" 之类
    std::vector<Diagnostic> diagnostics;

    // 时间与资源
    std::int64_t started_unix_ms = 0;
    std::int64_t finished_unix_ms = 0;
    std::uint64_t elapsed_ms = 0;
    std::uint64_t plan_peak_bytes = 0; // 估算（engine.plan）
    std::uint64_t rss_peak_bytes = 0; // 实测（S2 才有）

    // 终态（与 TaskManager 提交的状态必须一致；不一致即协议违规）
    TaskState terminal_state = TaskState::kCreated;
    std::string terminal_reason;

    /// 落盘状态（§8.7 / B8）。默认 `kPending`：**刚组装出来的结果一定还没落盘**。
    /// 默认成 `kCommitted` 会让"没写盘"看起来像"写好了"——F-25 的幽灵成功。
    PersistenceState persistence = PersistenceState::kPending;

    /// 归档状态（SC-10 ③ / ADR-P5-B）。**与 `terminal_state` 正交**：
    /// 归档失败不改变"分析成功"这个事实，只是让 UI 能显示"未归档"。
    /// 默认 `kNotRequired`——没走归档路径时如实说"不需要"，不是"成功"。
    ArchiveState archive_state = ArchiveState::kNotRequired;

    /// 重算指向（SC-03 ④ / §8.6）。显式回补产生新结果时指向被重算的旧结果。
    /// **不得**据此覆盖旧记录：旧结果仍在可查询集合里（版本共存）。
    /// 空 = 首次运行。
    std::optional<ResultId> recomputed_of;

    /// 账本记账口径（§6.7）：只统计各输出 payload 的 `capacity() × 8`。
    /// 用 `capacity` 而不是 `size`：容器实际占的内存是 capacity。
    std::uint64_t byte_size() const;

    bool has_payload() const { return !outputs.empty(); }
};

/// A.0 的 `Result`（§10.11 伪代码里的 `return Result{...}`）。
using Result = AnalysisResult;

} // namespace application
} // namespace dva
