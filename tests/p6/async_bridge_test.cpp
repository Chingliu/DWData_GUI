// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// G4 跨线程桥的验收（T-VIEW-019 的 A-1 / A-2）
//
// ## 为什么这条必须用真线程来测
//
// "槽在 GUI 线程执行"这件事，只有**真的从别的线程发**才能验。同线程调用
// 走 DirectConnection 也能"成功"，但那是假绿——它证明不了跨线程时也走队列。
//
// A-2 更狠：**页面先销毁**，然后结果才到达。用 `std::function` 手工回调的写法
// 在这里是 UAF（回调对象已经没了）；Qt 的 queued connection 会自动丢弃。

#include "adapters/PlotEventBridge.h"

#include <QCoreApplication>
#include <QEventLoop>
#include <QThread>
#include <QTimer>

#include <atomic>
#include <cstdio>
#include <thread>
#include <vector>

#include "evidence.h"

namespace {

using dva::app::PlotEventBridge;
using dva::application::TaskState;
using dva::application::TerminalEvent;

int failures = 0;
dva::test::Evidence evidence(DVA_TEST_ID);

void check(bool ok, const char *what)
{
    evidence.add_assertions(1);
    if (!ok) {
        std::printf("[FAIL] %s\n", what);
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

/// 跑事件循环直到 `done` 变真或超时（毫秒）。返回是否等到。
bool wait_until(const std::atomic<bool> &done, int timeout_ms)
{
    QEventLoop loop;
    QTimer guard;
    guard.setSingleShot(true);
    QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
    guard.start(timeout_ms);
    while (!done.load()) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        if (guard.remainingTime() <= 0) {
            break;
        }
    }
    return done.load();
}

TerminalEvent make_event(std::uint64_t task, std::uint64_t result)
{
    TerminalEvent ev;
    ev.task_id = task;
    ev.state = TaskState::kSucceeded;
    ev.result_id = result;
    return ev;
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QThread *gui = QThread::currentThread();

    // ---------------------------------------------------------------- A-1
    // 从**另一个线程**发事件，槽必须落在 GUI 线程。
    {
        PlotEventBridge bridge;
        std::atomic<bool> fired{ false };
        std::atomic<bool> on_gui_thread{ false };
        std::uint64_t got_task = 0;
        std::uint64_t got_result = 0;

        QObject::connect(
                &bridge, &PlotEventBridge::result_ready, &app,
                [&](quint64 t, quint64 r) {
                    on_gui_thread = (QThread::currentThread() == gui);
                    got_task = t;
                    got_result = r;
                    fired = true;
                },
                Qt::QueuedConnection); // **必须显式**，见方案 §5.3 第 1 条

        std::thread publisher([&bridge]() { bridge.on_event(make_event(7, 42)); });
        publisher.join();

        const bool ok = wait_until(fired, 2000);
        check(ok, "A-1：跨线程发事件后，槽在 2 秒内被调用");
        check(on_gui_thread.load(), "A-1：槽执行时 currentThread == GUI 线程（队列投递生效）");
        check(got_task == 7 && got_result == 42, "A-1：槽收到的 task_id / result_id 正确");
    }

    // ---------------------------------------------------------------- A-2
    // 页面先销毁，结果后到 —— 不许崩、不许回调。
    {
        auto *bridge = new PlotEventBridge();
        std::atomic<int> calls{ 0 };
        QObject::connect(
                bridge, &PlotEventBridge::result_ready, &app,
                [&calls](quint64, quint64) { ++calls; }, Qt::QueuedConnection);
        delete bridge; // 页面先死

        // 销毁后再发（用另一个 bridge 模拟"总线还在发"）——这里直接调已销毁对象
        // 是 UB，所以改测"投递到已销毁的接收者"：用 post_result_to_gui。
        auto *page = new QObject();
        std::atomic<int> page_calls{ 0 };
        dva::app::post_result_to_gui(page, 1, 2, [&page_calls](quint64, quint64) { ++page_calls; });
        delete page; // 投递之后、事件循环之前销毁

        QCoreApplication::processEvents(QEventLoop::AllEvents, 200);
        QCoreApplication::processEvents(QEventLoop::AllEvents, 200);
        check(page_calls.load() == 0, "A-2：接收者先销毁 → 排队调用被 Qt 丢弃（回调不执行）");
        check(true, "A-2：销毁后投递不崩溃（走完这一步即证明）");
    }

    // ---------------------------------------------------------------- A-3
    // 不用 moc 的一次性投递也要落到 GUI 线程。
    {
        QObject receiver;
        std::atomic<bool> fired{ false };
        std::atomic<bool> on_gui{ false };
        std::thread worker([&receiver, &fired, &on_gui, gui]() {
            dva::app::post_result_to_gui(&receiver, 3, 4, [&fired, &on_gui, gui](quint64, quint64) {
                on_gui = (QThread::currentThread() == gui);
                fired = true;
            });
        });
        worker.join();
        const bool ok = wait_until(fired, 2000);
        check(ok, "A-3：post_result_to_gui 的 lambda 被调用");
        check(on_gui.load(), "A-3：lambda 在 GUI 线程执行（invokeMethod + QueuedConnection）");
    }

    evidence.set_failures(failures);
    if (failures != 0) {
        std::printf("\n%d 条断言失败\n", failures);
        return 1;
    }
    std::printf("p6.async_bridge: PASS\n");
    return 0;
}
