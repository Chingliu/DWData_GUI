// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 台账端口（P5-S2-02，对应 P5 详细设计 §A.2、§8.3.2、§10.2）
//
// ## 这个端口为什么在 S2 就出现（计划里归 S3）
//
// §10.2 的 M2 输入表第一行就写着"`ILedgerSink&`（查已处理）"——准入判定的
// 幂等命中（`AlreadyProcessed`）没有它就无法实现。计划把 `ILedgerSink` 排在
// S3，是按"谁实现台账"排的（SQLite 属 P7，S3 做 `ArchiveService`）；
// 但**端口**是 M2 的编译期依赖，晚到 S3 就意味着 S2 要么用 `nullptr` 假装
// 幂等不存在，要么临时造一个假类型（后者会让 A.0 出现第二个同名类型）。
//
// 所以这里只落**端口 + 内存实现**，不落 `ArchiveService`（S3 的事）。
//
// ## 幂等键是 L1 `DiscoveryKey`，不是 L2 `FileIdentity`
//
// §8.3.2 硬规则 1。这一条在文档里前后不一致过：§10.4 的终审 FIX 注释明确写
// "v2.2 这里传的是 identity，与 §10.1 的 `ledger.find(key)` 类型不一致"，
// 而 A.2 的签名恰好是 `find(const FileIdentity&)`。
//
// 本实现以 **L1 键为主签名**，并保留一个 `find(const FileIdentity&)` 的重载
// 转发到 `identity.key`。理由：M2 在**冻结身份之前**就要查台账（查到了就
// 根本不冻结），此时手里只有 L1 键。反过来（拿 identity 查）是 S3 归档路径的
// 自然写法，重载让它不必自己写 `.key`。两条路径落到同一个 map 上，
// **不存在两个键空间**。

#pragma once

#include "dva/application/Identity.h"
#include "dva/application/Types.h"

#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>

namespace dva {
namespace application {

// `ArchiveState` / `LedgerState` 定义在 `Types.h`：`AnalysisResult` 要携带
// `archive_state`，而结果契约不该反向依赖存储端口。这里只是使用它们。

/// 台账记录（§A.2）。`archive_state` 与 `ledger_state` **分离可查**：
/// "文件拷过去了"与"这件事被记下来了"是两个独立事实，合成一个布尔就会
/// 出现"归档成功但台账没写"被当成成功（S3 的 SC-10 抓的就是这个）。
struct ArchiveRecord
{
    std::uint64_t archive_id = 0;
    FileIdentity identity; // 幂等键（内部用 identity.key，即 L1）
    TestRunId run = 0;
    std::optional<BatchId> batch;
    std::uint32_t test_item_index = 0;
    std::string item_dir;
    ArchiveState archive_state = ArchiveState::kNotRequired;
    LedgerState ledger_state = LedgerState::kNotRequired;
    std::string failure_code;
    std::uint64_t bytes_written = 0;
    std::string archived_hash;
    std::string verify_level; // "strong" | "weak"

    /// 幂等键。**不是** archive_id：id 是自增序号，同一文件重算会得到新 id。
    std::string ledger_key() const { return identity.key.str(); }
};

struct ILedgerSink
{
    virtual ~ILedgerSink() = default;

    /// 幂等：同一 `identity.key` 重复 record **不产生第二条**。
    ///
    /// "不产生第二条"约束的是**行数**，不是"这一行永不变"。已 `kVerified` 的行
    /// 不再改写（否则一次重试会把"已校验"降级成 `kPending`，下次 `find` 又认为
    /// 没处理过，重复归档从这里开始）；但 `kFailed` 的行**允许升级**成
    /// `kVerified`——归档失败后重试成功却永远停在 `kFailed`，等于"待归档清单"
    /// 永远排不空（S3-02 的重试路径靠这一条）。
    virtual bool record(const ArchiveRecord &record, std::string *err) = 0;

    /// 主签名：按 L1 键查。M2 在冻结身份之前用它（§10.2）。
    virtual bool find(const DiscoveryKey &key, ArchiveRecord *out) = 0;

    /// 便捷重载：按已冻结身份查（S3 归档路径的自然写法）。
    /// **不得**变成第二个键空间——内部必须转发到 `identity.key`。
    bool find(const FileIdentity &identity, ArchiveRecord *out) { return find(identity.key, out); }
};

/// 内存实现：S2 的默认台账。P7 换 SQLite 时这个类仍是测试的对照组。
class InMemoryLedgerSink final : public ILedgerSink
{
public:
    bool record(const ArchiveRecord &record, std::string *err) override;
    bool find(const DiscoveryKey &key, ArchiveRecord *out) override;

    /// 让下一次 `record` 失败（`err = "disk_full"`）。注入用，计数式。
    void fail_next_record(int times = 1);
    std::size_t size() const;
    void clear();

private:
    mutable std::mutex mu_;
    std::map<std::string, ArchiveRecord> records_;
    std::uint64_t next_id_ = 0;
    int fail_records_ = 0;
};

} // namespace application
} // namespace dva
