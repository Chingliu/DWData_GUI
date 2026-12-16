// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 归档服务（P5-S3-02，对应 P5 详细设计 §3.4 / §10.4 / §A.2 / ADR-P5-B）
//
// ## 旧系统在这里错了两处，而且都不是"写错一行"
//
// ① `FormSourceData.cs:390-428` 在 `Task.Run` 里裸 `File.Copy`，**没有 try/catch**。
//    异常逃出后台任务后 `DataAnalyseFlag` 永远停在 `true`，解析循环从此空转——
//    一个磁盘满就能让整个监控停止工作，而且界面上看不出任何异常。
// ② 同一个函数的路径判断写反了：`if (!Directory.Exists(源目录\项目))` 之后
//    `CreateDirectory(目标目录\Item_N)`（`:399-402`）。查的和建的不是同一个目录。
//
// 所以本模块的两条硬约束是：
//   - **归档失败不阻断分析**（ADR-P5-B）：`archive()` 永不抛、永不返回"分析也失败"；
//   - **路径由归档侧自己算**，且算之前先做规范化与穿越检查，不靠文件系统报错兜底。
//
// ## v2：归档可以发生在解析**之前**（ADR-P5-B 修订）
//
// `archive_source(FileIdentity, …)` 把"复制"与"解析"的顺序解耦：流水线可以
// 先复制到本地、再解析副本，避免直接解析网络共享上的文件（读放大、链路抖动、
// SDK 打开耗时混成一个数字）。这条改变了一处语义：
//
//   **ADR-P5-B 的"归档失败不阻断分析"只在"解析已经完成"时成立。**
//   当归档是解析的前置条件（副本就是解析输入）时，归档失败必然导致无法解析——
//   此时正确的行为是**停在归档阶段可重试**，而不是"回退去直读网络文件"。
//   静默回退会让"解析耗时"重新变得不可预测，且失败原因重新混在一起。
//   因此本模块只负责把 `ArchiveOutcome` 如实返回；"要不要回退直读"是流水线
//   的策略（默认不回退），不写进这里。
//
// ## `ArchiveState` / `LedgerState` / 分析终态是三个独立事实
//
// 设计 §3.4 要求"复制 → 校验 → 台账"三步各自成状态。把它们合成一个 bool 会出现
// "拷贝成功但台账没写"被当成整体成功——下次启动又会重算一遍（SC-03 的幽灵）。
// 因此 `ArchiveOutcome` **同时**带回两个状态，且二者互不推导：
//   - 拷贝失败、台账成功 → `kFailed` + `kCommitted`（"这件事记下来了，但文件没拷过去"，
//     这正是"待归档清单"要查的东西）；
//   - 拷贝成功、台账失败 → `kVerified` + `kFailed`（文件在，但重启后会再拷一次）。
//
// ## 与 §10.4 伪代码的一处偏离（登记在案）
//
// §10.4 的伪代码在拷贝失败时直接 `return {state: kFailed}`，**不写台账**。
// 但 SC-10 的断言 ④ 要求"台账 `LedgerState` 与 `ArchiveState` 分离，不得因归档失败
// 而整条台账不写"。两者不能同时成立，本实现按 SC-10 做（它是可红的判据，
// 伪代码不是）：拷贝失败也 `record()` 一条 `archive_state=kFailed` 的记录。
// 幂等判据是 `archive_state == kVerified`，所以这条失败记录不会让重试被跳过。

#pragma once

