// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 分析请求（P5-S0-10，对应 P5 详细设计 §4.1）
//
// `inputs` 是**向量**：`plot.orbit` 要 x+y 两路、`spectrum.order.variable` 要
// data+rpm，单 `channel_id` 表达不了轴心轨迹（B6）。但 P4 的 I-1 要求同一
// `TestRun`，跨 run 的组合只能走 `ComparisonPlan`（ADR-P5-F）。

#pragma once

#include "dva/application/Range.h"
#include "dva/application/Types.h"
#include "dva/domain/Diagnostic.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace dva {
namespace application {

struct InputRef
{
    TestRunId run = 0;
    ChannelId channel = 0;
    std::uint64_t start = 0; // 起始样本下标（含）
    std::uint64_t count = 0; // 0 = 到通道末尾（语义由 resolve_range 唯一解释）
};

struct RequestOptions
{
    std::uint32_t timeout_ms = 0; // 0 = 由 §7.3 默认
    std::uint8_t priority = 1; // 1 交互 / 2 批量 / 3 后台
    InputPolicy input_policy = InputPolicy::kRejectIfExceeds;
    bool require_cancellable = false; // true 时对不可取消算子直接拒绝
    std::optional<BatchId> batch;
};

struct AnalysisRequest
{
    RequestId request_id = 0;
    std::vector<InputRef> inputs; // 1..N；P4 I-1 要求同一 TestRun
    OperatorId operator_id;
    ParameterSet parameters;
    RequestOptions options;

    /// 由哪个引擎执行（插件 manifest id，例如 `org.dva.engine.m2c`）。空 = 用任务默认。
    ///
    /// 为什么放在请求里而不是执行器里：执行器（`PipelineRunner`）是**唯一**的派发点，
    /// 它不该同时承担"选哪个引擎"——那是 `EngineRouter` 的职权，而路由需要用户配置
    /// （离线/在线各自的引擎）。执行器若自己选，就等于在第二个地方复制了一份选择逻辑，
    /// 两份迟早分叉，症状是"同一个算子两个页面用不同引擎算"。
    ///
    /// 代价是请求体里多一个字段；收益是"结果里记的引擎"与"实际用的引擎"同源。
    std::string engine_id;

    /// 请求级诊断：**调用方已经知道、且必须出现在结果里**的事实。
    ///
    /// 唯一的使用场景是引擎路由的回退说明（"你选了 MCR，但这个算子 MCR 没实现，
    /// 实际用的是 m2c"）。不放这里的话，改成"提交后等终态"之后这条信息就丢了：
    /// 组装上下文由执行器建，执行器不知道路由为什么回退。
    std::vector<domain::Diagnostic> diagnostics;

    /// 结果缓存键（S2）。空 = 这一路不参与缓存。
    ///
    /// 由**调用方**用 `application::build_cache_key()` 算好再提交：键需要
    /// `identity_key` 与"守卫后的 `l`"这类提交侧才知道的东西，执行器与 store
    /// 都反推不出来。它随请求走到底，最终落到 `results.cache_key` 列。
    std::string cache_key;
};

} // namespace application
} // namespace dva
