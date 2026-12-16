// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 事件总线（P5-S1-06，对应 P5 详细设计 §9.5 / §9.5.1 / §9.6 / §10.12、ADR-0018 v2）
//
// ## 为什么投递线程要自建
//
// ADR-0018 v1 原写"复用 P2 现有回调设施"，经实测**证伪**：`include/dva/` 里
// `callback` / `subscribe` / `observer` 零命中，P2 的交付物只有 PluginHost /
// Manifest / Catalog / Call / Capability。唯一像回调的是 `dva_abi.h:169` 的
// `progress(void*, double)`——那是**单次 invoke 内**的同步进度指针，不是订阅设施。
//
// 所以 M12 自建单投递线程（`std::thread` + mutex + cv，纯 std，留在 `application`）。
// 三条纪律：
//   1. **单投递线程**：只有一个线程调订阅者回调，订阅者不必自己加锁；
//   2. **绝不 `detach`**：析构必须 `join`，否则析构后回调还在跑 → UAF；
//   3. **订阅者不得反向上调 `emit`**：会在投递线程里递归进锁（`emit` 拿 bus.mu）。
//      需要发事件的订阅者必须切到自己的线程/队列。
//
// ## 两条通道彻底分开（§9.6 规则 1）
//
// 终态：`pending` 去重表 + 逐订阅者 `unacked` + 退避重投（**只允许延迟，不允许消失**）。
// 进度：**每个订阅者一个环形缓冲，由订阅者自己 `poll_progress()` 取**。
// 进度不能由投递线程推送——否则一个慢订阅者会把终态投递一起拖住，
// 而"慢订阅者被降级"这件事本身要求终态不受影响（F-43 ④）。
//
// ## 权威状态不在这里
//
// `query_terminal_since()` 读的是**本总线自己的历史表**（每个已提交终态一条，
// 与任务表同阶、不是无界）。任务的**当前**状态在 `TaskManager`（§9.5 的"权威状态"
// 一行）——两个来源不是重复，前者是"通知可恢复"，后者是"状态不丢"。

#pragma once

#include "dva/application/TaskStateMachine.h"
#include "dva/application/Types.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DiagnosticsSink.h"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace dva {
namespace application {

using SubscriberId = std::uint32_t;

/// 终态事件的载荷（§A.7.8）。`seq` 由**总线**分配（全局单调，与提交顺序一致）——
/// 不是 `TaskRecord::seq`（那是每任务的计数，用于"拒绝不得推进序号"）。
struct TerminalEvent
{
    TaskId task_id = 0;
    TaskState state = TaskState::kCreated; // 必为终态
    std::uint64_t seq = 0;
    std::int64_t at_unix_ms = 0;
    std::string reason;
    std::optional<ResultId> result_id;
};

/// 进度事件：**可合并、可丢、丢数可见**（§9.6）。与 `TerminalEvent` 是两条通道。
struct ProgressEvent
{
    TaskId task_id = 0;
    double ratio = 0.0; // 0..1；不可报进度的算子恒 0（§9.1）
    std::int64_t at_ms = 0;
};

/// 一个未确认的终态通知（§9.5.1）。**按 `TaskId` 去重**：每个任务至多一条。
struct PendingTerminal
{
    TaskId task_id = 0;
    TerminalEvent ev;
    std::set<SubscriberId> unacked; // 不是布尔"已投递"——逐订阅者确认
    std::uint32_t attempts = 0;
    std::int64_t next_attempt_ms = 0;
};

/// 每个订阅者的游标（§9.5.1）。`needs_resync` 是**订阅者**的状态，不是总线的状态。
struct SubscriberCursor
{
    SubscriberId id = 0;
    std::uint64_t acked_seq = 0;
    bool needs_resync = false;
    std::uint64_t dropped_progress = 0;
    std::uint64_t resync_count = 0;
};

/// 订阅者契约（§A.7.8）。`query_terminal_since` 是**强制**方法：
/// 没有它，`needs_resync` 之后无法追平，B（每个订阅者都收到）就不成立。
struct IEventSubscriber
{
    virtual ~IEventSubscriber() = default;

    virtual void on_event(const TerminalEvent &ev) = 0;

    /// 追平查询：返回 `seq > 给定值` 的全部终态事件。
    ///
    /// 编译期强制"方法存在"（纯虚）；运行期**唯一**可判的是"能应答"——
    /// 注册时会空查一次，抛异常即 `kRejectedNotResyncable`。这不是形式主义：
    /// 一个 `query_terminal_since` 里 `throw` 的订阅者与"没实现"在效果上等价。
    virtual std::vector<TerminalEvent> query_terminal_since(std::uint64_t seq) = 0;

