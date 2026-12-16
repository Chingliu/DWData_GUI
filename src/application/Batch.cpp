// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 批次计数与终态判定（P5-S0-10，对应 P5 详细设计 §3.3.1）
//
// 只做纯函数推导：不改结构体、不查队列、不看时钟。终态判定的**顺序即优先级**，
// 顺序错了会出现"用户取消却显示失败"这类让人以为系统故障的结论。

#include "dva/application/Batch.h"

namespace dva {
namespace application {

bool BatchOutcome::disposed() const noexcept
{
    return static_cast<std::uint64_t>(accepted) + rejected + skipped == planned;
}

bool BatchOutcome::all_succeeded() const noexcept
{
    return accepted > 0 && succeeded == accepted && failed == 0 && cancelled == 0 && rejected == 0
            && skipped == 0;
}

bool BatchOutcome::all_rejected() const noexcept
{
    // `planned > 0` 是必要条件：空批次根本不该被创建（F-09），
    // 若它意外走到了这里，"0 个计划项全被拒"是个没有意义的真。
    return planned > 0 && accepted == 0 && rejected > 0 && skipped + rejected == planned;
}

BatchState BatchOutcome::finalize(bool cancel_requested) const noexcept
{
    // 顺序不可交换（§3.3.1）：先看"有没有被人叫停"，再看"结果好不好"。
    if (cancel_requested && succeeded == 0) {
        return BatchState::kCancelled;
    }
    if (accepted > 0 && succeeded == accepted) {
        return BatchState::kSucceeded;
    }
    if (succeeded > 0) {
        return BatchState::kPartiallySucceeded;
    }
    if (cancelled > 0) {
        return BatchState::kCancelled;
    }
    // accepted == 0 表示全部被拒（F-09/AllRejected）；否则是全部执行失败。
    // 两者都是 Failed，但诊断文案不同（由 first_error_code 区分）。
    return BatchState::kFailed;
}

} // namespace application
} // namespace dva
