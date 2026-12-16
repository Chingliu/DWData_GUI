// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
#pragma once

// dva::bridge —— 带截止时间的调用（P2-S3）。
// REQ-BRG-004（覆盖链见 dva/docs/specs/REQ-BRG-004.md）。
//
// 为什么需要它：`invoke()` 是**同步**调用，宿主线程在插件返回之前什么也做不了。
// 于是"调用超时"这件事在同步 API 上无法表达——只能靠调用方自己在外面计时，
// 而那样一来"我等到超时了"就很容易被误当成"调用被终止了"。
//
// 本文件把四件不同的事**分开**（设计 §6.3）：
//   1. 调用方的等待截止时间到了（`wait_result::timed_out`）；
//   2. 已经请求取消（`request_cancel()`）；
//   3. 插件确认取消（`reply().cancelled()`）；
//   4. 调用真的返回、租约释放、可以安全卸载（`call_state::completed`）。
// 它们之间**没有**自动因果关系：超时不会终止调用，取消请求不等于取消完成。
//
// 不实现"强杀线程"：对任意同进程插件，宿主无法安全地强制终止某条执行线程
// 并保证插件内部状态完好（设计 §6.4）。需要强隔离的插件走独立进程 + IPC。

#include "dva/bridge/PluginHost.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace dva {
namespace bridge {

// 调用本身的状态。注意这里**没有** timed_out：超时是"等待"的属性，不是调用的属性。
enum class call_state : std::uint32_t {
    running = 0, // 插件函数尚未返回
    completed = 1, // 已返回，reply() 有效，租约已释放
};

// 等待的结果。
enum class wait_result : std::uint32_t {
    completed = 0, // 在截止时间内返回
    timed_out = 1, // 截止时间到了，但**调用仍在运行**
};

const char *call_state_name(call_state state) noexcept;
const char *wait_result_name(wait_result result) noexcept;

// 一次异步调用。析构时若仍在运行，会**请求取消并等待返回**——
// 绝不 detach：detach 会让线程在租约释放后继续跑，等于把 UAF 变成随机崩溃。
class call_handle
{
public:
    // 启动调用。租约在**调用方线程**里先取到，再交给工作线程——
    // 这样 start() 返回时插件已经不可能被卸载，"启动后立刻卸载"的竞态被消掉。
    // 取不到租约时不返回 nullptr：返回一个已完成、带 NOT_READY 诊断的句柄，
    // 调用方用同一条路径处理失败，不必到处判空。
    static std::unique_ptr<call_handle> start(const plugin_ref &plugin, void *instance,
                                              const std::string &op_id, std::vector<double> inputs,
                                              bool cancel_on_timeout = false);

    ~call_handle();
    call_handle(const call_handle &) = delete;
    call_handle &operator=(const call_handle &) = delete;

    // 在截止时间内等待调用返回。超时**不改变**调用状态：调用继续运行并持有租约，
    // 插件因此不会被卸载。可以多次调用（第二次接着等）。
    wait_result wait_for(std::chrono::milliseconds timeout);

    call_state state() const noexcept;

    // 请求取消。返回 false 表示插件没有取消通道（v1.0/v1.1 插件或未提供
    // invoke_ex）——此时**不得**对用户声称"已取消"。
    bool request_cancel();

    bool has_cancel_channel() const noexcept { return has_cancel_channel_; }

    // 仅在 state() == completed 后有意义；运行中返回最后一次已知的占位结果。
    invoke_reply reply() const;

private:
    call_handle(const plugin_ref &plugin, void *instance, const std::string &op_id,
                std::vector<double> inputs, bool cancel_on_timeout);

    void run();

    plugin_ref plugin_;
    void *instance_ = nullptr;
    std::string op_id_;
    std::vector<double> inputs_;
    bool cancel_on_timeout_ = false;
    bool has_cancel_channel_ = false;

    mutable std::mutex mutex_;
    std::condition_variable finished_;
    call_state state_ = call_state::running;
    invoke_reply reply_;

    std::shared_ptr<lease> lease_;
    task_control task_;
    std::thread worker_;
};

} // namespace bridge
} // namespace dva
