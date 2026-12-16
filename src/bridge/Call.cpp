// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 带截止时间的调用实现。REQ-BRG-004。
//
// 线程模型：每次调用一个工作线程，租约在**启动线程**里先取到，再交给工作线程。
// 这样 start() 返回时插件已经不可能被卸载，"启动后立刻卸载"的竞态被消掉——
// 否则工作线程可能拿着已被 dlclose 的函数表去调用。
//
// 析构语义：若调用仍在运行，请求取消后 **join**。绝不 detach：detach 会让线程在
// 租约释放之后继续跑，把"安全卸载"变成随机崩溃。

#include "dva/bridge/Call.h"

#include "InvokeInternal.h"

namespace dva {
namespace bridge {

const char *call_state_name(call_state state) noexcept
{
    switch (state) {
    case call_state::running:
        return "RUNNING";
    case call_state::completed:
        return "COMPLETED";
    }
    return "<未知调用状态>";
}

const char *wait_result_name(wait_result result) noexcept
{
    switch (result) {
    case wait_result::completed:
        return "COMPLETED";
    case wait_result::timed_out:
        return "TIMED_OUT";
    }
    return "<未知等待结果>";
}

call_handle::call_handle(const plugin_ref &plugin, void *instance, const std::string &op_id,
                         std::vector<double> inputs, bool cancel_on_timeout)
    : plugin_(plugin),
      instance_(instance),
      op_id_(op_id),
      inputs_(std::move(inputs)),
      cancel_on_timeout_(cancel_on_timeout)
{
}

std::unique_ptr<call_handle> call_handle::start(const plugin_ref &plugin, void *instance,
                                                const std::string &op_id,
                                                std::vector<double> inputs, bool cancel_on_timeout)
{
    std::unique_ptr<call_handle> handle(
            new call_handle(plugin, instance, op_id, std::move(inputs), cancel_on_timeout));

    // 先在**调用方线程**取租约：失败就不起线程，直接给出已完成 + 诊断的句柄。
    // 这样调用方永远不用判空，失败原因也不会在"起线程"这一步丢掉。
    std::unique_ptr<lease> held = plugin.try_acquire();
    if (!held) {
        handle->reply_.status = DVA_STATUS_INVALID_ARGUMENT;
        handle->reply_.diag = plugin.last_diagnostic();
        handle->reply_.error = handle->reply_.diag.message;
        handle->state_ = call_state::completed;
        return handle;
    }
    handle->has_cancel_channel_ = plugin.info().has_cancel_channel;
    handle->lease_ = std::shared_ptr<lease>(std::move(held));
    call_handle *raw = handle.get();
    handle->worker_ = std::thread([raw] { raw->run(); });
    return handle;
}

void call_handle::run()
{
    invoke_reply result =
            detail::invoke_with_lease(*lease_, plugin_, instance_, op_id_, inputs_, &task_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        reply_ = std::move(result);
        state_ = call_state::completed;
    }
    finished_.notify_all();
    // 租约在工作线程里释放：此时调用确实已经返回，active_calls 归零才有意义。
    lease_.reset();
}

wait_result call_handle::wait_for(std::chrono::milliseconds timeout)
{
    std::unique_lock<std::mutex> lock(mutex_);
    if (state_ == call_state::completed) {
        return wait_result::completed;
    }
    const bool done =
            finished_.wait_for(lock, timeout, [this] { return state_ == call_state::completed; });
    if (!done && cancel_on_timeout_) {
        // 按策略在超时后请求取消。注意这仍然只是**请求**：插件可能不响应，
        // 调用也可能继续运行——"请求取消"与"取消完成"是两件事。
        (void)request_cancel();
    }
    return done ? wait_result::completed : wait_result::timed_out;
}

call_state call_handle::state() const noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

bool call_handle::request_cancel()
{
    if (!has_cancel_channel_) {
        // 没有取消通道就不能声称"已取消"——上层据此不得对用户说可取消。
        return false;
    }
    task_.cancel_requested.store(1, std::memory_order_release);
    return true;
}

invoke_reply call_handle::reply() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return reply_;
}

call_handle::~call_handle()
{
    if (worker_.joinable()) {
        // 仍在运行：先请求取消（插件可能不响应），再等它真的返回。
        // 这里**不**根据 cancel_on_timeout_ 判断——析构永远优先保证不留下
        // 一个在租约释放后继续跑的线程。
        request_cancel();
        worker_.join();
    }
}

} // namespace bridge
} // namespace dva
