// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 文件准入（P5-S2-02，对应 P5 详细设计 §10.2、§10.1.1、§A.1、F-02、F-47）
//
// ## 这个模块存在的唯一理由
//
// 旧系统 `DataAnalyse.cs:118` 的判定是
//
//     if (size >= fileSize || i == sortedFiles.Length - 1) { 处理 }
//
// 那个 `|| (i == last)` 让**排序后最新的那个文件**绕过 1 MB 检查——而它恰好
// 最可能是正在写入的文件。于是"半写入文件被解析"不是偶发，而是每次批量分析
// 必然发生的最后一格（附录 B 表 B-1）。F-02 就是这条的判据：
// **列表末位的 `size - 1` 文件必须仍被拒绝**，位置不构成豁免。
//
// 新系统用"连续 quiet_ms 内 size+mtime 不变"取代大小阈值猜测。位置、顺序、
// 是否是最后一个——全都不参与判定。
//
// ## 判决只能有一个出口
//
// §10.1.1 的阻断级缺陷（AUDIT-B1）是"判过但没回写"，于是被拒的文件被永久钉死、
// 监控会话处理 0 个文件。修法是把回写做成**唯一出口**：`decide()` 里每一个
// `return` 都必须经过 `decide_or_reject()`，它在写回 `ISeenSet` 之后才返回。
// 本实现里没有任何一处直接 `return AdmissionDecision`——这是可以 grep 的。
//
// ## 永久性拒绝与暂时性拒绝必须分开
//
// §10.1.1 的三条硬规则第 1 条：`kBelowMinBytes` / `kFormatUnsupported` /
// `kPolicyBlocked` 重试一万次也不会变。把它们混进重试池，每轮都在重试一个
// 永远不会成功的文件；反过来把 `kUnstable` 当永久的，就是 AUDIT-B1 重演。
// 分类表在 `is_permanent()` 里，**只有一处**。

#pragma once

#include "dva/application/Identity.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DirectoryProbe.h"
#include "dva/application/ports/LedgerSink.h"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace dva {
namespace application {

/// 稳定性策略（§10.2）。
struct StabilityPolicy
{
    /// size + mtime **连续不变**的最短时间。第一次见到一个文件时永远先等，
    /// 无论它看起来多"稳定"——因为"第一次看见"本身就说明它可能是刚出现的。
    std::int64_t quiet_ms = 2000;
    /// 试开一次只读句柄。关掉它只该用于"读权限与写入方无关"的场景；
    /// 默认开，因为"文件存在但打不开"是最常见的半成品形态。
    bool require_readable = true;
    /// 准入重试上限。超限转 `kAbandoned`（**可见的放弃**，不是静默丢弃）。
    std::uint32_t max_admission_retries = 8;
    /// 低于这个字节数直接永久拒绝。**默认 0 = 不启用**：旧系统的 1 MiB 阈值
    /// 会静默漏掉小试验文件（附录 B 表 B-1）。启用时拒绝原因必须可见。
    std::uint64_t min_bytes = 0;
};

/// M1 枚举出的候选（§A.7.1）。`path` 是**未规范化**的原始路径，
/// 规范化在 M2 做（`canonicalize_path`）——两处都做会产生两个"规范形式"。
struct FileCandidate
{
    std::string path;
    std::uint64_t size = 0;
    std::int64_t mtime_unix_ns = 0;
    std::int64_t creation_unix_ns = 0;
    DiscoveryKey key; // L1，**不含哈希**

