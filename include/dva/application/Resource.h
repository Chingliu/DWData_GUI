// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 资源账本与预留（P5-S0-14，对应 P5 详细设计 §6.7 / §6.7.5 / ADR-P5-M）
//
// 只限"队列里有多少任务"防不住"一个任务就吃 184 MB"；只读一次
// `available_memory()` 会让两个各需 400 MB 的任务同时通过（F-30 的反例）。
// 所以预算是启动时冻结的常量，预留是原子的、不可超卖的。
//
// 三条硬规则（§6.7.5）：
//   1. `kReclaimable` **不计入** `used_total`（影子计数，否则同一批字节被计两次）；
//   2. `used_total` 与 `reserved_total` 互斥计量（一张票要么在 reserved 要么在 used）；
//   3. 跨类转移只允许两条箭头，且必须在同一临界区内"先减后加"。

#pragma once

#include <array>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>

namespace dva {
namespace application {

/// 七类额度（§6.7.1）。顺序即数组下标，**不要重排**（快照按类输出）。
enum class ResourceClass : std::uint8_t {
    kParseResident = 0,
    kQueuedReserve = 1,
    kExecInput = 2,
    kExecScratch = 3,
    kCandidateOutput = 4,
    kPublishedResult = 5,
    kReclaimable = 6,
};

inline constexpr std::size_t kResourceClassCount = 7;

const char *to_string(ResourceClass cls) noexcept;

/// 合法的跨类转移（§6.7.5 表格里只有这两条箭头）。
bool is_allowed_transfer(ResourceClass from, ResourceClass to) noexcept;

class ResourceLedger;

/// 资源票：§6.7 的唯一记账凭证。**RAII，析构即 release**，且**只可移动**。
///
/// 为什么只可移动：若可拷贝，一次 transfer 会产生两张 owns=true 的票，
/// `drop_staged` 与 `promote` 各释放一次 → 额度退两次、`used_total` 变负。
/// F-48 的②断言"转移前后总量不变"抓的就是这个。
struct ResourceTicket
{
    ResourceClass cls = ResourceClass::kQueuedReserve;
    std::uint64_t reserved_bytes = 0; // 申请时按估算
    std::uint64_t committed_bytes = 0; // commit 后按实测（0 = 尚未 commit）
    bool owns = false; // transfer 后源票置 false，防二次释放

    ResourceTicket() = default;
    ~ResourceTicket();

    ResourceTicket(ResourceTicket &&other) noexcept;
    ResourceTicket &operator=(ResourceTicket &&other) noexcept;
    ResourceTicket(const ResourceTicket &) = delete;
    ResourceTicket &operator=(const ResourceTicket &) = delete;

    explicit operator bool() const noexcept { return owns; }

    /// 票必须由账本签发；脱离账本的票在析构时**不做任何事**（并非常见路径，
    /// 但能让"账本先于票销毁"的误用不至于 UB）。
    ResourceLedger *ledger() const noexcept { return ledger_; }

private:
    friend class ResourceLedger;
    ResourceLedger *ledger_ = nullptr;
};

using Ticket = ResourceTicket; // 伪代码里的 `-> Ticket` 与 `-> ResourceTicket` 同义

struct LedgerSnapshot
{
    std::uint64_t budget_total = 0;
    std::uint64_t used_total = 0;
    std::uint64_t reserved_total = 0;
    std::uint64_t reclaimable = 0; // 影子计数，**不在** used_total 里
    std::array<std::uint64_t, kResourceClassCount> used{};
    std::array<std::uint64_t, kResourceClassCount> reserved{};
};

/// 进程内账本。**不持久化**：崩溃即归零，跨进程的内存事实由操作系统负责
/// （§6.7.5 最后一个问题）。
///
/// 生命周期契约：**票不得比账本活得更久**。所有票都应在账本销毁前释放。
class ResourceLedger
{
public:
    explicit ResourceLedger(std::uint64_t budget_total);

    /// 原子预留。超预算返回 `std::nullopt`（等价于 `Rejected(ResourceExhausted)`）。
    /// 判据是 `used_total + reserved_total + bytes > budget_total`——**硬上限**，
    /// 不是"当前可用内存"。
    std::optional<ResourceTicket> reserve(std::uint64_t bytes, ResourceClass cls);

    /// 预留转实占：`reserved` 减、`used` 加（actual 由调用方测量）。
    /// 估算偏小导致 `used_total > budget_total` 时**不拒绝**，但要记 overshoot
    /// 诊断并暂停接纳——那是调用方的事，账本只如实记账。
    void commit(ResourceTicket &ticket, std::uint64_t actual_bytes);

    /// 显式释放（只允许出现在"转移所有权"或"丢弃"的显式位置）。
    /// 常规路径靠 `~ResourceTicket`。
    void release(ResourceTicket &ticket) noexcept;

    /// 唯一的转移原语：禁止手工"先 release 再 reserve"（中间会有凭空多出额度的窗口）。
    /// 非法组合返回 `std::nullopt` 且**不做部分转移**。
    std::optional<ResourceTicket> transfer(ResourceTicket &from, ResourceClass to,
                                           std::uint64_t actual_bytes);

    /// 已发布结果引用归零：`used[kPublishedResult]` 减、`reclaimable` 加。
    /// `reclaimable` **不进** `used_total`（否则同一批字节被计两次）。
    void on_result_ref_zero(std::uint64_t bytes) noexcept;

    /// 物理释放完成：`reclaimable` 减。
    void on_actually_freed(std::uint64_t bytes) noexcept;

    LedgerSnapshot snapshot() const;
    bool invariant_holds() const;

private:
    friend struct ResourceTicket;

    void release_impl(ResourceLedger *ledger, ResourceClass cls, std::uint64_t reserved,
                      std::uint64_t committed) noexcept;

    mutable std::mutex mu_;
    std::uint64_t budget_total_ = 0;
    std::array<std::uint64_t, kResourceClassCount> used_{};
    std::array<std::uint64_t, kResourceClassCount> reserved_{};
    std::uint64_t reclaimable_ = 0;
};

} // namespace application
} // namespace dva
