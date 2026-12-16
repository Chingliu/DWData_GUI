// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 事件总线实现（P5-S1-06，§9.5.1 / §9.6 / §10.12）
//
// 三条纪律在代码里的落点：
//   1. 单投递线程 —— 只有 `worker_` 一个线程调 `on_event`；
//   2. 绝不 `detach` —— `~EventBus` → `stop()` → `join()`；本文件里
//      "detach" 这个词出现 0 次（GATE-P5-20 的 `grep -c detach` 断言它）；
//   3. 订阅者不得反向上调 `emit` —— `on_event` 在**不持锁**的状态下调用。
//      持锁调用会让"订阅者里发事件"变成死锁，而不持锁又要求订阅者不能
//      在回调里调 `unregister`（见 `unregister_subscriber` 的注释）。

#include "dva/application/EventBus.h"

#include <algorithm>
#include <chrono>
#include <exception>
#include <utility>

namespace dva {
namespace application {

const char *to_string(RegisterOutcome outcome) noexcept
{
    switch (outcome) {
    case RegisterOutcome::kAccepted:
        return "accepted";
    case RegisterOutcome::kRejectedNotResyncable:
        return "rejected_not_resyncable";
    case RegisterOutcome::kRejectedDuplicate:
        return "rejected_duplicate";
    case RegisterOutcome::kRejectedShuttingDown:
        return "rejected_shutting_down";
    }
    return "rejected";
}

EventBus::EventBus(IDiagnosticsSink &diag, IClock &clock) : EventBus(diag, clock, Config{}) { }

EventBus::EventBus(IDiagnosticsSink &diag, IClock &clock, const Config &config)
    : diag_(diag), clock_(clock), config_(config)
{
}

EventBus::~EventBus()
{
    stop();
}

void EventBus::start()
{
    std::lock_guard<std::mutex> lock(mu_);
    if (started_) {
        return;
    }
    shutting_down_ = false;
    started_ = true;
    worker_ = std::thread(&EventBus::deliver_loop, this);
}

void EventBus::stop()
{
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!started_) {
            return;
        }
        shutting_down_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
    std::lock_guard<std::mutex> lock(mu_);
    started_ = false;
}

bool EventBus::running() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return started_ && !shutting_down_;
}

RegisterOutcome EventBus::register_subscriber(IEventSubscriber *sub)
{
    if (sub == nullptr || sub->id() == 0) {
        return RegisterOutcome::kRejectedNotResyncable;
    }
    // 追平能力自检：编译期强制"方法存在"（纯虚），运行期唯一可判的是"能应答"。
    // 一个 `query_terminal_since` 里抛异常的订阅者与"没实现"在效果上等价，
    // 所以注册直接拒——这就是 §9.5.1 规则 3 的机器化。
    try {
        (void)sub->query_terminal_since(0);
    } catch (const std::exception &e) {
        diag_.note("event_bus", "subscriber_not_resyncable", e.what(), -1);
        return RegisterOutcome::kRejectedNotResyncable;
    } catch (...) {
        diag_.note("event_bus", "subscriber_not_resyncable", "unknown exception", -1);
        return RegisterOutcome::kRejectedNotResyncable;
    }

    std::lock_guard<std::mutex> lock(mu_);
    if (shutting_down_) {
        return RegisterOutcome::kRejectedShuttingDown;
    }
    const SubscriberId id = sub->id();
    if (subscribers_.count(id) != 0) {
        return RegisterOutcome::kRejectedDuplicate;
    }
    SubscriberSlot slot;
    slot.sub = sub;
    slot.cursor.id = id;
    // §9.5.2 交错 5：新订阅者从**注册点**开始收；历史由它自己
    // `query_terminal_since(0)` 拉——不是总线替它补。
    slot.cursor.acked_seq = next_seq_;
    subscribers_.emplace(id, std::move(slot));
    return RegisterOutcome::kAccepted;
}