    virtual SubscriberId id() const = 0;
};

enum class RegisterOutcome {
    kAccepted = 0,
    kRejectedNotResyncable = 1, // 追平查询应答不了 → 注册被拒（§9.5.1 规则 3）
    kRejectedDuplicate = 2, // 同 id 重复注册
    kRejectedShuttingDown = 3, // 关闭期间不再接受订阅者
};

const char *to_string(RegisterOutcome outcome) noexcept;

class EventBus
{
public:
    struct Config
    {
        std::uint32_t max_terminal_attempts = 12; // §9.5.1 默认 12
        std::int64_t backoff_base_ms = 200; // 200ms, 800ms, 3.2s …
        std::int64_t backoff_cap_ms = 30000; // 上限 30s
        std::size_t progress_capacity = 256; // §9.6 默认 256
        std::uint64_t resync_threshold = 10000; // lag_seq 超此值 → needs_resync
    };

    /// `diag` / `clock` 是**引用**，调用方保证活得比总线久（装配期决定，运行期不变）。
    ///
    /// **为什么是两个重载而不是 `Config config = Config{}`**：`Config` 有 NSDMI
    /// （成员默认初始化器），而 C++ 规则里那些初始化器在**类完整之前**不可用。
    /// MSVC 19.29 放行，GCC 9.3 直接报
    /// `default member initializer ... required before the end of its enclosing class`
    /// ——麒麟是目标平台（工程基线 DVA-EBS-001），所以这里必须写成可移植形式。
    /// 这个缺陷只有在麒麟上编一次才会暴露，Windows 单平台永远看不到。
    EventBus(IDiagnosticsSink &diag, IClock &clock);
    EventBus(IDiagnosticsSink &diag, IClock &clock, const Config &config);
    ~EventBus();

    EventBus(const EventBus &) = delete;
    EventBus &operator=(const EventBus &) = delete;

    // ---- 生命周期 -------------------------------------------------------
    /// 启动投递线程。**必须**在注册订阅者之后、emit 之前调用（也可以先启动）。
    void start();
    /// 停止并 `join` 投递线程。幂等。**绝不 `detach`**。
    void stop();
    bool running() const;

    /// 排空到期限（§9.5.2 交错 6 / §7.5 第 5 步）：在 `deadline_ms`（单调毫秒）前
    /// 尽量把 `pending` 投完。返回仍未确认的条数。**不删除**未确认项——
    /// 删除它们等于"关闭时直接丢弃终态"，是 §9.5.2 明令禁止的结果。
    std::size_t drain_until(std::int64_t deadline_ms);

    // ---- 订阅 -----------------------------------------------------------
    RegisterOutcome register_subscriber(IEventSubscriber *sub);
    void unregister_subscriber(SubscriberId id);
    std::size_t subscriber_count() const;

    /// 手动触发一次追平（`resync(sub)`）。总线不替订阅者做这件事（§9.6 规则 3）。
    std::size_t resync(SubscriberId id);

    // ---- 投递 -----------------------------------------------------------
    /// 终态：进去重表，由投递线程逐订阅者确认。**重复提交同一 task_id 返回 false**。
    bool emit_terminal(const TerminalEvent &ev);

    /// 进度：进各订阅者的环形缓冲。满了先合并同任务的最新，仍满则丢最旧并计数。
    void emit_progress(const ProgressEvent &ev);

    /// 订阅者自己取进度（不经过投递线程，所以慢订阅者拖不住终态）。
    std::size_t poll_progress(SubscriberId id, std::vector<ProgressEvent> *out,
                              std::size_t max = 64);

    // ---- 查询（通知可恢复的唯一入口） ----------------------------------
    std::vector<TerminalEvent> query_terminal_since(std::uint64_t seq) const;
    SubscriberCursor cursor(SubscriberId id) const;
    std::optional<PendingTerminal> pending_of(TaskId tid) const;
    std::size_t pending_count() const;
    std::uint64_t next_seq() const;

    /// 退避表（纯函数，测试直接断言"间隔递增"而不必真的等 30 秒）。
    static std::int64_t backoff_ms(std::uint32_t attempts, const Config &config);

private:
    void deliver_loop();
    void deliver_once();

    IDiagnosticsSink &diag_;
    IClock &clock_;
    Config config_;

    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::thread worker_;
    bool started_ = false;
    bool shutting_down_ = false;

    /// 串行化"真正调用订阅者"的那一段。`deliver_loop`（投递线程）与
    /// `drain_until`（关闭流程里的调用线程）都会走 `deliver_once`，两者并发时
    /// 同一个 `pending` 项会被投两遍——而"终态恰好一次"是 §9.5.1 的契约。
    /// 拿锁顺序：`deliver_mu_` → `mu_`（`drain_until` 先放 `mu_` 再进 `deliver_once`，
    /// 不存在反向，故不会死锁）。
    std::mutex deliver_mu_;

    std::uint64_t next_seq_ = 0;
    std::map<TaskId, PendingTerminal> pending_;
    std::vector<TerminalEvent> history_; // 每个已提交终态一条（与任务表同阶）

    struct SubscriberSlot
    {
        IEventSubscriber *sub = nullptr;
        SubscriberCursor cursor;
        std::deque<ProgressEvent> progress;
    };
    std::map<SubscriberId, SubscriberSlot> subscribers_;
};

} // namespace application
} // namespace dva
