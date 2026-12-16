// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 资源账本（P5-S0-14，对应 P5 详细设计 §6.7.2 / §6.7.5）
//
// 三个不变量贯穿全文，任何改动先看它们会不会被破坏：
//   I-A  used_total + reserved_total <= budget_total（F-30）
//   I-B  used_total 与 reserved_total 互斥计量（同一张票不两边都算）
//   I-C  kReclaimable 不进 used_total（否则同一批字节计两次，F-48）

#include "dva/application/Resource.h"

namespace dva {
namespace application {

const char *to_string(ResourceClass cls) noexcept
{
    switch (cls) {
    case ResourceClass::kParseResident:
        return "kParseResident";
    case ResourceClass::kQueuedReserve:
        return "kQueuedReserve";
    case ResourceClass::kExecInput:
        return "kExecInput";
    case ResourceClass::kExecScratch:
        return "kExecScratch";
    case ResourceClass::kCandidateOutput:
        return "kCandidateOutput";
    case ResourceClass::kPublishedResult:
        return "kPublishedResult";
    case ResourceClass::kReclaimable:
        return "kReclaimable";
    }
    return "kQueuedReserve";
}

bool is_allowed_transfer(ResourceClass from, ResourceClass to) noexcept
{
    // §6.7.5 表格里只有这两条箭头。其它组合（如 kParseResident → kExecInput）
    // 是**不同的物理对象**，互相顶账会让账本失去意义。
    return (from == ResourceClass::kQueuedReserve && to == ResourceClass::kExecInput)
            || (from == ResourceClass::kCandidateOutput && to == ResourceClass::kPublishedResult);
}

// ------------------------------------------------------------------ ResourceTicket

ResourceTicket::~ResourceTicket()
{
    if (owns && ledger_ != nullptr) {
        ledger_->release_impl(ledger_, cls, reserved_bytes, committed_bytes);
    }
}

ResourceTicket::ResourceTicket(ResourceTicket &&other) noexcept
    : cls(other.cls),
      reserved_bytes(other.reserved_bytes),
      committed_bytes(other.committed_bytes),
      owns(other.owns),
      ledger_(other.ledger_)
{
    // 源票交出所有权后必须"忘掉"账本，否则两张票都会在析构时释放。
    other.owns = false;
    other.ledger_ = nullptr;
    other.reserved_bytes = 0;
    other.committed_bytes = 0;
}

ResourceTicket &ResourceTicket::operator=(ResourceTicket &&other) noexcept
{
    if (this == &other) {
        return *this;
    }
    // 先释放自己持有的额度，再接管对方的。
    if (owns && ledger_ != nullptr) {
        ledger_->release_impl(ledger_, cls, reserved_bytes, committed_bytes);
    }
    cls = other.cls;
    reserved_bytes = other.reserved_bytes;
    committed_bytes = other.committed_bytes;
    owns = other.owns;
    ledger_ = other.ledger_;

    other.owns = false;
    other.ledger_ = nullptr;
    other.reserved_bytes = 0;
    other.committed_bytes = 0;
    return *this;
}

// ------------------------------------------------------------------ ResourceLedger

ResourceLedger::ResourceLedger(std::uint64_t budget_total) : budget_total_(budget_total) { }

std::optional<ResourceTicket> ResourceLedger::reserve(std::uint64_t bytes, ResourceClass cls)
{
    if (cls == ResourceClass::kReclaimable) {
        // kReclaimable 是影子计数，不由 reserve 产生（它只能由"引用归零"进入）。
        return std::nullopt;
    }

    std::lock_guard<std::mutex> lock(mu_);

    // kReclaimable 不参与预算（它是影子计数），其余六类全部计入。
    std::uint64_t committed_total = 0;
    for (std::size_t i = 0; i < kResourceClassCount; ++i) {
        if (i == static_cast<std::size_t>(ResourceClass::kReclaimable)) {
            continue;
        }
        committed_total += used_[i];
        committed_total += reserved_[i];
    }

    // 硬上限判据：用"剩余额度"而不是"used + reserved + bytes"，避免加法溢出
    // 让一次超大申请直接通过（与 §4.2.1 的越界判定同一条纪律）。
    const std::uint64_t remain =
            committed_total >= budget_total_ ? 0 : budget_total_ - committed_total;
    if (bytes > remain) {
        return std::nullopt;
    }

    reserved_[static_cast<std::size_t>(cls)] += bytes;

    ResourceTicket t;
    t.cls = cls;
    t.reserved_bytes = bytes;
    t.committed_bytes = 0;
    t.owns = true;
    t.ledger_ = this;
    return t;
}

void ResourceLedger::commit(ResourceTicket &ticket, std::uint64_t actual_bytes)
{
    if (!ticket.owns || ticket.ledger_ != this) {
        return;
    }

    std::lock_guard<std::mutex> lock(mu_);
    const std::size_t idx = static_cast<std::size_t>(ticket.cls);

    // 预留转实占：reserved 减、used 加。估算偏小时 used 会超过预算——不拒绝
    // （已开始的任务无法安全中止），由调用方记 budget_overshoot 并暂停接纳。
    reserved_[idx] -= ticket.reserved_bytes;
    used_[idx] += actual_bytes;

    ticket.reserved_bytes = 0;
    ticket.committed_bytes = actual_bytes;
}

void ResourceLedger::release(ResourceTicket &ticket) noexcept
{
    if (!ticket.owns) {
        return;
    }
    release_impl(this, ticket.cls, ticket.reserved_bytes, ticket.committed_bytes);
    ticket.owns = false;
    ticket.ledger_ = nullptr;
    ticket.reserved_bytes = 0;
    ticket.committed_bytes = 0;
}

void ResourceLedger::release_impl(ResourceLedger *ledger, ResourceClass cls, std::uint64_t reserved,
                                  std::uint64_t committed) noexcept
{
    if (ledger == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(ledger->mu_);
    const std::size_t idx = static_cast<std::size_t>(cls);
    // 用"减到 0 为止"而不是直接减：重复释放或跨账本释放时宁可少减，
    // 也不要让计数下溢成天文数字（下溢会让 I-A 恒真，等于账本失效）。
    ledger->reserved_[idx] =
            reserved > ledger->reserved_[idx] ? 0 : ledger->reserved_[idx] - reserved;
    ledger->used_[idx] = committed > ledger->used_[idx] ? 0 : ledger->used_[idx] - committed;
}

std::optional<ResourceTicket> ResourceLedger::transfer(ResourceTicket &from, ResourceClass to,
                                                       std::uint64_t actual_bytes)
{
    if (!from.owns || from.ledger_ != this || !is_allowed_transfer(from.cls, to)) {
        // 非法组合**不做部分转移**（§6.7.5 最后一行）。
        return std::nullopt;
    }

    std::lock_guard<std::mutex> lock(mu_);
    const std::size_t from_idx = static_cast<std::size_t>(from.cls);
    const std::size_t to_idx = static_cast<std::size_t>(to);

    // 先减后加，且在同一临界区内完成：中间不能有"凭空多出额度"的窗口。
    reserved_[from_idx] -= from.reserved_bytes;
    used_[from_idx] -= from.committed_bytes;
    used_[to_idx] += actual_bytes;

    from.owns = false;
    from.ledger_ = nullptr;
    from.reserved_bytes = 0;
    from.committed_bytes = 0;

    ResourceTicket t;
    t.cls = to;
    t.reserved_bytes = 0;
    t.committed_bytes = actual_bytes;
    t.owns = true;
    t.ledger_ = this;
    return t;
}

void ResourceLedger::on_result_ref_zero(std::uint64_t bytes) noexcept
{
    std::lock_guard<std::mutex> lock(mu_);
    const std::size_t idx = static_cast<std::size_t>(ResourceClass::kPublishedResult);
    used_[idx] = bytes > used_[idx] ? 0 : used_[idx] - bytes;
    reclaimable_ += bytes; // 影子计数：不进 used_total
}

void ResourceLedger::on_actually_freed(std::uint64_t bytes) noexcept
{
    std::lock_guard<std::mutex> lock(mu_);
    reclaimable_ = bytes > reclaimable_ ? 0 : reclaimable_ - bytes;
}

LedgerSnapshot ResourceLedger::snapshot() const
{
    std::lock_guard<std::mutex> lock(mu_);
    LedgerSnapshot s;
    s.budget_total = budget_total_;
    s.reclaimable = reclaimable_;
    for (std::size_t i = 0; i < kResourceClassCount; ++i) {
        s.used[i] = used_[i];
        s.reserved[i] = reserved_[i];
        // kReclaimable 是影子计数，**不加进 used_total**（I-C）。
        if (i != static_cast<std::size_t>(ResourceClass::kReclaimable)) {
            s.used_total += used_[i];
            s.reserved_total += reserved_[i];
        }
    }
    return s;
}

bool ResourceLedger::invariant_holds() const
{
    const LedgerSnapshot s = snapshot();
    // 写成减法形式，避免 used+reserved 溢出后误判为"没超"。
    if (s.used_total > s.budget_total) {
        return false;
    }
    return s.reserved_total <= s.budget_total - s.used_total;
}

} // namespace application
} // namespace dva
