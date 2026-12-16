// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 任务状态机（P5-S1-02，对应 P5 详细设计 §5.1 / §5.2 / §5.4、A.5）
//
// 轻量、显式、集中式：**纯函数** `transition()`，无副作用、无锁、无日志。
// 不引入第三方状态机库（§5.2 明写；重新评估条件见 v1.0 §4.8）。
//
// 为什么必须是纯函数：终态唯一性（I-01）是全局约束，而"各模块自己赋值状态"
// 是旧系统 `DataAnalyseFlag` 永久死锁与 `currentTestItemIndex` 竞态的根因。
// 纯函数意味着**唯一**的转换判据只有一处，可以 8×7 全矩阵穷举测试；
// 一旦引入副作用（写日志/发事件），测试就必须构造环境，矩阵也就测不全了。
//
// 一条容易写错的规则（§5.4）：`Running → CancelRequested` **不是**无条件合法。
// 它要求"运行时能力已证明可取消且后端接受"。本函数只管**表**，能力判定在
// `TaskManager::request_cancel()` 里先做——所以直接调 `transition(Running,
// kRequestCancel)` 会得到 ok=true，这是**刻意的**：表就是表，判据分层。

#pragma once

#include <cstdint>
#include <string_view>

namespace dva {
namespace application {

/// 八个任务状态（§5.1）。`PartiallySucceeded` **不在**这里——它只属于批次（§3.3）。
enum class TaskState : std::uint8_t {
    kCreated = 0, // 记录已建，未入队
    kQueued = 1, // 已接受，等资源
    kRunning = 2, // 执行器已开始
    kCancelRequested = 3, // 取消已被后端接受
    kSucceeded = 4, // 输出验证通过且已发布
    kFailed = 5, // 执行/验证失败，已清理或已隔离
    kCancelled = 6, // 执行停止且清理完成
    kTimedOut = 7, // 超时处置完成，执行不再失控
};

inline constexpr std::size_t kTaskStateCount = 8;

const char *to_string(TaskState state) noexcept;

/// 终态判定（I-01 / I-02 的唯一依据）。**终态不可逆**。
bool is_terminal(TaskState state) noexcept;

/// 七个事件（§5.2）。`kCancelConfirmed` 而不是 `kCancel`：取消请求不是终态，
/// 只有后端确认停止、清理完成才进 `Cancelled`（I-04）。
enum class TaskEvent : std::uint8_t {
    kEnqueue = 0,
    kStart = 1,
    kRequestCancel = 2,
    kExecutionSucceeded = 3,
    kExecutionFailed = 4,
    kCancelConfirmed = 5,
    kTimeout = 6,
};

inline constexpr std::size_t kTaskEventCount = 7;

const char *to_string(TaskEvent event) noexcept;

/// 转换结果。`reason` 在 `ok == false` 时必非空，且是**稳定短码**——
/// 测试按码断言，不按中文文案断言（文案会改，码不会）。
struct TransitionResult
{
    bool ok = false;
    TaskState next = TaskState::kCreated;
    std::string_view reason; // "illegal_transition" | "already_terminal"
};

/// 纯函数：`(当前状态, 事件) → 下一状态 | 拒绝`。
///
/// 14 条合法转换（§5.1 + §5.4）：
///   Created  --kEnqueue-->          Queued
///   Created  --kExecutionFailed-->  Failed
///   Created  --kCancelConfirmed-->  Cancelled
///   Queued   --kStart-->            Running
///   Queued   --kCancelConfirmed-->  Cancelled
///   Queued   --kExecutionFailed-->  Failed
///   Running  --kRequestCancel-->    CancelRequested
///   Running  --kExecutionSucceeded->Succeeded
///   Running  --kExecutionFailed-->  Failed
///   Running  --kTimeout-->          TimedOut
///   CancelRequested --kCancelConfirmed--> Cancelled
///   CancelRequested --kExecutionSucceeded-> Succeeded
///   CancelRequested --kExecutionFailed-->  Failed
///   CancelRequested --kTimeout-->          TimedOut
///
/// 其余 42 种组合一律拒绝。**未列出的转换一律拒绝**（§5.4 末句）。
TransitionResult transition(TaskState current, TaskEvent event) noexcept;

/// 从目标状态反推它由哪个事件达成（`commit_terminal` 用）。
/// 终态之外的入参返回 `kEnqueue`（调用方必须先判终态）。
TaskEvent event_for_terminal(TaskState terminal) noexcept;

} // namespace application
} // namespace dva
