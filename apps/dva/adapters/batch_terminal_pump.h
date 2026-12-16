// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 批次终态的**唯一泵**：`EventBus` 的终态事件 → `BatchCoordinator::on_child_terminal`
//
// ## 为什么必须有这一层
//
// `BatchCoordinator` 不拥有子任务生命周期（它的头注释写得很明确：终态由调用方
// 喂进来）。而"谁喂"在 S2 之前没有答案——`TaskManager` 只把终态写进
// `EventBus`（`TaskManager.cpp:351`），**没有任何订阅者**。于是批次会永远停在
// `kRunning`：`succeeded + failed + cancelled == accepted` 永远不成立。
//
// 症状不是崩，而是"在线分析页显示 0 个完成"——一个看起来像"还没跑完"的死局。
//
// ## 为什么不是 `PlotEventBridge`
//
// 那个是给 GUI 用的（Qt 信号 + 只关心 `result_id`）。批次计数不需要 Qt，
// 也不该被页面生命周期牵着走：页面关掉之后批次仍然要收敛。
//
// ## 线程
//
// `on_event` 在 EventBus 的**投递线程**上被调用（总线保证单线程回调）。
// `on_child_terminal` 内部有锁；`tasks_.view()` 也有锁，两者不嵌套，
// 不会与 `commit_terminal`（持 `TaskManager::mu_` 时 `emit_terminal`）成环。

#pragma once

#include "dva/application/BatchCoordinator.h"
#include "dva/application/EventBus.h"
#include "dva/application/TaskManager.h"

#include <cstdint>
#include <string>
#include <vector>

namespace dva {
namespace app {

class BatchTerminalPump final : public application::IEventSubscriber
{
public:
    /// `bus` / `batches` / `tasks` 都是**引用**：装配方保证它们活得比泵久
    /// （`main.cpp` 里三者同在 `run_shell` 的作用域，且总线在退出前显式 `stop()`）。
    BatchTerminalPump(application::EventBus &bus, application::BatchCoordinator &batches,
                      application::TaskManager &tasks, application::SubscriberId id = 2);

    void on_event(const application::TerminalEvent &ev) override;

    /// 追平：转发给总线自己的历史表。**返回空会被注册拒掉**
    /// （`register_subscriber` 会空查一次，`EventBus` 的 §9.5.1 规则 3）。
    std::vector<application::TerminalEvent> query_terminal_since(std::uint64_t seq) override;

    application::SubscriberId id() const override { return id_; }

private:
    application::EventBus &bus_;
    application::BatchCoordinator &batches_;
    application::TaskManager &tasks_;
    application::SubscriberId id_ = 2;
};

} // namespace app
} // namespace dva
