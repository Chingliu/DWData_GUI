// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 批次（P5-S0-10，对应 P5 详细设计 §3.3 / §3.3.1 / ADR-P5-A）
//
// 旧系统只有一个 bool 表示整体成功/失败，无法表达"35 项里 3 项失败"，用户看不出
// 哪几项没算，P9 的"结果记录"页也无法定位缺失项。批次因此是**一等对象**。
//
// 计数不变式（必须逐条断言，§3.3.1）：
//   accepted + rejected + skipped == planned
//   succeeded + failed + cancelled <= accepted
//   完成条件 = disposed() && succeeded + failed + cancelled == accepted

#pragma once

#include "dva/application/Feature.h"
#include "dva/application/Types.h"

#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace dva {
namespace application {

/// 一个子任务的失败记录（SC-04b）。
///
/// 为什么不能只留 `first_error_code`：SC-04b 要求"3 项失败**各有独立诊断**"，
/// 而一个"第一个错误码"说不出另外两项为什么没算出来。旧系统只有一个 bool，
/// 所以用户永远看不出"35 项里是哪 3 项没算"——这正是批次要解决的第一个问题。
struct ChildFailure
{
    TaskId task_id = 0;
    ChannelId channel = 0;
    FeatureId feature;
    std::string op_id;
    std::string error_code; // 稳定码
    std::string error_message; // 面向用户的中文原因
};

enum class BatchPolicy {
    kBestEffort = 0,
    kFailFast = 1,
};

/// 批次状态是**枚举**，不是 `BatchOutcome` 的字段语义（v2.0 曾同名冲突，A.0 已拆）。
enum class BatchState {
    kRunning = 0,
    kSucceeded = 1,
    kPartiallySucceeded = 2,
    kFailed = 3,
    kCancelled = 4,
};

/// 每个计划项的分析窗口（**整批共用**）。
///
/// ## 为什么窗口是批次属性，不是单项属性
///
/// 旧系统在线特征分析对"通道 × 特征"用的是**同一个窗口**：先按百分比截取，
/// 再 `Take(50000)`（`FormRTA.cs:482-501`）。把窗口放到单项上会让"同一批里
/// 两个特征算的是不同区间"成为可能，而那种结果无法对账——用户看到的两条趋势
/// 曲线横轴一样、实际样本范围不同。
///
/// ## 它不是"按点数切块"
///
/// 切块是**一个计划项拆成 N 个子任务**再按合并策略收敛（`INGEST-PIPELINE-DESIGN`
/// §13.4.1：需要目录声明 `chunkable` 与合并策略，本期不做）。这里只是给
/// 每个计划项**选一个窗口**，计划项数不变、结果条数不变。
///
/// ## 窗口是显式的，不是静默截断
///
/// `max_points > 0` 时，被截掉的长度会落进结果的 `InputRange::original_count`，
/// 于是"这次只分析了前 5 万点"是**可查的事实**，而不是界面上看不出来的猜测。
struct BatchWindow
{
    std::uint64_t start = 0;
    /// 0 = 到通道末尾；>0 = 最多取这么多点。**通道更短时取通道长度**——
    /// 让 `resolve_range` 去拒"请求 50000 但只剩 3000"会把短通道整批拒掉，
    /// 而短通道本身是合法的输入。
    std::uint64_t max_points = 0;
};

struct BatchPlan
{
    BatchId batch_id = 0; // 由 M6 分配
    std::string label_zh; // "项目X · 通道0 · 35 项特征"
    TestRunId run = 0;
    std::vector<ChannelId> channels; // 空 = 全部"有效"通道
    std::uint32_t test_item_index = 0; // 项目快照（解析时冻结，不用 UI 当前值）
    std::vector<std::uint32_t> feature_ids; // 1..35 的子集（来自 FeaturePolicy）
    ParameterSet common_params; // fs / l / n 等
    BatchPolicy policy = BatchPolicy::kBestEffort;
    std::chrono::milliseconds per_task_timeout{ 0 }; // 0 = 用 §7.3 默认
    /// 用哪个引擎（插件 manifest id，例如 `org.dva.engine.m2c`）。空 = 不指定，
    /// 由任务记录的默认值兜底。
    ///
    /// 为什么由计划带下来：`AnalysisRequest::engine_id` 的注释写明"执行器不该承担
    /// 选引擎"，而协调器是**组请求的那一方**。不填的后果不是"用默认引擎"，而是
    /// 门面按空 id 找不到插件 → 每个子任务 `no_lease`（实测：60 项全失败，
    /// 而错误码看起来像引擎坏了）。
    std::string engine_id;
    /// 分析窗口。默认全通道（与 P5 冻结时的行为一致）。
    BatchWindow window;
};

struct BatchOutcome
{
    BatchId id = 0;
    /// 计划的中文标签（"项目 3 · 20 项特征"）。从 `BatchPlan` 带过来。
    ///
    /// 为什么进 outcome 而不是让页面再查一次 plan：`BatchCoordinator` 只对外
    /// 暴露 outcome（`find()`），没有"按 id 取 plan"的接口；页面为了一个标题
    /// 去要 plan，等于把内部记录结构再开一个洞。
    std::string label_zh;
    BatchState state = BatchState::kRunning;
    std::uint32_t planned = 0; // 提交前算定，批次生命周期内不变
    std::uint32_t accepted = 0;
    std::uint32_t succeeded = 0;
    std::uint32_t failed = 0;
    std::uint32_t cancelled = 0;
    std::uint32_t rejected = 0; // 提交时被拒（能力/区间/资源/队列满）
    std::uint32_t skipped = 0; // 因 fail-fast 或批次取消而**从未提交**
    std::vector<TaskId> children;
    std::vector<TaskId> failed_tasks; // 供 UI 单独重试
    /// 逐项失败原因（SC-04b）。与 `failed_tasks` 一一对应，顺序即失败发生顺序。
    std::vector<ChildFailure> child_failures;
    std::string first_error_code;
    std::string first_error_message;
    std::optional<BatchId> retry_of;

    /// accepted + rejected + skipped == planned
    bool disposed() const noexcept;
    bool all_succeeded() const noexcept;

    /// **全被拒**：一个都没跑起来（队列满/能力不足/区间非法）。
    ///
    /// 与"跑了但都失败"必须分开（F-35）。两者终态都是 `kFailed`，但排障方向
    /// 完全相反：前者该去改配置/等队列，后者该去看算子。混成一个 `Failed`
    /// 会让用户点开一个永远修不好的方向。
    bool all_rejected() const noexcept;

    /// 终态判定（§3.3.1 的顺序即优先级：先看"有没有被叫停"，再看"结果好不好"）。
    /// 只做纯函数推导，不改本结构体。
    BatchState finalize(bool cancel_requested) const noexcept;
};

} // namespace application
} // namespace dva
