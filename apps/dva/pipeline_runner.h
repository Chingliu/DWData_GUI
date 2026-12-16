// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `ITaskRunner` 的生产实现（S2）：把 `ExecutionTask` 变成一次真实的算子调用 +
// 可追溯结果。
//
// ## 它补的是哪个洞
//
// 在它之前，`Scheduler` 的执行器是 `NoopRunner`（什么都不做），所以
// **没有任何任务会被执行**——而 `Scheduler`/`TaskManager`/`ResultAssembler`
// 全都写完了、单测全绿。缺的就是这一个"把四段接起来"的类：
//
//     ExecutionTask → 取样本 + 区间 → M10 执行 → M11 组装 → 结果入 store
//
// ## 为什么 `ExecutionTask` 要带 `input_refs`
//
// `ResultAssembler` 要 `ValidationContext`（`test_run_id` / `channel_id` /
// `ranges` / `input_source`），而 `ITaskRunner` 只拿到 `ExecutionTask`。
// 这些字段的**唯一来源**是提交时的 `AnalysisRequest::inputs`，所以必须由
// `TaskManager::snapshot()` 带出来（ADR-0041）。旁表（`tid → ctx`）是第二个
// 事实源：重试、重放、跨进程恢复都会错配，而错配的后果是"结果标着 A 文件
// A 通道，实际算的是 B"。
//
// ## 样本从哪里来
//
// `ExecutionTask.inputs` 是**样本本身**（S1 的深拷贝形态），由本类从
// `IRunRepository` 按 `input_refs` 切出来。这样 `TaskManager` 不需要认识
// 数据集，执行器也不需要认识请求。

#pragma once

#include "adapters/op_catalog.h"
#include "engine_capabilities.h"

#include "dva/application/Range.h"
#include "dva/application/ResultAssembler.h"
#include "dva/application/RunRepository.h"
#include "dva/application/Scheduler.h"
#include "dva/application/Types.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/EngineFacade.h"
#include "dva/application/ports/OpCatalog.h"
#include "dva/application/ports/ResultStore.h"

#include <string>

namespace dva {
namespace app {

class PipelineRunner final : public application::ITaskRunner
{
public:
    struct Deps
    {
        OpCatalogAdapter *catalog = nullptr;
        application::IRunRepository *runs = nullptr;
        application::ResultAssembler *assembler = nullptr;
        /// 引擎门面（端口）。**要传串行化过的那个**（`SerialEngineFacade`）：
        /// `engine.plan` 与 `invoke` 是同一份"不可并发"的约束。
        application::IEngineFacade *engine = nullptr;
        application::IResultStore *store = nullptr;
        application::IClock *clock = nullptr;
        EngineCapabilities *caps = nullptr;
    };

    explicit PipelineRunner(Deps deps);

    /// **不抛异常**（`ITaskRunner` 允许抛，但这里选择不抛：失败有稳定码）。
    application::RunnerOutcome run(const application::ExecutionTask &task) override;

private:
    application::RunnerOutcome run_impl(const application::ExecutionTask &task);

    Deps s_;
};

} // namespace app
} // namespace dva