#include "dva/application/Ingestion.h"
#include "dva/application/Result.h"
#include "dva/application/Types.h"
#include "dva/application/ports/LedgerSink.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace dva {
namespace application {

/// 归档配置（§10.4 的 `ArchiveConfig`）。
struct ArchiveConfig
{
    std::string root; // 归档根目录（不存在则按需创建）
    bool enabled = true; // false → `kNotRequired`，不碰文件系统
    bool verify_hash = true; // 拷贝后是否比对内容哈希（无哈希时降级为 weak）
    /// 重试次数与退避（§3.4 规则 4：3 次，指数退避）。
    /// 退避时长做成字段而不是硬编码：测试要用 0 退避跑通重试路径，
    /// 而生产默认值必须与设计一致（200/800/3200 ms）。
    std::uint32_t max_attempts = 3;
    std::vector<std::uint32_t> backoff_ms{ 200, 800, 3200 };
    /// 分块拷贝的块大小。分块不是性能优化，是**可中断**的前提：
    /// 一次 100 MB 的 `File.Copy` 中间没有任何取消点。
    std::uint64_t chunk_bytes = 4ull * 1024 * 1024;
    /// 目标路径长度上限。Windows `MAX_PATH` 是 260，留出余量取 240。
    /// **超限一律显式报错**，不做截断——截断会把两个文件映射到同一个目标。
    std::size_t max_path_chars = 240;
    /// 拷贝后把副本的 `last_write_time` 设成与源一致。**不是可选项**（见
    /// `archive_source()`）：副本是后续解析的输入，而解析侧 T2/T3 用 T1 冻结的
    /// size+mtime 判断"还是不是同一份"。副本 mtime 变成"现在"的话，T2 会立刻
    /// 判 `kChangedSinceAdmission`——一个看起来像"源文件在变"的假故障。
    /// 保留成字段只为让测试能证明"关掉它就会红"。
    bool preserve_mtime = true;
    /// 拷贝后比对"副本与源的 size + mtime"。失败即 `copy_meta_mismatch`。
    /// 同样只为可证伪而保留：默认必须开。
    bool verify_copy_meta = true;
};

/// 一次归档动作的结果（§3.4）。**不持久化**：持久化的是 `ArchiveRecord`。
struct ArchiveOutcome
{
    ArchiveState archive_state = ArchiveState::kNotRequired;
    LedgerState ledger_state = LedgerState::kNotRequired;
    std::string target_path; // 实际落盘路径（含 Item_N）
    std::uint64_t bytes_expected = 0;
    std::uint64_t bytes_actual = 0;
    std::string error_code; // 稳定码，不写自由文本
    std::string error_message; // 面向用户的中文原因
    std::string verify_level; // "strong" | "weak"
    std::string archived_hash;
    bool already_archived = false; // 幂等命中：没拷贝，只确认
    std::uint32_t attempts = 0;

    /// "文件已经在归档目录里且校验过"——**只回答这一件事**。
    /// 台账是否写成不在这里判（那是 `ledger_state`）。
    bool verified() const noexcept { return archive_state == ArchiveState::kVerified; }
};

/// 归档路径规划的结果。把"算路径"从"拷文件"里拆出来，是为了让 F-07 的
/// 中文/空格/`..`/超长四种输入**不依赖文件系统行为**就能断言。
struct ArchivePathPlan
{
    bool ok = false;
    std::string target; // 完整目标路径
    std::string item_dir;
    std::string basename;
    std::string error_code;
    std::string error_message;
};

/// 规范化并校验目标路径（F-07）。
///
/// 规则（按顺序，第一条命中即返回）：
///   1. 源路径为空 → `empty_source`；
///   2. 把 `\` 与 `/` **都**当分隔符切开（跨平台关键：Linux 上 `\` 不是分隔符，
///      于是 `"..\\..\\evil.dxd"` 会被 `std::filesystem` 当成**一个文件名**，
///      而它在 Windows 上是穿越路径）；
///   3. 末段为空 / `.` / `..` → `invalid_basename`；
///   4. 末段含 `:` 或 NUL → `invalid_basename`（Windows 盘符与 NTFS 数据流）；
///   5. 拼出的目标路径 `lexically_normal()` 后不在归档根之下 → `traversal`；
///   6. 长度 > `cfg.max_path_chars` → `path_too_long`。
ArchivePathPlan plan_archive_path(const ArchiveConfig &cfg, std::uint32_t test_item_index,
                                  const std::string &source_path);

/// 内容哈希函数（由适配器注入：application 层不 include 任何哈希/平台库）。
/// 返回空串表示"算不出来"，调用方据此降级为 weak。
using ContentHasher = std::function<std::string(const std::string &path, const std::string &algo)>;

class ArchiveService
{
public:
    /// 测试用的故障注入：返回 true 表示"第 `attempt` 次拷贝失败"。
    /// 生产路径不设置。之所以留这个口子，是因为"重试 3 次"这条规则
    /// 只能用**受控失败**证明——靠真把磁盘写满来测是不可复现的。
    using CopyFaultInjector = std::function<bool(std::uint32_t attempt, std::string *err)>;

    ArchiveService(const ArchiveConfig &cfg, ILedgerSink &ledger);

