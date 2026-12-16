// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `BackendGate` 的实现。

#include "dva/application/BackendGate.h"

#include <stdexcept>

namespace dva {
namespace application {

BackendGate::BackendGate(ThreadSafeFn thread_safe, std::size_t limit)
    : thread_safe_(std::move(thread_safe)), limit_(limit)
{
    if (limit_ == 0) {
        // 上限 0 意味着"永远在容量"→ 该算子永远提交不了。这是装配期错误，
        // 要在启动时炸（同 `Scheduler::Config::concurrency` 的纪律），
        // 不能等运行期表现为"这个算子点了没反应"。
        throw std::invalid_argument("BackendGate: limit 必须 >= 1");
    }
}

bool BackendGate::at_capacity(const std::string &op_id) const
{
    // 线程安全的算子**没有上限**：给它加一个"1 个在途"的限制只会把并发
    // 白白掐掉，而它本来就允许并发。判据来自目录，不来自这里的猜测。
    if (thread_safe_ && thread_safe_(op_id)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = in_flight_.find(op_id);
    return it != in_flight_.end() && it->second >= limit_;
}

bool BackendGate::may_wait(const AnalysisRequest &request, TaskClass cls) const
{
    (void)request;
    // 交互与批量一律排队；只有后台档在引擎忙时被拒。
    // 判据放在 `cls` 上而不是 `request` 上：优先级是任务的属性，请求体里
    // 没有它（`submit(request, cls)` 是两件事），从请求体猜优先级必然猜错。
    return cls != TaskClass::kBackground;
}

void BackendGate::enter(const std::string &op_id)
{
    std::lock_guard<std::mutex> lock(mu_);
    ++in_flight_[op_id];
}

void BackendGate::leave(const std::string &op_id)
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = in_flight_.find(op_id);
    if (it == in_flight_.end()) {
        // 未记账就归还：说明调用方的 `enter/leave` 不成对。**不抛**——
        // 这条路径出现在工作线程上，抛出去只会变成一个 internal_error，
        // 把真正的原因（少了一次 enter）埋掉。留一个 0 计数而不是负值，
        // 让 `snapshot()` 保持可读。
        in_flight_[op_id] = 0;
        return;
    }
    if (it->second > 0) {
        --it->second;
    }
    if (it->second == 0) {
        // 归零就删掉条目：`snapshot()` 是"此刻在途"的快照，不是历史累计。
        in_flight_.erase(it);
    }
}

std::size_t BackendGate::in_flight(const std::string &op_id) const
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = in_flight_.find(op_id);
    return it == in_flight_.end() ? 0 : it->second;
}

BackendGate::Snapshot BackendGate::snapshot() const
{
    std::lock_guard<std::mutex> lock(mu_);
    Snapshot out;
    for (const auto &kv : in_flight_) {
        if (kv.second == 0) {
            continue;
        }
        out.total += kv.second;
        out.per_op.emplace_back(kv.first, kv.second);
    }
    return out;
}

} // namespace application
} // namespace dva
