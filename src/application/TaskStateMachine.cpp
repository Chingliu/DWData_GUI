// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 任务状态机实现（P5-S1-02，§5.1 / §5.4）
//
// 这张表就是全部规则。**不要**在这里加"顺手放宽一下"的分支：
// 8 态 × 7 事件 = 56 种组合，测试穷举全部 56 种，多一条少一条都会立刻显形
// （`tests/p5/task_manager_test.cpp` 的矩阵用例）。

#include "dva/application/TaskStateMachine.h"

namespace dva {
namespace application {

const char *to_string(TaskState state) noexcept
{
    switch (state) {
    case TaskState::kCreated:
        return "Created";
    case TaskState::kQueued:
        return "Queued";
    case TaskState::kRunning:
        return "Running";
    case TaskState::kCancelRequested:
        return "CancelRequested";
    case TaskState::kSucceeded:
        return "Succeeded";
    case TaskState::kFailed:
        return "Failed";
    case TaskState::kCancelled:
        return "Cancelled";
    case TaskState::kTimedOut:
        return "TimedOut";
    }
    return "Unknown";
}

const char *to_string(TaskEvent event) noexcept
{
    switch (event) {
    case TaskEvent::kEnqueue:
        return "Enqueue";
    case TaskEvent::kStart:
        return "Start";
    case TaskEvent::kRequestCancel:
        return "RequestCancel";
    case TaskEvent::kExecutionSucceeded:
        return "ExecutionSucceeded";
    case TaskEvent::kExecutionFailed:
        return "ExecutionFailed";
    case TaskEvent::kCancelConfirmed:
        return "CancelConfirmed";
    case TaskEvent::kTimeout:
        return "Timeout";
    }
    return "Unknown";
}

bool is_terminal(TaskState state) noexcept
{
    switch (state) {
    case TaskState::kSucceeded:
    case TaskState::kFailed:
    case TaskState::kCancelled:
    case TaskState::kTimedOut:
        return true;
    case TaskState::kCreated:
    case TaskState::kQueued:
    case TaskState::kRunning:
    case TaskState::kCancelRequested:
        return false;
    }
    return false;
}

TransitionResult transition(TaskState current, TaskEvent event) noexcept
{
    // 终态不可逆（I-02）：任何事件都不接受。这里**必须**先判，
    // 否则 `Succeeded --kExecutionFailed--> Failed` 会从下面的表里被误配到。
    if (is_terminal(current)) {
        return TransitionResult{ false, current, "already_terminal" };
    }

    switch (current) {
    case TaskState::kCreated:
        switch (event) {
        case TaskEvent::kEnqueue:
            return TransitionResult{ true, TaskState::kQueued, "" };
        case TaskEvent::kExecutionFailed:
            return TransitionResult{ true, TaskState::kFailed, "" };
        case TaskEvent::kCancelConfirmed:
            // §7.5 第 3 步：未启动任务直接转 Cancelled（它们还没跑，无需"请求取消"）。
            return TransitionResult{ true, TaskState::kCancelled, "" };
        default:
            break;
        }
        break;

    case TaskState::kQueued:
        switch (event) {
        case TaskEvent::kStart:
            return TransitionResult{ true, TaskState::kRunning, "" };
        case TaskEvent::kCancelConfirmed:
            return TransitionResult{ true, TaskState::kCancelled, "" };
        case TaskEvent::kExecutionFailed:
            return TransitionResult{ true, TaskState::kFailed, "" };
        default:
            break;
        }
        break;

    case TaskState::kRunning:
        switch (event) {
        case TaskEvent::kRequestCancel:
            // 表层面无条件；能力判定在 TaskManager::request_cancel 里先做（§5.4）。
            return TransitionResult{ true, TaskState::kCancelRequested, "" };
        case TaskEvent::kExecutionSucceeded:
            return TransitionResult{ true, TaskState::kSucceeded, "" };
        case TaskEvent::kExecutionFailed:
            return TransitionResult{ true, TaskState::kFailed, "" };
        case TaskEvent::kTimeout:
            return TransitionResult{ true, TaskState::kTimedOut, "" };
        default:
            break;
        }
        break;

    case TaskState::kCancelRequested:
        switch (event) {
        case TaskEvent::kCancelConfirmed:
            return TransitionResult{ true, TaskState::kCancelled, "" };
        case TaskEvent::kExecutionSucceeded:
            // 取消请求已发但算子在确认前跑完了：**允许**成功（§8.7.1 交错 A）。
            // 谁先提交终态谁赢，另一个拿到 AlreadyTerminal。
            return TransitionResult{ true, TaskState::kSucceeded, "" };
        case TaskEvent::kExecutionFailed:
            return TransitionResult{ true, TaskState::kFailed, "" };
        case TaskEvent::kTimeout:
            return TransitionResult{ true, TaskState::kTimedOut, "" };
        default:
            break;
        }
        break;

    case TaskState::kSucceeded:
    case TaskState::kFailed:
    case TaskState::kCancelled:
    case TaskState::kTimedOut:
        break; // 已在函数入口拦掉，这里只为让 switch 完整
    }

    return TransitionResult{ false, current, "illegal_transition" };
}

TaskEvent event_for_terminal(TaskState terminal) noexcept
{
    switch (terminal) {
    case TaskState::kSucceeded:
        return TaskEvent::kExecutionSucceeded;
    case TaskState::kFailed:
        return TaskEvent::kExecutionFailed;
    case TaskState::kCancelled:
        return TaskEvent::kCancelConfirmed;
    case TaskState::kTimedOut:
        return TaskEvent::kTimeout;
    case TaskState::kCreated:
    case TaskState::kQueued:
    case TaskState::kRunning:
    case TaskState::kCancelRequested:
        break;
    }
    return TaskEvent::kEnqueue;
}

} // namespace application
} // namespace dva
