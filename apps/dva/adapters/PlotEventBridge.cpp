// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu

#include "PlotEventBridge.h"

#include <QMetaObject>
#include <QThread>

namespace dva {
namespace app {

void PlotEventBridge::on_event(const application::TerminalEvent &ev)
{
    // 没有结果的终态（Failed / Cancelled / Rejected）不画图，只更新状态栏——
    // 那不是 P6 的事，所以这里直接返回，**不发信号**。
    if (!ev.result_id.has_value()) {
        return;
    }
    emit result_ready(static_cast<quint64>(ev.task_id), static_cast<quint64>(*ev.result_id));
}

std::vector<application::TerminalEvent> PlotEventBridge::query_terminal_since(std::uint64_t)
{
    return {}; // 页面不追历史
}

void post_result_to_gui(QObject *receiver, quint64 task_id, quint64 result_id,
                        std::function<void(quint64, quint64)> fn)
{
    if (receiver == nullptr || !fn) {
        return;
    }
    // **必须 QueuedConnection**：调用方多半在 worker 线程。auto 判错会退化成 Direct。
    QMetaObject::invokeMethod(
            receiver,
            [task_id, result_id, fn = std::move(fn)]() { fn(task_id, result_id); },
            Qt::QueuedConnection);
}

} // namespace app
} // namespace dva
