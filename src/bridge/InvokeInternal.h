// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
#pragma once

// bridge 内部接口（不安装、不对外）：把"已经拿到租约的调用"暴露给 Call.cpp。
//
// 为什么需要它：`invoke()` 自己取租约，而 `call_handle` 必须**先取租约再起线程**，
// 否则"启动后立刻卸载"会让工作线程拿着已卸载的函数表去调用。两处需要同一个
// 调用体，所以把它抽成内部函数，而不是复制一份实现。

#include "dva/bridge/PluginHost.h"

#include <string>
#include <vector>

namespace dva {
namespace bridge {
namespace detail {

// 前置条件：held 是 plugin 的有效租约（active_calls 已 +1）。
invoke_reply invoke_with_lease(const lease &held, const plugin_ref &plugin, void *instance,
                               const std::string &op_id, const std::vector<double> &inputs,
                               task_control *task);

} // namespace detail
} // namespace bridge
} // namespace dva
