// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `BatchTerminalPump` 的实现。见头文件的"为什么必须有这一层"。

#include "batch_terminal_pump.h"

#include <optional>
#include <utility>

namespace dva {
namespace app {

BatchTerminalPump::BatchTerminalPump(application::EventBus &bus,
                                     application::BatchCoordinator &batches,
                                     application::TaskManager &tasks,
                                     application::SubscriberId id)
    : bus_(bus), batches_(batches), tasks_(tasks), id_(id)
{
}

void BatchTerminalPump::on_event(const application::TerminalEvent &ev)
{
    // 具体原因（引擎原文 / 异常 `what()`）只在 `TaskView` 里，终态事件只带
    // 稳定码。**不能省这一步**：`child_failures[].error_message` 是用户看到的
    // 唯一一句人话，省掉之后全部退化成"子任务执行失败"。
    std::string message;
    if (const std::optional<application::TaskView> view = tasks_.view(ev.task_id)) {
        message = view->error_message;
    }
    // 非批次任务（离线闭环的交互任务）也走同一条总线：协调器自己会忽略
    // 不属于任何批次的 tid，所以这里不必先判"是不是批次的"。
    batches_.on_child_terminal(ev.task_id, ev.state, ev.reason, std::move(message));
}

std::vector<application::TerminalEvent> BatchTerminalPump::query_terminal_since(std::uint64_t seq)
{
    return bus_.query_terminal_since(seq);
}

} // namespace app
} // namespace dva