    /// 由键反查（重试队列用）：不重新 stat，避免"重试时 mtime 已变 → 键已变"。
    static FileCandidate from_key(const DiscoveryKey &key);
};

/// 在途集合（L1 键集合）。M1 的 `in_flight`（§10.2 输入表）。
///
/// 用 `DiscoveryKey::str()` 做元素而不是裸结构：`DiscoveryKey` 里有
/// `std::string`，放进 `std::set` 需要全序；而"全序"如果按字段逐个比，
/// 就会与 `str()` 的语义漂移（将来加字段忘了改比较器）。以 `str()` 为唯一
/// 序来源，去重与 `ledger_key()` 用的是同一个字符串。
class InFlightSet
{
public:
    bool insert(const DiscoveryKey &key);
    bool erase(const DiscoveryKey &key);
    bool contains(const DiscoveryKey &key) const;
    std::size_t size() const { return keys_.size(); }
    void clear() { keys_.clear(); }

private:
    std::map<std::string, DiscoveryKey> keys_;
};

/// 内容指纹提供者。**允许返回 `kUnavailable`**——准入阶段不强制算哈希
/// （§10.2 的边界：109 MB 的 `.dxd` 全量哈希约 0.3 s，151 个文件串行会把
/// 扫描周期拖死）。默认实现恒返回 `kUnavailable`。
///
/// 为什么是 `std::function` 而不是端口：它只有一个方法、无生命周期、
/// 无失败状态机。为它新增一个端口会让 A.0 多一个"只有一个方法的端口"，
/// 而端口清单是**冻结**的（ADR-0018 v2 定为 10 个）。
using FingerprintProvider = std::function<ContentFingerprint(const std::string &path)>;

/// 判定结果 = `AdmissionDecision`（§A.1 已定义）+ 是否永久拒绝。
///
/// `permanent` 不进 `AdmissionDecision`（那是冻结类型），而是由
/// `is_permanent(reason)` 从原因推出——**分类只有一处**。
bool is_permanent(AdmissionRejectReason reason) noexcept;
const char *to_string(AdmissionRejectReason reason) noexcept;

class FileAdmission
{
public:
    /// 四个依赖全部用引用/指针：
    ///   * `clock` / `probe` 引用（缺了就不该构造出对象）；
    ///   * `ledger` 可空——纯"稳定性"单测不需要台账，此时幂等命中不存在；
    ///   * `seen` 可空——不接监控会话时不需要回写，但那样就**失去**了
    ///     §10.1.1 的可重试性，所以生产装配必须传。
    FileAdmission(IClock &clock, IDirectoryProbe &probe, ILedgerSink *ledger, ISeenSet *seen,
                  StabilityPolicy policy);

    /// 判决。**每个出口都经 `decide_or_reject()`**（§10.1.1）。
    AdmissionDecision decide(const FileCandidate &cand, const InFlightSet &in_flight);

    /// §10.1.1 的唯一回写出口。`decide()` 内部调用；也允许 M1 在
    /// "入队成功但 M2 没跑"的情况下自行调用（罕见，但接口必须存在）。
    void on_admission_decision(const AdmissionDecision &decision);

    /// 解析完成（或任务终结）后把键移出在途集合。**必须**与 `admit` 成对，
    /// 否则该文件永远不会被再次准入（`kInFlight` 永远命中）。
    void release_in_flight(InFlightSet &in_flight, const DiscoveryKey &key);

    /// 观察表当前大小（诊断用：泄漏的观察记录会让内存随文件数线性增长）。
    std::size_t observing() const { return observe_.size(); }

    const StabilityPolicy &policy() const noexcept { return policy_; }
    void set_policy(const StabilityPolicy &policy) { policy_ = policy; }

    /// 注入内容指纹提供者（S3 归档校验与 F-47 需要）。默认恒 `kUnavailable`。
    void set_fingerprint_provider(FingerprintProvider provider);

    /// 供测试推进"观察起点"用的快照（只读）。
    struct Observation
    {
        std::int64_t since_ms = 0;
        std::uint64_t size = 0;
        std::int64_t mtime_unix_ns = 0;
    };
    std::map<std::string, Observation> observations() const { return observe_; }

private:
    /// 唯一出口：写回 seen（若接了）之后返回决策。
    ///
    /// `decide()` 里**没有一处**直接构造 `AdmissionDecision` 返回——全部经这里。
    /// 这条纪律可以 grep（`grep -n "return .*AdmissionDecision"` 只应命中本函数）。
    AdmissionDecision finish(const FileCandidate &cand, bool accepted,
                             std::optional<AdmissionRejectReason> reason, std::string detail,
                             FileIdentity identity);

    IClock &clock_;
    IDirectoryProbe &probe_;
    ILedgerSink *ledger_ = nullptr;
    ISeenSet *seen_ = nullptr;
    StabilityPolicy policy_;
    FingerprintProvider fingerprint_;

    /// 观察表：按 L1 键存。**哈希不参与**（`DiscoveryKey` 里本来就没有哈希段）。
    std::map<std::string, Observation> observe_;
};

} // namespace application
} // namespace dva