void EventBus::unregister_subscriber(SubscriberId id)
{
    // **不持锁调用 `on_event` 的代价**：运行期注销必须由调用方保证订阅者对象
    // 活得比总线久（或先 `stop()` 再注销）。S1 的用法正是后者。
    std::lock_guard<std::mutex> lock(mu_);
    subscribers_.erase(id);
    for (auto &kv : pending_) {
        kv.second.unacked.erase(id); // 已注销的订阅者不再欠确认
    }
}

std::size_t EventBus::subscriber_count() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return subscribers_.size();
}

std::size_t EventBus::resync(SubscriberId id)
{
    IEventSubscriber *sub = nullptr;
    std::uint64_t from = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        const auto it = subscribers_.find(id);
        if (it == subscribers_.end() || it->second.sub == nullptr) {
            return 0;
        }
        sub = it->second.sub;
        from = it->second.cursor.acked_seq;
    }

    std::vector<TerminalEvent> missed;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (const TerminalEvent &ev : history_) {
            if (ev.seq > from) {
                missed.push_back(ev);
            }
        }
    }

    std::size_t delivered = 0;
    std::uint64_t last_seq = from;
    for (const TerminalEvent &ev : missed) {
        try {
            sub->on_event(ev);
        } catch (...) {
            // 追平本身失败：保持 needs_resync，不推进游标（下次还能补）。
            return delivered;
        }
        last_seq = ev.seq;
        ++delivered;
    }

    std::lock_guard<std::mutex> lock(mu_);
    const auto it = subscribers_.find(id);
    if (it != subscribers_.end()) {
        if (last_seq > it->second.cursor.acked_seq) {
            it->second.cursor.acked_seq = last_seq;
        }
        it->second.cursor.needs_resync = false;
        ++it->second.cursor.resync_count;
    }
    return delivered;
}

bool EventBus::emit_terminal(const TerminalEvent &in)
{
    std::lock_guard<std::mutex> lock(mu_);
    if (pending_.count(in.task_id) != 0) {
        return false; // 终态唯一；重复只可能是重投
    }
    TerminalEvent ev = in;
    ev.seq = ++next_seq_;
    PendingTerminal p;
    p.task_id = ev.task_id;
    p.ev = ev;
    p.attempts = 0;
    p.next_attempt_ms = clock_.monotonic_ms();
    for (const auto &kv : subscribers_) {
        p.unacked.insert(kv.first); // 每个订阅者都欠一次
    }
    pending_.emplace(ev.task_id, std::move(p));
    history_.push_back(ev);
    // §9.6：`lag_seq = next_seq - acked_seq` 超阈值 → 该订阅者 `needs_resync`。
    // 这条不能等到投递时才判：订阅者若一直抛异常，acked_seq 永远不动，
    // 而"它落后了多少"这件事在**提交时**就已经成立了。
    for (auto &kv : subscribers_) {
        if (next_seq_ - kv.second.cursor.acked_seq > config_.resync_threshold) {
            kv.second.cursor.needs_resync = true;
            diag_.note("event_bus", "slow_subscriber", "lag_seq over threshold",
                       static_cast<std::int64_t>(ev.seq));
        }
    }
    cv_.notify_all();
    return true;
}

void EventBus::emit_progress(const ProgressEvent &ev)
{
    std::lock_guard<std::mutex> lock(mu_);
    for (auto &kv : subscribers_) {
        SubscriberSlot &slot = kv.second;
        // §9.6 伪码三段式：try_push → replace_last_same_task → drop_oldest。
        // ★ 替换成功后**不能再入队**：v1 在这里先替换再 `push_back`，于是队列一旦
        //   到达容量，同任务每来一条进度就长一格，容量 64 的环被 10 万条进度撑到
        //   10 万——F-22「队列有界」直接红。三段式是互斥的三选一，不是"先合并再追加"。
        if (slot.progress.size() < config_.progress_capacity) {
            slot.progress.push_back(ev);
            continue;
        }
        bool replaced = false;
        for (auto it = slot.progress.rbegin(); it != slot.progress.rend(); ++it) {
            if (it->task_id == ev.task_id) {
                *it = ev; // 同一任务的旧进度没有信息量：就地覆盖，长度不变
                replaced = true;
                break;
            }
        }
        if (replaced) {
            continue;
        }
        slot.progress.pop_front();
        ++slot.cursor.dropped_progress; // 丢数**可见**（§9.6 规则 2）
        slot.progress.push_back(ev);
    }
}

