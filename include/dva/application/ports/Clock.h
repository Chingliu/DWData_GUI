// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 时钟端口（P5-S1-08，对应 P5 详细设计 §A.6、§7.3）
//
// 为什么连时钟都要端口：F-50（关闭受阻）要在"期限到了"这个时刻精确切换相位，
// F-24（前进性看门狗）要在"超过阈值"时报警。若实现里直接 `now()`，测试只能
// `sleep`——而 `sleep` 让用例既慢又不稳（CI 上 42 s 的用例没人愿意跑）。
//
// 两个时钟分开是刻意的：**超时判据只能用单调时钟**（`steady_clock`，不受改系统
// 时间影响），而结果元数据里的"开始/结束时间"要用墙上时钟（人能读）。混用一个
// 会得到"用户改了系统时间，任务立刻超时"这类无法复现的缺陷。

#pragma once

#include <atomic>
#include <cstdint>

namespace dva {
namespace application {

struct IClock
{
    virtual ~IClock() = default;

    /// 单调毫秒：**只用于超时、退避、耗时**。不保证与墙上时钟有任何关系。
    virtual std::int64_t monotonic_ms() const = 0;

    /// 墙上时钟 Unix 毫秒：只用于写进结果元数据与日志。
    virtual std::int64_t wallclock_unix_ms() const = 0;
};

/// 生产用实现：`steady_clock` + `system_clock`。
class SteadyClock final : public IClock
{
public:
    std::int64_t monotonic_ms() const override;
    std::int64_t wallclock_unix_ms() const override;
};

/// 测试用可控时钟：`advance()` 手动推进，不依赖真实时间。
///
/// **为什么放在产品头里而不是 tests/ 里**：`Scheduler` 的退避、`ShutdownController`
/// 的 deadline 都要用它；若只在测试里定义，产品代码就得为"可测"写第二套时间来源
/// ——那正是 §16.1 第 5 条禁止的"为测试开洞"。
///
/// **为什么 `now_ms_` 是原子量**：读的一方是投递线程（`EventBus::deliver_loop`
/// 每轮都读 `monotonic_ms()`），写的一方是用例线程（`advance()`）。用普通
/// `std::int64_t` 就是一处货真价实的数据竞争——TSan 会红，而 Release 下
/// 64 位写撕裂虽罕见却非零概率。端口本身必须是线程安全的，否则每个使用方
/// 都要自己包一层锁，那是把成本转嫁出去而不是消除。
class ManualClock final : public IClock
{
public:
    explicit ManualClock(std::int64_t start_ms = 0) : now_ms_(start_ms) { }

    std::int64_t monotonic_ms() const override { return now_ms_.load(std::memory_order_relaxed); }
    std::int64_t wallclock_unix_ms() const override
    {
        return wall_base_ + now_ms_.load(std::memory_order_relaxed);
    }

    void advance(std::int64_t delta_ms) { now_ms_.fetch_add(delta_ms, std::memory_order_relaxed); }
    void set(std::int64_t ms) { now_ms_.store(ms, std::memory_order_relaxed); }

private:
    std::atomic<std::int64_t> now_ms_{ 0 };
    // 2026-01-01T00:00:00Z，固定值让用例可复现
    static constexpr std::int64_t wall_base_ = 1767225600000;
};

} // namespace application
} // namespace dva
