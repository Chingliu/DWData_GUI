// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `SerialEngineFacade` 的实现。

#include "dva/application/SerialEngineFacade.h"

#include <atomic>
#include <utility>

namespace dva {
namespace application {

namespace {

/// 租约包装：**锁与租约同生共死**。
///
/// 顺序是刻意的：成员按声明顺序析构，`inner_` 先析构（归还租约）、`lock_` 后析构
/// （解锁）。反过来会留下"锁已释放、插件还没归还"的窗口，而那个窗口里另一个线程
/// 可以拿到锁并进入同一个引擎。
class SerialLease final : public IEngineLease
{
public:
    SerialLease(std::unique_ptr<IEngineLease> inner, std::unique_lock<std::mutex> lock,
                std::atomic<std::size_t> *active)
        : inner_(std::move(inner)), lock_(std::move(lock)), active_(active)
    {
    }

    ~SerialLease() override
    {
        if (active_ != nullptr) {
            active_->fetch_sub(1, std::memory_order_relaxed);
        }
    }

    SerialLease(const SerialLease &) = delete;
    SerialLease &operator=(const SerialLease &) = delete;

    EngineReply invoke(const OperatorId &op_id, const ParameterSet &params,
                       const std::vector<std::vector<double>> &inputs,
                       const std::vector<std::uint64_t> &output_elements) override
    {
        return inner_->invoke(op_id, params, inputs, output_elements);
    }

    bool held() const noexcept override { return inner_ != nullptr && inner_->held(); }

private:
    std::unique_ptr<IEngineLease> inner_;
    std::unique_lock<std::mutex> lock_;
    std::atomic<std::size_t> *active_ = nullptr;
};

} // namespace

SerialEngineFacade::SerialEngineFacade(IEngineFacade &inner, ThreadSafeFn thread_safe)
    : inner_(inner), thread_safe_(std::move(thread_safe))
{
}

std::shared_ptr<SerialEngineFacade::EngineLock>
SerialEngineFacade::lock_for(const std::string &engine_id) const
{
    std::lock_guard<std::mutex> lock(map_mu_);
    std::shared_ptr<EngineLock> &slot = locks_[engine_id];
    if (!slot) {
        slot = std::make_shared<EngineLock>();
    }
    return slot;
}

std::unique_ptr<IEngineLease> SerialEngineFacade::acquire(const std::string &engine_id,
                                                          std::string *reason)
{
    // 默认串行：`thread_safe_` 为空 = 没有任何引擎被声明为可并发。
    const bool serial = !(thread_safe_ && thread_safe_(engine_id));

    std::unique_lock<std::mutex> lock;
    if (serial) {
        // **先拿锁再取租约**：反过来的话，"取到租约但还在等锁"的那段时间里，
        // 租约已经让插件进入 DRAINING 之外的活跃计数，而别的线程又拿不到锁——
        // 两边都在等，只是等的东西不同。先拿锁让状态机只有一种顺序。
        const std::shared_ptr<EngineLock> slot = lock_for(engine_id);
        lock = std::unique_lock<std::mutex>(slot->mu);
    }

    std::unique_ptr<IEngineLease> inner = inner_.acquire(engine_id, reason);
    if (!inner) {
        // 失败路径：`lock` 随作用域释放，不留下"永远占着引擎锁"的死锁源。
        return nullptr;
    }
    active_.fetch_add(1, std::memory_order_relaxed);
    return std::unique_ptr<IEngineLease>(
            new SerialLease(std::move(inner), std::move(lock), &active_));
}

bool SerialEngineFacade::available(const std::string &engine_id, std::string *reason) const
{
    return inner_.available(engine_id, reason);
}

std::vector<std::uint64_t>
SerialEngineFacade::plan_capacity(const std::string &engine_id, const OperatorId &op_id,
                                  const std::map<std::string, double> &params,
                                  std::string *error) const
{
    const bool serial = !(thread_safe_ && thread_safe_(engine_id));
    if (!serial) {
        return inner_.plan_capacity(engine_id, op_id, params, error);
    }
    // `lock_for` 只碰 `map_mu_`（mutable），所以整个方法可以是 const。
    const std::shared_ptr<EngineLock> slot = lock_for(engine_id);
    std::lock_guard<std::mutex> lock(slot->mu);
    return inner_.plan_capacity(engine_id, op_id, params, error);
}

std::size_t SerialEngineFacade::active_leases() const
{
    return active_.load(std::memory_order_relaxed);
}

} // namespace application
} // namespace dva
