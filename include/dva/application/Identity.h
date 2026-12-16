// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 文件身份三层（P5-S0-10，对应 P5 详细设计 §8.3.2 / §A.1 / ADR-P5-C）
//
// 三个类型、三个用途、三个生命周期，**不得互相替代**：
//   L1 `DiscoveryKey`        —— 去重键。只由文件系统元数据构成，**不含哈希**。
//   L2 `FileIdentity`        —— T1 准入时冻结的身份，台账/归档/结果/对比的追溯主体。
//   L3 `ContentFingerprint`  —— 内容级身份，**允许缺席**（缺席是追溯降级，不是错误）。
//
// 为什么不能合成一个键：v2.2 把哈希拼进去重键，于是"哈希从未计算"变成"已计算"
// 之后同一个文件变成另一个文件，seen / in_flight / ledger.find / 归档匹配四处
// 同时失效（F-47 的判据就是 `key.str()` 前后逐字节相同）。

#pragma once

#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>

namespace dva {
namespace application {

enum class FingerprintState {
    kOk = 0,
    kUnavailable = 1,
    kChangedDuringRead = 2,
    kFailed = 3,
};

/// L1 发现键：同一文件在其生命周期内**恒定**（哈希从"未计算"变"已计算"不改键）。
struct DiscoveryKey
{
    std::string stable_source_id; // 规范化来源标识（不含用户名等敏感段）
    std::string canonical_path; // 规范化路径（日志按脱敏规则输出）
    std::uint64_t size = 0;
    std::int64_t mtime_unix_ns = 0; // 不用 CreationTime（网络共享常为 0）
    std::uint8_t key_version = 1;

    /// "v1|<canonical_path>|<size>|<mtime_ns>"。**无哈希段**——GATE-P5-21 的
    /// grep 断言查的就是这里。
    std::string str() const;

    bool same_file_as(const DiscoveryKey &other) const noexcept;
    bool operator==(const DiscoveryKey &other) const noexcept;
};

/// L3 内容指纹：允许缺席。缺席时 `value` **必须为空**（禁止写半截哈希）。
struct ContentFingerprint
{
    std::string algo; // "blake3-256" / "xxh3-64" / ""（未计算）
    std::string value; // 仅 state==kOk 时非空
    FingerprintState state = FingerprintState::kUnavailable;
    std::uint64_t bytes_hashed = 0; // 计算范围（全量 = size；抽样时 < size）
    std::string scope; // "full" | "head_tail_64m" | "none"
};

/// L2 冻结身份：T1 准入时冻结，此后只读。
struct FileIdentity
{
    DiscoveryKey key; // 嵌入 L1：可随时重算发现键并与冻结值比对
    ContentFingerprint content;
    std::int64_t frozen_at_unix_ns = 0;
    std::uint8_t identity_version = 2; // v1 = L1+L3 混在一个结构里的旧形态

    bool has_content_hash() const noexcept { return content.state == FingerprintState::kOk; }

    /// 稳定追溯串：`key.str() + "|" + algo:value`，未计算哈希时为 `key.str() + "|nohash"`。
    /// 哈希回填后 trace_id 变、key 不变——这正是三层分离要证明的性质。
    std::string trace_id() const;
};

enum class AdmissionRejectReason {
    kUnstable = 0, // 仍在写入（quiet_ms 未满足）
    kIncomplete = 1, // 长度/结构不完整（含空文件）
    kBelowMinBytes = 2, // 低于 min_bytes（默认 0，即不启用）
    kFormatUnsupported = 3,
    kAlreadyProcessed = 4, // 幂等命中（不是错误）
    kQuotaExceeded = 5,
    kPolicyBlocked = 6,
    // ---- v2.4（P5-S2-02）追加：S0 冻结的七值表达不了 §10.2 的六条拒绝路径 ----
    //
    // §10.2 的伪代码里有 `reject(Unreadable)` 与 `reject(InFlight)` 两条，
    // 而 S0 冻结的枚举里没有对应值。缺了它们的后果不是"少个名字"：
    // 实施者只能把 `InFlight` 映射成 `kPolicyBlocked`（→ 被 §10.1.1 判成**永久**
    // 拒绝并 `mark_abandoned`），于是"同一文件被两路扫描同时看到"会变成
    // "这个文件永远不再处理"。分类错了，重试策略就跟着错。
    //
    // **追加在末尾、保留 0..6 的既有取值**：任何按整数落盘/比较的地方
    // （journal、诊断、测试基线）都不会因为这次扩展而改变含义。
    kUnreadable = 7, // 试开句柄失败（权限/被占用/介质错误）→ 暂时性
    kInFlight = 8, // 同一 L1 键已有任务在跑 → 暂时性
};

/// 准入阶段（进程内）。v2.3 的**七态**：v2.2 漏了 `kRejected`，于是"M2 说现在
/// 不行"之后没有任何回退边，监控会话处理 0 个文件（终审 AUDIT-B1 / F-51）。
enum class AdmissionStage {
    kDiscovered = 0,
    kPendingAdmission = 1, // 已登记待入队，try_push 尚未成功（journal 有记录）
    kEnqueued = 2,
    kRejected = 3, // M2 判过但当时不满足，**可重试**
    kProcessed = 4, // 已有台账记录（跨进程幂等命中）
    kBaseline = 5, // 首启基线：故意不处理（kOnlyNew）
    kAbandoned = 6, // 重试超限，已显式放弃（可见，需人工）
};

/// M1 持有的进程内状态机，**唯一能改 AdmissionStage 的地方**。
struct ISeenSet
{
    virtual ~ISeenSet() = default;

