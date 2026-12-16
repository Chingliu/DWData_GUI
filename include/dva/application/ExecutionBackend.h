// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// M10 执行后端（P5-S2-05，对应 §10.10、F-16、A.7.5）
//
// ## 它只做四件事
//
//   1. **取租约**，并持有到调用结束（`LeaseGuard`）；
//   2. 按 `output_elements` 把输出容量交给后端；
//   3. 调一次，把 ABI 状态码经 `map_engine_status()` 变成稳定短码；
//   4. 在**调用点实测** `fed_counts`。
//
// 它**不**改任务状态（§10.10 后置条件），**不**校验输出（那是 M11），
// **不**裁剪输入（M5 已经按 `InputPolicy` 裁过；再裁一次就是两套裁剪规则，
// 而"实际喂入"与"声明分析"必然分叉）。
//
// ## `fed_counts` 为什么必须在这里测
//
// 终审 FIX-13c：v2.2 写 `fed_counts: task.fed_counts()`，那是**请求**点数。
// M11 的第 ⑧ 项断言是"`input_range.analysed_count` == 实际喂入点数"，
// 若两边都取请求值，这条断言就是拿请求值校请求值——**永远通过**，正是它要防的假账。
// 唯一知道真实入参长度的人是执行方，所以只在这里测，且测的是**交给后端的那一份**
// `args`，不是 `task.inputs` 这个名字。
//
// ## 租约为什么要单独一个 RAII
//
// 租约是"插件不会被 `dlclose`"的唯一保证。手写 `acquire`/`release` 配对，
// 一旦中间有个 `return`（错误码分支有三个）就会漏——而漏掉的症状是
// "插件永远处于 DRAINING、再也卸不掉"，或者更糟：插件被卸了而调用还在跑。
// 这不是理论：P1 的 UAF 就是这么来的（函数表指针在 `vector` 扩容后悬垂）。

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "dva/application/Result.h"
#include "dva/application/TaskManager.h"
#include "dva/application/Types.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DiagnosticsSink.h"
#include "dva/application/ports/EngineFacade.h"
#include "dva/application/ports/ThreadProbe.h"
#include "dva/domain/AnalysisTask.h"

namespace dva {
namespace application {

struct IBackendGate;

/// M10 的输出（§10.10 的 `Candidate`）。
///
/// `outputs` 是**原始载荷**，没有经过任何校验——所以它叫候选，不叫结果。
/// M11 是唯一能把它变成 `AnalysisResult` 的模块。
struct Candidate
{
    std::vector<OutputDesc> outputs;
    std::vector<Diagnostic> diagnostics;
    /// ★ 每一路**实际喂给后端**的点数（FIX-13c）。下标与 `task.inputs` 对齐。
    std::vector<std::uint64_t> fed_counts;
    std::uint64_t elapsed_ms = 0;
};

/// M10 的失败（§10.10 的 `ExecutionFailure`）。
///
/// `code` 是稳定短码，取值来自 `map_engine_status()` 的 `code`，
/// 外加两个本层产生的：`no_lease`（取不到租约）与 `output_count_mismatch`
/// （后端返回的路数与请求的不一致——那是插件违约，不是用户参数错）。
struct ExecutionFailure
{
    std::string code = "internal_error";
    std::string message;

    /// **只有 `no_lease` 可重试**（插件正在加载/排空，等一会可能就好）。
    /// 其余一律不可重试：参数错、ABI 错、形状错重试一万次结果一样，
    /// 而把它们标成可重试会让上层写出"重试三次再报错"的循环——
    /// 用户看到的仍然是失败，只是慢了 3 倍。
    bool retryable() const noexcept;
};

struct ExecutionOutcome
{
    bool ok = false;
    Candidate candidate;
    ExecutionFailure failure;

    bool is_success() const noexcept { return ok; }
};

class ExecutionBackend
{
public:
    /// 三个依赖都可为空：
    ///   - `probe` 为空 = 不做 N-01 的线程断言（生产装配必须给）；
    ///   - `diag` 为空 = 不记诊断；
    ///   - `clock` 为空 = `elapsed_ms` 用后端自报的值。
    ExecutionBackend(IEngineFacade &engine, IClock *clock = nullptr, IThreadProbe *probe = nullptr,
                     IDiagnosticsSink *diag = nullptr, IBackendGate *gate = nullptr);

    /// 执行一次。
    ///
    /// `output_elements` 是每路输出的元素容量（`engine.plan` 给出）。给空或给短，
    /// 则缺的那几路按"第一路输入长度"作为提示并记 `output_capacity_guessed`
    /// 诊断——**猜容量**和**静默截断**是同一类错误的两个方向，所以必须留痕。
    /// `output_names` 是目录声明的输出语义名，与 `output_elements` 同序。只用于
    /// 填 `OutputDesc::semantic_id`；缺席时保持为空（旧 fixture 的行为不变）。
    ExecutionOutcome execute(const ExecutionTask &task, const domain::OpSpecView &spec,
                             const std::vector<std::uint64_t> &output_elements = {},
                             const std::vector<std::string> *output_names = nullptr);

    /// 上一次调用持有的租约是否已归还（诊断与断言用）。正常情况下恒为 `false`：
    /// 返回 `true` 说明 `LeaseGuard` 没生效，插件可能已被卸载。
    bool lease_leaked() const noexcept { return lease_leaked_; }

    /// 租约持有时长内的观测：调用期间是否真的持有租约（F-16 第二半）。
    /// `invoke_calls` 只在**持有租约**的情况下才会自增。
    std::uint64_t invoke_calls() const noexcept { return invoke_calls_; }
    std::uint64_t invoke_without_lease() const noexcept { return invoke_without_lease_; }

private:
    IEngineFacade &engine_;
    IClock *clock_ = nullptr;
    IThreadProbe *probe_ = nullptr;
    IDiagnosticsSink *diag_ = nullptr;
    /// 在途计数门（可空）。为空时"非线程安全算子的在途数"无人记账——
    /// 那是**装配缺陷**，不是可选优化：`SerialEngineFacade` 只保证不并发，
    /// 没有它就无法回答"此刻有几个在跑"。
    IBackendGate *gate_ = nullptr;

    bool lease_leaked_ = false;
    std::uint64_t invoke_calls_ = 0;
    std::uint64_t invoke_without_lease_ = 0;
};

} // namespace application
} // namespace dva