std::size_t EventBus::poll_progress(SubscriberId id, std::vector<ProgressEvent> *out,
                                    std::size_t max)
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = subscribers_.find(id);
    if (it == subscribers_.end() || out == nullptr) {
        return 0;
    }
    std::size_t n = 0;
    while (!it->second.progress.empty() && n < max) {
        out->push_back(it->second.progress.front());
        it->second.progress.pop_front();
        ++n;
    }
    return n;
}

std::vector<TerminalEvent> EventBus::query_terminal_since(std::uint64_t seq) const
{
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<TerminalEvent> out;
    for (const TerminalEvent &ev : history_) {
        if (ev.seq > seq) {
            out.push_back(ev);
        }
    }
    return out;
}

SubscriberCursor EventBus::cursor(SubscriberId id) const
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = subscribers_.find(id);
    return it == subscribers_.end() ? SubscriberCursor{} : it->second.cursor;
}

std::optional<PendingTerminal> EventBus::pending_of(TaskId tid) const
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = pending_.find(tid);
    if (it == pending_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::size_t EventBus::pending_count() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return pending_.size();
}

std::uint64_t EventBus::next_seq() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return next_seq_;
}

std::int64_t EventBus::backoff_ms(std::uint32_t attempts, const Config &config)
{
    // 200ms, 800ms, 3.2s, 12.8s, 30s(封顶)…：×4 而不是 ×2，因为"订阅者写日志"
    // 这类失败恢复得慢，指数增长太温和会让投递线程长期空转。
    if (attempts == 0) {
        return 0;
    }
    std::int64_t delay = config.backoff_base_ms;
    for (std::uint32_t i = 1; i < attempts; ++i) {
        delay *= 4;
        if (delay >= config.backoff_cap_ms) {
            return config.backoff_cap_ms;
        }
    }
    return std::min(delay, config.backoff_cap_ms);
}

void EventBus::deliver_loop()
{
    std::unique_lock<std::mutex> lock(mu_);
    while (!shutting_down_) {
        if (pending_.empty()) {
            cv_.wait(lock);
            continue;
        }
        const std::int64_t now = clock_.monotonic_ms();
        std::int64_t earliest = pending_.begin()->second.next_attempt_ms;
        for (const auto &kv : pending_) {
            earliest = std::min(earliest, kv.second.next_attempt_ms);
        }
        if (earliest <= now) {
            lock.unlock();
            deliver_once();
            lock.lock();
            continue;
        }
        // 到期在未来。**不能**用 `wait_until(虚拟时刻)`：`IClock` 可能是 ManualClock，
        // 虚拟时间只在测试推进时才动，真实等待会一直不醒。所以按"虚拟剩余时间"
        // 换算成小步真实等待（上限 20 ms），既不吃 CPU 也不误时。
        const std::int64_t remaining = earliest - now;
        const auto slice = std::chrono::milliseconds(std::min<std::int64_t>(remaining, 20));
        cv_.wait_for(lock, slice);
    }
}