    virtual AdmissionStage stage_of(const DiscoveryKey &key) const = 0;
    virtual void mark_baseline(const DiscoveryKey &key) = 0;
    virtual void mark_pending_admission(const DiscoveryKey &key) = 0;
    virtual void mark_enqueued(const DiscoveryKey &key) = 0;
    virtual void mark_processed(const DiscoveryKey &key) = 0;

    /// 准入被拒：回到可重试态。attempts 由 seen 自己累计——放在 FileCandidate 上
    /// 会随候选副本丢失。
    virtual void mark_admission_rejected(const DiscoveryKey &key, AdmissionRejectReason reason) = 0;
    virtual std::uint32_t admission_attempts(const DiscoveryKey &key) const = 0;
    virtual void mark_abandoned(const DiscoveryKey &key) = 0;

    /// 不变式 I-12 的自检：七态计数之和必须等于本轮枚举到的文件数。
    virtual std::map<AdmissionStage, std::uint64_t> stage_counts() const = 0;
};

struct AdmissionDecision
{
    DiscoveryKey key; // L1：用于 seen / in_flight / 观察表
    FileIdentity identity; // L2：T1 冻结的身份（accepted 时有效）
    bool accepted = false;
    std::optional<AdmissionRejectReason> reason;
    std::string detail_zh;
    std::int64_t decided_at_unix_ns = 0;
    std::uint32_t scan_epoch = 0;
};

/// 规范化路径：只做"分隔符统一 + 去掉 `.` 段"，**不做** realpath（会跟随符号链接，
/// 让"同一文件的两个链接"变成两个身份，与去重目标相反）。
std::string canonicalize_path(const std::string &raw_path);

/// 由文件系统元数据派生 L1 键（不含哈希）。
DiscoveryKey make_discovery_key(std::string stable_source_id, std::string canonical_path,
                                std::uint64_t size, std::int64_t mtime_unix_ns);

/// `ISeenSet` 的进程内实现（P5-S2-02）。
///
/// 为什么实现放在 `Identity.h` 而不是新开一个头：`ISeenSet` 是**冻结端口**，
/// 它唯一的实现与端口同处一文件，读的人一眼能看见"状态只能这样改"。
/// 另外 `mark_admission_rejected` 的 attempts 计数是 `kRejected → kAbandoned`
/// 这条边的唯一数据来源（§10.1.1 硬规则 2），放在别处就会有人从候选上再数一遍。
///
/// **`kDiscovered` 不进表**：它表示"目录里被枚举到、尚未登记"，每轮重算。
/// 因此 `stage_counts()` 里它的计数恒为 0——这不是缺陷，而是"未登记"的
/// 正确定义。I-12 的完整表述是"任一被枚举到的文件，**任一时刻**处于七态之一"，
/// 其中"不在表里"就等于 `kDiscovered`。
class SeenSet final : public ISeenSet
{
public:
    AdmissionStage stage_of(const DiscoveryKey &key) const override;
    void mark_baseline(const DiscoveryKey &key) override;
    void mark_pending_admission(const DiscoveryKey &key) override;
    void mark_enqueued(const DiscoveryKey &key) override;
    void mark_processed(const DiscoveryKey &key) override;
    void mark_admission_rejected(const DiscoveryKey &key, AdmissionRejectReason reason) override;
    std::uint32_t admission_attempts(const DiscoveryKey &key) const override;
    void mark_abandoned(const DiscoveryKey &key) override;
    std::map<AdmissionStage, std::uint64_t> stage_counts() const override;

    /// 表里当前的键数（诊断用）。
    std::size_t size() const;
    /// 某个键是否在表里（`kDiscovered` 与"在表里"互斥，用它可以分辨）。
    bool contains(const DiscoveryKey &key) const;
    void clear();

private:
    struct Entry
    {
        AdmissionStage stage = AdmissionStage::kDiscovered;
        std::uint32_t attempts = 0;
    };
    mutable std::mutex mu_;
    std::map<std::string, Entry> entries_;
};

} // namespace application
} // namespace dva
