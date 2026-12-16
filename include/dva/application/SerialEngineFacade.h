// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 按引擎串行化的门面装饰器。
//
// ## 为什么需要它（不是"加个锁就完了"）
//
// `Scheduler::Config::concurrency` 默认 `{1, 1, 2}`：交互 1 线程、批量 1 线程、
// 后台 2 线程，一共最多 4 个任务同时执行。而 `ops/catalog.json` 里每个算子都是
// `thread_safe: false`，`plugins/engine.m2c` 里没有任何互斥。于是"打开派发线程"
// 这个动作本身，就等于把非线程安全的引擎交给 4 个线程。
//
// 把互斥加在**引擎门面**这一层，而不是加在 `Scheduler` 上，是因为：
//   * 加在调度器上等于把并发配置变成谎言（配了 2 个线程却永远只有 1 个能干活）；
//   * 加在这里，"同引擎串行、不同引擎并行"是自然结果——m2c 与 matlab 是两份
//     独立的代码，互不干扰，没有理由让它们排队。
//
// ## 锁的粒度 = 租约的生命周期
//
// `ExecutionBackend::execute()` 在取到租约后一直持有到调用结束（那是 ABI 的要求：
// 租约期间插件不得卸载）。所以把互斥锁挂在**租约**上、随租约析构释放，正好
// 覆盖"取租约 → plan → invoke → 归还"整段，不会出现"锁放了但引擎还在算"。
//
// ## 线程安全标记从哪来
//
// 构造时给一个 `ThreadSafeFn`（`engine_id → 是否线程安全`）。默认**全部串行**：
// 宁可慢，不可并发调一个没写锁的库。目录将来若声明某个引擎线程安全，把它接进来
// 就能放开——但那条标记必须是引擎自报的，不能在这里猜。

#pragma once

#include "dva/application/ports/EngineFacade.h"

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace dva {
namespace application {

class SerialEngineFacade final : public IEngineFacade
{
public:
    /// `engine_id` → 该引擎是否可并发调用。**默认全部不可并发**。
    using ThreadSafeFn = std::function<bool(const std::string &engine_id)>;

    explicit SerialEngineFacade(IEngineFacade &inner, ThreadSafeFn thread_safe = {});

    std::unique_ptr<IEngineLease> acquire(const std::string &engine_id,
                                          std::string *reason) override;
    bool available(const std::string &engine_id, std::string *reason) const override;
    /// `engine.plan` 也走同一把锁：它同样是跨插件调用（见端口注释）。
    std::vector<std::uint64_t> plan_capacity(const std::string &engine_id, const OperatorId &op_id,
                                             const std::map<std::string, double> &params,
                                             std::string *error) const override;

    /// 当前有多少个租约被持有（诊断用；等于"正在跑的引擎调用数"）。
    std::size_t active_leases() const;

private:
    /// 每个引擎一把锁。用 `shared_ptr` 是为了让租约在装饰器析构后仍能安全解锁
    /// （关闭流程里任务可能比门面活得久一点点）。
    struct EngineLock
    {
        std::mutex mu;
    };
    std::shared_ptr<EngineLock> lock_for(const std::string &engine_id) const;

    IEngineFacade &inner_;
    ThreadSafeFn thread_safe_;
    mutable std::mutex map_mu_;
    mutable std::map<std::string, std::shared_ptr<EngineLock>> locks_;
    std::atomic<std::size_t> active_{ 0 };
};

} // namespace application
} // namespace dva
