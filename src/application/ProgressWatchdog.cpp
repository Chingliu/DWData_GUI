// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 前进性看门狗实现（P5-S1，§6.5 / I-10、F-24）

#include "dva/application/ProgressWatchdog.h"

#include <string>

namespace dva {
namespace application {

ProgressWatchdog::ProgressWatchdog(IClock *clock, IDiagnosticsSink *diag)
    : ProgressWatchdog(clock, diag, Config{})
{
}

ProgressWatchdog::ProgressWatchdog(IClock *clock, IDiagnosticsSink *diag, const Config &config)
    : clock_(clock), diag_(diag), config_(config)
{
}

void ProgressWatchdog::watch(TaskId tid, std::int64_t now_ms)
{
    std::lock_guard<std::mutex> lock(mu_);
    Record record;
    record.last_beat_ms = now_ms;
    record.reported = false;
    records_[tid] = record; // 重复 watch 视作重新开始（重启的同一 id 不会误报）
}

void ProgressWatchdog::beat(TaskId tid, std::int64_t now_ms)
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = records_.find(tid);
    if (it == records_.end()) {
        // 没 watch 过就 beat：说明调用方漏了 watch。**补一条记录**而不是忽略——
        // 忽略会让这个任务永远不被看门狗盯着，而"漏 watch"本身是要修的缺陷。
        Record record;
        record.last_beat_ms = now_ms;
        records_[tid] = record;
        return;
    }
    it->second.last_beat_ms = now_ms;
    it->second.reported = false; // 有进展 → 允许下次卡住时再报
}

void ProgressWatchdog::forget(TaskId tid)
{
    std::lock_guard<std::mutex> lock(mu_);
    records_.erase(tid);
}

std::vector<TaskId> ProgressWatchdog::scan(std::int64_t now_ms)
{
    std::vector<TaskId> fresh;
    std::lock_guard<std::mutex> lock(mu_);
    for (auto &kv : records_) {
        if (kv.second.reported) {
            continue;
        }
        // **严格大于**：恰好等于阈值不算卡。用例在 `now == threshold` 这一格上
        // 断言"不报"，否则"阈值 5000"实际生效的是 4999。
        if (now_ms - kv.second.last_beat_ms <= config_.stall_threshold_ms) {
            continue;
        }
        kv.second.reported = true;
        ++reports_;
        fresh.push_back(kv.first);
        if (diag_ != nullptr) {
            const std::string subject = "t-" + std::to_string(kv.first);
            const std::string detail = "no progress for "
                    + std::to_string(now_ms - kv.second.last_beat_ms) + " ms" + " (threshold "
                    + std::to_string(config_.stall_threshold_ms) + " ms)";
            // error 级：卡死是"要人管"的事，不是提示。
            diag_->note(subject.c_str(), "task_stalled", detail.c_str(),
                        static_cast<std::int64_t>(kv.first), DiagLevel::kError);
        }
    }
    return fresh;
}

bool ProgressWatchdog::is_stalled(TaskId tid, std::int64_t now_ms) const
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = records_.find(tid);
    if (it == records_.end()) {
        return false; // 不跟踪的任务不可能是"卡住"——它压根不在跑
    }
    return now_ms - it->second.last_beat_ms > config_.stall_threshold_ms;
}

std::size_t ProgressWatchdog::watching() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return records_.size();
}

std::uint64_t ProgressWatchdog::stall_reports() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return reports_;
}

} // namespace application
} // namespace dva
