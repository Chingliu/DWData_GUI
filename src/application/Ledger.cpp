// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 台账端口的内存实现（P5-S2-02）。
//
// 为什么 S2 就需要一个能跑的台账：M2 的幂等命中（`AlreadyProcessed`）必须有
// 东西可查，否则 F-51/SC-03 的"重启不重放"在 S2 就无从测起，而那条性质
// 一旦推迟到 S3 才发现问题，S2 的准入逻辑就要重写。

#include "dva/application/ports/LedgerSink.h"

#include <utility>

namespace dva {
namespace application {

const char *to_string(ArchiveState state) noexcept
{
    switch (state) {
    case ArchiveState::kNotRequired:
        return "not_required";
    case ArchiveState::kPending:
        return "pending";
    case ArchiveState::kCopying:
        return "copying";
    case ArchiveState::kCopied:
        return "copied";
    case ArchiveState::kVerified:
        return "verified";
    case ArchiveState::kFailed:
        return "failed";
    }
    return "unknown";
}

const char *to_string(LedgerState state) noexcept
{
    switch (state) {
    case LedgerState::kNotRequired:
        return "not_required";
    case LedgerState::kPending:
        return "pending";
    case LedgerState::kCommitted:
        return "committed";
    case LedgerState::kFailed:
        return "failed";
    }
    return "unknown";
}

bool InMemoryLedgerSink::record(const ArchiveRecord &record, std::string *err)
{
    std::lock_guard<std::mutex> lock(mu_);
    if (fail_records_ > 0) {
        --fail_records_;
        if (err != nullptr) {
            *err = "disk_full";
        }
        return false;
    }
    const std::string key = record.ledger_key();
    const auto it = records_.find(key);
    if (it != records_.end() && it->second.archive_state == ArchiveState::kVerified) {
        // 已校验过的行**不再改写**：覆盖会让"已经归档并校验过的记录"被一次重试
        // 改写成 `kPending`，于是下一次 `find` 又认为没处理过——重复归档从这里开始。
        return true;
    }

    ArchiveRecord stored = record;
    if (it != records_.end()) {
        // 允许 `kFailed → kVerified` 升级（S3-02 的重试路径）。序号沿用首次分配，
        // 不因为状态升级而变成"另一条记录"。
        stored.archive_id = it->second.archive_id;
        it->second = stored;
        return true;
    }
    stored.archive_id = ++next_id_;
    records_.emplace(key, stored);
    return true;
}

bool InMemoryLedgerSink::find(const DiscoveryKey &key, ArchiveRecord *out)
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = records_.find(key.str());
    if (it == records_.end()) {
        return false;
    }
    if (out != nullptr) {
        *out = it->second;
    }
    return true;
}

void InMemoryLedgerSink::fail_next_record(int times)
{
    std::lock_guard<std::mutex> lock(mu_);
    fail_records_ = times;
}

std::size_t InMemoryLedgerSink::size() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return records_.size();
}

void InMemoryLedgerSink::clear()
{
    std::lock_guard<std::mutex> lock(mu_);
    records_.clear();
}

} // namespace application
} // namespace dva
