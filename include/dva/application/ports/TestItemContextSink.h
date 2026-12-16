// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 试验项目上下文的**持久化端口**（设计 DVA-DESIGN-TESTITEM-CONTEXT-001 §7）
//
// ## 为什么是端口而不是直接用 Database
//
// 写快照 / 会话 / 批次 / Occurrence 要碰 SQLite，而两个调用方——
// `PipelineHost`（Qt-free，只链 application/domain/platform）与
// `OfflineWorkflow`（Qt 门内）——都不该直接认识 `store::Database`。
// 按 `ILedgerSink` 的同一套路：端口在 application，实现在 apps/dva/adapters。
//
// ## 四张表与三条纪律
//
//   * `test_item_snapshots`：只增不改；同一 `(test_item_id, config_digest)`
//     幂等复用同一行（M-02），快照主键 = `<test_item_id>@<config_digest>`。
//   * `monitor_sessions` / `offline_import_batches`：入口上下文（G-1）。
//     会话 Start 时建行，正常结束标 `stopped`。
//   * `source_occurrences`：唯一写项目归属的地方（D-5）。来源外键**恰好一个
//     非空**（§3.6）——两个都空或都有的写入必须失败，这是数据库 CHECK
//     强制的，端口实现不得绕过。
//
// ## 失败语义
//
// 持久化失败一律返回 `false`/空串 + 可观察错误码，**调用方不得静默继续**
// （D-16：来源登记未确认前，不提交声称可追溯的分析任务）。

#pragma once

#include "dva/application/Feature.h"

#include <cstdint>
#include <optional>
#include <string>

namespace dva {
namespace application {

/// 来源类型（与 `source_occurrences.origin` 的整数值一一对应）。
enum class SourceOrigin : int {
    kMonitor = 0,
    kOfflineImport = 1,
    kManual = 2,
};

/// 一条待登记的来源事件（设计 §3.6 `SourceOccurrence` 的写入形态）。
struct OccurrenceDraft
{
    /// `DiscoveryKey::str()`（`"v1|path|size|mtime"`）。**必填**。
    std::string identity_key;
    /// `files.file_pk`。发现时通常还不知道（文件行在解析后才落库）→ `nullopt`。
    std::optional<std::int64_t> file_pk;
    std::string test_item_snapshot_id;
    SourceOrigin origin = SourceOrigin::kMonitor;
    /// 来源外键：`origin == kMonitor` → session 必填；否则 batch 必填。
    std::optional<std::int64_t> monitor_session_id;
    std::optional<std::int64_t> import_batch_id;
    std::string actor_id; ///< 提交时快照（D-15）；空 = 无人登录
    std::int64_t discovered_unix_ns = 0;
    /// pending / parsed / parse_failed / rejected（原样进 `state` 列）。
    std::string state = "pending";
    std::string state_reason;
};

/// 上下文持久化的窄接口。实现必须能在多线程下调用
/// （在线 Occurrence 从工作线程写；`Database` 已是 FULLMUTEX）。
class ITestItemContextSink
{
public:
    virtual ~ITestItemContextSink() = default;

    /// 幂等持久化快照，返回快照主键。失败返回空串 + `err`。
    virtual std::string persist_snapshot(const TestItemContext &context, std::string *err) = 0;

    /// 建在线会话行，返回会话 id。失败返回 `nullopt` + `err`。
    virtual std::optional<std::int64_t> begin_monitor_session(const std::string &snapshot_id,
                                                              const std::string &directory,
                                                              std::string *err) = 0;

    /// 结束会话（`state` = "stopped" / "failed"）。
    virtual bool end_monitor_session(std::int64_t session_id, const char *state,
                                     std::string *err) = 0;

    /// 建离线导入批次行，返回批次 id。
    virtual std::optional<std::int64_t> begin_offline_batch(const std::string &snapshot_id,
                                                            const std::string &operator_id,
                                                            bool multi_file, std::string *err) = 0;

    /// 登记一条来源事件，返回 Occurrence id。来源外键非法时必须失败。
    virtual std::optional<std::int64_t> record_occurrence(const OccurrenceDraft &draft,
                                                          std::string *err) = 0;

    /// 找这条文件在**该快照**下已经登记过的来源事件（最近一条），没有返回
    /// `nullopt`；查询本身出错也要给 `err`（调用方据此区分"没登记"与"查不到"）。
    ///
    /// 给"查看路径"用（设计 §3.6 的补充，2026-12-01）：详情窗口只是重新解析一遍
    /// 文件，**不新登记来源**——但这条文件往往早就在同一个项目下登记过（监控发现
    /// 或离线导入），此时那次登记就是现成的凭据，Run 直接接上去即可，既不在账本上
    /// 多写一行，也不产生"没有凭据的声称"。
    ///
    /// 按 `identity_key + snapshot_id` **精确**匹配：项目配置变过（快照不同）就查
    /// 不到 → 不接，避免把这次分析安到另一份配置的登记上。
    virtual std::optional<std::int64_t> find_traced_occurrence(const std::string &identity_key,
                                                               const std::string &snapshot_id,
                                                               std::string *err) = 0;

    /// 迁移状态（只允许 `state`/`state_reason` 变，归属字段不可变——§3.6）。
    virtual bool mark_occurrence(std::int64_t occurrence_id, const char *state,
                                 const std::string &reason, std::string *err) = 0;

    /// 把 Run 挂到 Occurrence（`runs.source_occurrence_id`，v2 新列）。
    virtual bool attach_run(std::int64_t occurrence_id, std::int64_t run_id, std::string *err) = 0;
};

} // namespace application
} // namespace dva
