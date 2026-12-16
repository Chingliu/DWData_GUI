// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// G4：把 P5 的终态事件从**发布线程**投递到 **GUI 线程**（P6 T-VIEW-019）
//
// ## 为什么必须有这一层
//
// `IEventSubscriber::on_event` 在**发布线程**回调（P5 的 scheduler/worker）。
// 如果直接在里面调 `IPlotHost::set_spec`，就是跨线程碰 `QWidget` ——
// **随机崩溃，不是必崩**，测试机跑一百次不崩、现场一崩就是"偶发"。
//
// 设计 §9.2 的 T-1 只声明"必须在 GUI 线程调"，**不负责保证**；
// 保证是调用方（`apps/`）的事。所以这一层落在 `apps/`，`src/ui` 保持零 QObject。
//
// ## 为什么用信号槽而不是 std::function 回调
//
// queued connection 白送一条 §9.3.3 用例 4 需要的语义：
// **接收者被销毁后，排队中的调用被 Qt 安全丢弃**。
// "任务未结束时销毁页面 → 结果到达后不产生任何 UI 操作"——手工回调要自己判活。
//
// ## 两个必须遵守的细节
//
// 1. **跨线程只传 `result_id`，不传 `PlotSpec`**：后者含裸指针与 `shared_ptr`，
//    queued connection 会**拷贝**参数，语义会变。传 id，让 GUI 线程自己
//    `acquire()`（G1 句柄），保活也发生在 GUI 线程。
// 2. **显式 `Qt::QueuedConnection`**：auto-connection 判的是"发射时所在线程 vs
//    接收者线程"，若本对象恰在 worker 线程创建，会判成 Direct —— 等于没做。

#pragma once

#include "dva/application/EventBus.h"

#include <QObject>

#include <cstdint>
#include <functional>
#include <vector>

namespace dva {
namespace app {

/// 把终态事件转成 Qt 信号。**本对象创建在 GUI 线程**（通常由页面持有）。
class PlotEventBridge : public QObject, public application::IEventSubscriber
{
    Q_OBJECT
public:
    explicit PlotEventBridge(QObject *parent = nullptr) : QObject(parent) {}

    /// 在**发布线程**被调。这里**只投递、不做活**——
    /// 一旦在这里 `acquire`/`build`/`set_spec`，就等于把耗时和线程问题一起搬进来。
    void on_event(const application::TerminalEvent &ev) override;

    /// 追平查询：P6 不需要（页面是"结果到了就画"，没有断线重连语义）。
    /// 返回空表示"没有历史可追"——注册时那次空查会因此通过。
    std::vector<application::TerminalEvent> query_terminal_since(std::uint64_t seq) override;

    /// 订阅者身份。P6 只有一个订阅者（当前页面），用固定 id 就够；
    /// 多页面时由 P9 分配（`SubscriberId` 由总线发，不由订阅者自选）。
    application::SubscriberId id() const override { return 1; }

signals:
    /// **只带 id**。槽在 GUI 线程执行。
    void result_ready(quint64 task_id, quint64 result_id);
};

/// 不用 moc 的一次性投递（P9 若只需要"这一条结果，画出来"）。
///
/// 与 `PlotEventBridge` 的分工：这个是**一次性**（投一次就完），
/// 那个是**长期订阅**（页面活着就一直收）。一次性场景不需要 Q_OBJECT。
void post_result_to_gui(QObject *receiver, quint64 task_id, quint64 result_id,
                        std::function<void(quint64, quint64)> fn);

} // namespace app
} // namespace dva