void EventBus::deliver_once()
{
    std::lock_guard<std::mutex> serialize(deliver_mu_);
    std::vector<PendingTerminal> batch;
    {
        std::lock_guard<std::mutex> lock(mu_);
        const std::int64_t now = clock_.monotonic_ms();
        for (const auto &kv : pending_) {
            if (kv.second.next_attempt_ms <= now) {
                batch.push_back(kv.second);
            }
        }
    }

    for (const PendingTerminal &p : batch) {
        std::vector<SubscriberId> delivered;
        for (SubscriberId sid : p.unacked) {
            IEventSubscriber *sub = nullptr;
            {
                std::lock_guard<std::mutex> lock(mu_);
                const auto it = subscribers_.find(sid);
                if (it != subscribers_.end()) {
                    sub = it->second.sub;
                }
            }
            if (sub == nullptr) {
                delivered.push_back(sid); // 已注销：不再欠确认
                continue;
            }
            try {
                sub->on_event(p.ev); // ★ 不持锁：订阅者慢不拖住 emit_terminal
                delivered.push_back(sid);
            } catch (const std::exception &e) {
                // ★ 关键：隔离**但不丢弃**——留在 unacked，退避后重投（F-42 ②）。
                // 变异探针已实测：这里若 `delivered.push_back(sid)`（v2.1 的"log 一下
                // 算隔离"），F-21 / F-42②③④ 五条一起变红。
                diag_.note("event_bus", "subscriber_threw", e.what(),
                           static_cast<std::int64_t>(p.ev.seq));
            } catch (...) {
                diag_.note("event_bus", "subscriber_threw", "unknown exception",
                           static_cast<std::int64_t>(p.ev.seq));
            }
        }

        std::lock_guard<std::mutex> lock(mu_);
        const auto it = pending_.find(p.task_id);
        if (it == pending_.end()) {
            continue;
        }
        for (SubscriberId sid : delivered) {
            it->second.unacked.erase(sid);
        }
        if (it->second.unacked.empty()) {
            for (SubscriberId sid : delivered) {
                const auto sit = subscribers_.find(sid);
                if (sit != subscribers_.end() && sit->second.cursor.acked_seq < p.ev.seq) {
                    sit->second.cursor.acked_seq = p.ev.seq;
                }
            }
            pending_.erase(it); // 全部确认才删（§9.5.1 规则 1）
            continue;
        }
        ++it->second.attempts;
        it->second.next_attempt_ms =
                clock_.monotonic_ms() + backoff_ms(it->second.attempts, config_);
        if (it->second.attempts >= config_.max_terminal_attempts) {
            for (SubscriberId sid : it->second.unacked) {
                const auto sit = subscribers_.find(sid);
                if (sit != subscribers_.end()) {
                    sit->second.cursor.needs_resync = true;
                }
            }
            // 降级必须**可见且可恢复**（§9.5.1 规则 2）：error 级诊断 + needs_resync，
            // 而不是无限重投拖住投递线程。
            diag_.note("event_bus", "terminal_delivery_degraded", "max attempts reached",
                       static_cast<std::int64_t>(it->second.ev.seq), DiagLevel::kError);
            pending_.erase(it);
        }
    }
}

std::size_t EventBus::drain_until(std::int64_t deadline_ms)
{
    // 双重期限：虚拟时钟（`IClock`）与真实时间。只判虚拟时钟的话，
    // 测试用 `ManualClock` 时"不推进时间"会让这个循环永不退出；
    // 只判真实时间的话，生产里"期限已到但 pending 还有"会被误判成超时。
    const auto real_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (;;) {
        if (std::chrono::steady_clock::now() > real_deadline) {
            std::lock_guard<std::mutex> lock(mu_);
            return pending_.size();
        }
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (pending_.empty()) {
                return 0;
            }
            const std::int64_t now = clock_.monotonic_ms();
            if (now >= deadline_ms) {
                return pending_.size();
            }
            // 让所有 pending 立刻可投（关闭时不按退避慢慢等）。
            for (auto &kv : pending_) {
                kv.second.next_attempt_ms = now;
            }
        }
        deliver_once();
    }
}

} // namespace application
} // namespace dva
