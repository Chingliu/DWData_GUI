// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 分析服务（P5-S2-04，对应 P5 详细设计 §10.5、§4.2.1、F-44、F-45、F-46、F-30）
//
// ## 它是唯一做提交校验的模块
//
// 八步校验按顺序执行，**每一步只回答一个问题**。把它们合并会造出"区间非法"
// 与"超能力上限"混报的情况——而这两件事的处置完全不同：前者是用户输入错
// （改参数即可），后者是算子能力不够（换算子或缩小范围）。F-46 断言的就是
// "不得混报"。
//
// ## 第 1 步**不得**解释 `count == 0`
//
// §10.5 的 R2 修复记录：v2.1 在第 1 步写了
// `if any(i.count == 0 && i.start != 0): return InvalidRequest("区间非法")`，
// 把"从 start 取到末尾"这个合法且最常用的写法直接拒掉。`count == 0` 的语义
// **只有** `resolve_range()` 有权解释（GATE-P5-19）。
//
// ## 第 5 步为什么是"预留"而不是"检查"
//
// v2.0 写的是 `if plan.peak_bytes > available_memory() * 0.6`。两个各需 600 MB
// 的任务在 1 GB 空闲时会**同时**通过（各看各的），而 600+600 已超 1 GB——
// 典型的 TOCTOU 超额接纳。所以走账本的原子预留（F-30）。

#pragma once

#include "dva/application/Request.h"
#include "dva/application/Resource.h"
#include "dva/application/RunRepository.h"
#include "dva/application/Scheduler.h"
#include "dva/application/TaskManager.h"
#include "dva/application/Types.h"
#include "dva/application/ports/DiagnosticsSink.h"
#include "dva/application/ports/OpCatalog.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace dva {
namespace application {

/// 后端容量门（§10.5 第 5 步的 `backend_at_capacity` / `may_wait`）。
///
/// S2 只定义了端口，实现由 S2-05 的 `M2cBackend` 提供（`thread_safe == false`
/// 的算子全局只能有 1 个在途调用）。不提供实现时传 nullptr，`backend_busy`
/// 分支不可达——**这是如实记录，不是"已实现"**。
struct IBackendGate
{
    virtual ~IBackendGate() = default;

    // ---- 准入侧（`submit()` 第 5 步）----
    virtual bool at_capacity(const std::string &op_id) const = 0;
    /// 满的时候要不要等。**必须带 `cls`**：优先级是任务的属性，请求体里没有它，
    /// 从 `request` 猜优先级必然猜错（交互与批量的请求可以长得一模一样）。
    virtual bool may_wait(const AnalysisRequest &request, TaskClass cls) const = 0;

    // ---- 计数侧（执行侧调用）----
    //
    // 为什么要放在同一个端口上：`at_capacity` 回答"现在满了吗"，而"现在"只能由
    // 执行侧记账得到。分成两个接口的话，第二个实现者一定会忘掉其中一个。
    //
    // **成对调用**：`enter` 之后必须 `leave`（含异常路径）。`ExecutionBackend`
    // 用 RAII 保证这一点，不靠手写配对。
    virtual void enter(const std::string &op_id) = 0;
    virtual void leave(const std::string &op_id) = 0;
    virtual std::size_t in_flight(const std::string &op_id) const = 0;
};

/// 提交成功后的任务描述（M10 用它准备输入）。
struct SubmittedTask
{
    TaskId tid = 0;
    TestRunId run = 0;
    std::vector<InputRange> ranges;
    domain::OpSpecView spec;
    OpCaps caps;
    std::uint64_t plan_peak_bytes = 0;
};

/// 提交结果：成功给 `SubmittedTask`，失败给 `SubmitError`。
/// 与 `IngestOutcome` 同理——**不靠返回类型兼表成功与失败**。
struct SubmitOutcome
{
    bool ok = false;
    SubmittedTask task;
    SubmitError error;

    bool is_success() const noexcept { return ok; }
};

class AnalysisService
{
public:
    /// `plan_peak` 是 `engine.plan` 的估算来源（P4 的 `engine.plan` op）。
    /// S2 用注入的函数：真实实现要经 bridge 调插件，那是适配器的事。
    /// 返回 0 表示"估算缺失"，**不得当 0 放过**（§10.5 的 diag.warn）。
    using PlanPeakFn = std::function<std::uint64_t(const domain::OpSpecView &spec,
                                                   const AnalysisRequest &request)>;

    AnalysisService(IRunRepository &repo, const IOpCatalog &catalog, TaskManager &tasks,
                    Scheduler &scheduler, ResourceLedger &ledger, IClock &clock,
                    IDiagnosticsSink *diag = nullptr, IBackendGate *gate = nullptr);

    void set_plan_peak(PlanPeakFn fn);

    /// 八步校验 + 建记录 + 入队。失败时**没有任何任务记录**（不允许"半个任务"）。
    SubmitOutcome submit(const AnalysisRequest &request, TaskClass cls);

    /// 最近的八步校验轨迹（诊断用）。每步一条，失败的那步带错误码。
    /// UI 要显示"为什么没提交"时读它，而不是去解析 `SubmitError.message_zh`。
    const std::vector<std::string> &trace() const noexcept { return trace_; }

private:
    SubmitError fail(const char *code, std::string message_zh, std::string detail = {});

    IRunRepository &repo_;
    const IOpCatalog &catalog_;
    TaskManager &tasks_;
    Scheduler &scheduler_;
    ResourceLedger &ledger_;
    IClock &clock_;
    IDiagnosticsSink *diag_ = nullptr;
    IBackendGate *gate_ = nullptr;
    PlanPeakFn plan_peak_;
    std::vector<std::string> trace_;
};

} // namespace application
} // namespace dva