    void set_content_hasher(ContentHasher hasher);
    void set_copy_fault_injector(CopyFaultInjector injector);
    /// 进度回调（可空）。`copied`/`total` 为字节。
    void set_progress(std::function<void(std::uint64_t, std::uint64_t)> fn);

    /// 归档一个**尚未解析**的源文件——"先复制、再解析副本"的顺序。
    ///
    /// ## 为什么契约从 `ParsedRun` 改成 `FileIdentity`
    ///
    /// v1 的入口只有 `archive(const ParsedRun&)`，等于把"解析"写在"归档"前面。
    /// 直接解析网络共享上的 109 MB 文件，会让"读放大 + 链路抖动 + SDK 打开耗时"
    /// 混成同一个数字，而解析失败与网络抖动在诊断上**无法区分**（都是
    /// `open_failed`）。先顺序复制一次到本地、再解析副本，解析路径就只剩本地 I/O。
    ///
    /// ## 副本必须"像源文件"：size + mtime 都要一致
    ///
    /// 解析侧（`IngestionService` 的 T2/T3）用 T1 冻结的 size+mtime 判断
    /// "读的还是不是同一份"。副本若把 mtime 改成"现在"，T2 立刻报
    /// `kChangedSinceAdmission`——一个看起来像"源文件在变"的假故障。
    /// 所以本方法**保留 mtime 并自己校验**；不一致时报 `copy_meta_mismatch`，
    /// 让问题停在归档阶段。
    ///
    /// 台账里的 `run` 记 0（解析还没发生）。这不影响幂等：幂等键是
    /// `identity.key`（L1），不是 `run`。
    ArchiveOutcome archive_source(const FileIdentity &identity, std::uint32_t test_item_index,
                                  std::optional<BatchId> batch = std::nullopt,
                                  StopToken stop = StopToken{});

    /// 归档一个已解析的文件。**永不抛异常**，失败一律走返回值。
    ///
    /// `test_item_index` 取自 `parsed.test_item_index`（解析时快照）——接口上
    /// **没有**"UI 当前项目"这个参数，所以旧系统那个"归档跑一半用户切项目、
    /// 文件落到另一个项目目录"的缺陷（附录 B 表 B-8）在类型层面就不可能出现。
    ///
    /// 实现上它只是 `archive_source(parsed.identity, parsed.test_item_index, …)`
    /// 加一个 `run = parsed.run_id`：两条入口共用同一段拷贝/校验/台账代码，
    /// 不存在"解析后的归档"与"解析前的归档"两套行为。
    ArchiveOutcome archive(const ParsedRun &parsed, std::optional<BatchId> batch = std::nullopt,
                           StopToken stop = StopToken{});

    const ArchiveConfig &config() const noexcept { return cfg_; }
    /// 最近一次归档写入的诊断（降级、重试原因）。空 = 无。
    const std::vector<std::string> &notes() const noexcept { return notes_; }

private:
    /// 两条公开入口的公共实现。`run` 只进台账，不参与任何判定。
    ArchiveOutcome archive_common(const FileIdentity &identity, const std::string &source_path,
                                  std::uint32_t test_item_index, TestRunId run,
                                  std::optional<BatchId> batch, StopToken stop);
    ArchiveOutcome copy_and_record(const FileIdentity &identity, const std::string &source_path,
                                   std::uint32_t test_item_index, TestRunId run,
                                   const ArchivePathPlan &plan, std::optional<BatchId> batch,
                                   StopToken stop);
    bool copy_chunked(const std::string &source, const std::string &target, StopToken stop,
                      std::string *err);

    ArchiveConfig cfg_;
    ILedgerSink &ledger_;
    ContentHasher hasher_;
    CopyFaultInjector injector_;
    std::function<void(std::uint64_t, std::uint64_t)> progress_;
    std::vector<std::string> notes_;
};

/// 把一次归档结果写进分析结果（SC-10 断言 ③："结果里 `archive_state` 可见"）。
///
/// **只写 `archive_state`**：`terminal_state` / `quality` / `persistence` 一个都不许碰。
/// 做成一个独立函数而不是让调用方自己赋值，是为了让"归档有没有越界改分析结论"
/// 变成一条能红的断言（SC-10 ②）：把 `terminal_state` 也在这里改掉，用例立刻红。
void apply_archive_outcome(AnalysisResult *result, const ArchiveOutcome &outcome);

} // namespace application
} // namespace dva
