// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 文件准入实现（P5-S2-02）。
//
// 判定顺序与 §10.2 的伪代码一致，**只有一处刻意的重排**（空文件检查挪到
// 稳定性门之后），理由写在 `decide()` 里对应位置。

#include "dva/application/FileAdmission.h"

#include <utility>

namespace dva {
namespace application {

bool is_permanent(AdmissionRejectReason reason) noexcept
{
    switch (reason) {
    case AdmissionRejectReason::kBelowMinBytes:
    case AdmissionRejectReason::kIncomplete:
    case AdmissionRejectReason::kFormatUnsupported:
    case AdmissionRejectReason::kPolicyBlocked:
    case AdmissionRejectReason::kAlreadyProcessed:
        return true;
    case AdmissionRejectReason::kUnstable:
    case AdmissionRejectReason::kInFlight:
    case AdmissionRejectReason::kUnreadable:
    // 队列满不是文件的问题，重试有意义（§10.1 的 `retry` 队列就是为它准备的）。
    case AdmissionRejectReason::kQuotaExceeded:
        return false;
    }
    return true;
}

const char *to_string(AdmissionRejectReason reason) noexcept
{
    switch (reason) {
    case AdmissionRejectReason::kUnstable:
        return "unstable";
    case AdmissionRejectReason::kIncomplete:
        return "incomplete";
    case AdmissionRejectReason::kBelowMinBytes:
        return "below_min_bytes";
    case AdmissionRejectReason::kFormatUnsupported:
        return "format_unsupported";
    case AdmissionRejectReason::kAlreadyProcessed:
        return "already_processed";
    case AdmissionRejectReason::kQuotaExceeded:
        return "quota_exceeded";
    case AdmissionRejectReason::kPolicyBlocked:
        return "policy_blocked";
    case AdmissionRejectReason::kUnreadable:
        return "unreadable";
    case AdmissionRejectReason::kInFlight:
        return "in_flight";
    }
    return "unknown";
}

// ---------------------------------------------------------------- FileCandidate

FileCandidate FileCandidate::from_key(const DiscoveryKey &key)
{
    FileCandidate cand;
    cand.path = key.canonical_path;
    cand.size = key.size;
    cand.mtime_unix_ns = key.mtime_unix_ns;
    // creation_unix_ns **故意留 0**：键里没有它（§8.3.2 明令不得用创建时间去重，
    // 网络共享上它常为 0）。从键反查时若凭空补一个值，就会造出"重试路径与
    // 首次发现路径的候选不同"的假象。
    cand.key = key;
    return cand;
}

// ---------------------------------------------------------------- InFlightSet

bool InFlightSet::insert(const DiscoveryKey &key)
{
    return keys_.emplace(key.str(), key).second;
}

bool InFlightSet::erase(const DiscoveryKey &key)
{
    return keys_.erase(key.str()) > 0;
}

bool InFlightSet::contains(const DiscoveryKey &key) const
{
    return keys_.find(key.str()) != keys_.end();
}

// ---------------------------------------------------------------- FileAdmission

FileAdmission::FileAdmission(IClock &clock, IDirectoryProbe &probe, ILedgerSink *ledger,
                             ISeenSet *seen, StabilityPolicy policy)
    : clock_(clock), probe_(probe), ledger_(ledger), seen_(seen), policy_(policy)
{
}

void FileAdmission::set_fingerprint_provider(FingerprintProvider provider)
{
    fingerprint_ = std::move(provider);
}

AdmissionDecision FileAdmission::decide(const FileCandidate &cand, const InFlightSet &in_flight)
{
    const DiscoveryKey &key = cand.key;
    const std::string ks = key.str();

    // ---- 1 大小下限（默认 0 = 不启用）----
    //
    // 旧系统的 1 MiB 阈值把"小试验文件"静默漏掉了。保留这个能力但默认关闭，
    // 且**拒绝原因必须可见**（`kBelowMinBytes` 是永久拒绝，会进诊断）。
    if (policy_.min_bytes > 0 && cand.size < policy_.min_bytes) {
        return finish(cand, false, AdmissionRejectReason::kBelowMinBytes,
                      "低于最小字节数 " + std::to_string(policy_.min_bytes), {});
    }

    // ---- 2 观察表（稳定性）----
    const std::int64_t now = clock_.monotonic_ms();
    auto it = observe_.find(ks);
    if (it == observe_.end()) {
        observe_[ks] = Observation{ now, cand.size, cand.mtime_unix_ns };
        // 第一次见到**永远**先等。这一条正是 AUDIT-B1 的触发点：它必然被拒，
        // 所以 §10.1.1 的 `kRejected` 可重试态不是可选项。
        return finish(cand, false, AdmissionRejectReason::kUnstable, "首次观察到，等待稳定窗口",
                      {});
    }
    if (cand.size != it->second.size || cand.mtime_unix_ns != it->second.mtime_unix_ns) {
        it->second = Observation{ now, cand.size, cand.mtime_unix_ns };
        return finish(cand, false, AdmissionRejectReason::kUnstable, "大小或修改时间仍在变化", {});
    }
    if (now - it->second.since_ms < policy_.quiet_ms) {
        return finish(cand, false, AdmissionRejectReason::kUnstable,
                      "稳定窗口未满 " + std::to_string(policy_.quiet_ms) + " ms", {});
    }

    // ---- 3 空文件（**位置从 §10.2 的第 2 步挪到这里**）----
    //
    // §10.2 的伪代码把 `size == 0 → EmptyFile, permanent=true` 放在稳定性门之前。
    // 那个顺序有一个必然发生的坏结果：拷贝中的文件**一开始就是 0 字节**，
    // 首次扫描就会命中这条、被判成**永久**拒绝并 `mark_abandoned`，
    // 于是这个文件永远不会再被准入——与 §10.1.1 修掉的 AUDIT-B1 是同一个症状，
    // 只是入口不同。
    //
    // 挪到稳定性门之后，语义变成："0 字节**持续了 quiet_ms** 才算空文件"。
    // 分类（`kIncomplete` 永久）不变，只是让它有资格等到"确实一直是空的"。
    // 这不是放宽，而是把"还没写完"与"写完了但是空的"分开——前者 `kUnstable`，
    // 后者 `kIncomplete`。
    if (cand.size == 0) {
        return finish(cand, false, AdmissionRejectReason::kIncomplete, "空文件（0 字节）", {});
    }

    // ---- 4 可读性 ----
    if (policy_.require_readable) {
        std::string err;
        if (!probe_.try_open_read(cand.path, &err)) {
            // **不删观察记录**：下一轮再试，稳定窗口不重来。
            return finish(cand, false, AdmissionRejectReason::kUnreadable,
                          err.empty() ? "无法打开文件" : err, {});
        }
    }

    // ---- 5 在途 ----
    if (in_flight.contains(key)) {
        return finish(cand, false, AdmissionRejectReason::kInFlight, "同一文件已在处理中", {});
    }

    // ---- 6 台账幂等（跨进程）----
    //
    // 判据是 `ledger_state == kCommitted`，不是"记录存在"：归档可能已经写下
    // 一条 `kPending`/`kFailed` 的记录，那不代表这个文件被处理完了。
    if (ledger_ != nullptr) {
        ArchiveRecord rec;
        if (ledger_->find(key, &rec) && rec.ledger_state == LedgerState::kCommitted) {
            observe_.erase(ks);
            return finish(cand, false, AdmissionRejectReason::kAlreadyProcessed, "台账已有完成记录",
                          {});
        }
    }

    // ---- 7 T1 身份冻结（此后只读）----
    FileIdentity frozen;
    frozen.key = key;
    frozen.content = fingerprint_ ? fingerprint_(cand.path) : ContentFingerprint{};
    frozen.frozen_at_unix_ns = clock_.wallclock_unix_ms() * 1000000LL;
    frozen.identity_version = 2;

    observe_.erase(ks);
    return finish(cand, true, std::nullopt, {}, std::move(frozen));
}

void FileAdmission::on_admission_decision(const AdmissionDecision &decision)
{
    if (seen_ == nullptr) {
        return;
    }
    if (decision.accepted) {
        seen_->mark_enqueued(decision.key);
        return;
    }
    if (!decision.reason.has_value()) {
        // 无原因却不接受 = 实现缺陷。当成暂时性拒绝（最保守），而不是
        // 静默当成功——后者会让文件消失。
        seen_->mark_admission_rejected(decision.key, AdmissionRejectReason::kUnstable);
        return;
    }
    switch (*decision.reason) {
    case AdmissionRejectReason::kAlreadyProcessed:
        seen_->mark_processed(decision.key);
        return;
    case AdmissionRejectReason::kBelowMinBytes:
    case AdmissionRejectReason::kIncomplete:
    case AdmissionRejectReason::kFormatUnsupported:
    case AdmissionRejectReason::kPolicyBlocked:
        // 永久性：直接放弃并报出（§10.1.1 硬规则 1）。
        seen_->mark_abandoned(decision.key);
        return;
    case AdmissionRejectReason::kUnstable:
    case AdmissionRejectReason::kInFlight:
    case AdmissionRejectReason::kUnreadable:
    case AdmissionRejectReason::kQuotaExceeded:
        seen_->mark_admission_rejected(decision.key, *decision.reason);
        return;
    }
}

void FileAdmission::release_in_flight(InFlightSet &in_flight, const DiscoveryKey &key)
{
    in_flight.erase(key);
}

AdmissionDecision FileAdmission::finish(const FileCandidate &cand, bool accepted,
                                        std::optional<AdmissionRejectReason> reason,
                                        std::string detail, FileIdentity identity)
{
    AdmissionDecision decision;
    decision.key = cand.key;
    decision.accepted = accepted;
    decision.reason = reason;
    decision.detail_zh = std::move(detail);
    decision.identity = std::move(identity);
    decision.decided_at_unix_ns = clock_.wallclock_unix_ms() * 1000000LL;
    decision.scan_epoch = 0; // 由 M1 在消费时填（M2 不知道轮次）

    // 唯一出口：先回写，再返回。顺序不能反——"返回了但没回写"就是 AUDIT-B1。
    on_admission_decision(decision);
    return decision;
}

} // namespace application
} // namespace dva
