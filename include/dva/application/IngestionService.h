// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 解析服务（P5-S2-03，对应 P5 详细设计 §10.3、§A.7.2、F-52、F-53、F-33、F-31）
//
// ## 这个模块的三条硬约束
//
// 1. **它是唯一接触 `ITestDataReader` 的模块**（§10.3 职责表）。别的模块要样本，
//    拿的是 `ParsedRun` 的只读视图，不是 reader。
//
// 2. **`read.partial` 不得当成功**。这是旧系统"静默截断"的最后一处残留：
//    v2.2 的伪代码在 `read.partial` 时只 warn 一句就 `usable++`，于是"少了 5 万个点"
//    变成一个"看起来完整"的通道，下游再没有任何地方能发现。F-52 就是这条。
//    新实现：`partial` 或 `count != total` 一律 `valid = false` + 点名原因，
//    该通道**不进** `samples`。
//
// 3. **额度在分配前预留、失败必须归还**。`kParseResident` 是"驻留样本"额度，
//    如果失败路径忘了归还，泄漏是静默的（下一次解析才报预算不足，而那时
//    已经离现场很远了）。`ResourceTicket` 的 RAII 析构负责这件事，
//    但**票必须在 `ParsedRun` 构造成功时转移出去**，否则解析成功的样本
//    会在 `ParsedRun` 析构时被当成"没预留过"而多退一次。
//
// ## T2/T3 夹逼（F-33）
//
// 准入时冻结的 `size + mtime` 要在**读取开始前**与**读取结束后**各比一次：
//   T2 不相等 → `kChangedSinceAdmission`，**一个字节都不读**；
//   T3 不相等 → `kChangedDuringRead`，本次结果作废（**不产出 ParsedRun**）。
// 少了 T3，"读到一半文件被覆盖"会产出一个前半段属于旧文件、后半段属于新文件的
// `ParsedRun`，而它带着一个**合法**的身份——追溯从这里开始撒谎。

#pragma once

#include "dva/application/Ingestion.h"
#include "dva/application/Identity.h"
#include "dva/application/Resource.h"
#include "dva/application/Types.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DirectoryProbe.h"
#include "dva/application/ports/IdSource.h"
#include "dva/application/ports/ReaderFactory.h"
#include "dva/domain/Ports.h"

#include <cstdint>
#include <functional>
#include <string>

namespace dva {
namespace application {

/// 单通道样本数的 SDK 上限（旧系统同值 268,435,448）。超过它的通道按
/// `sdk_count_invalid` 判无效——不是"截断到上限继续读"，那是静默截断。
inline constexpr std::uint64_t kSdkChannelLimit = 268435448ULL;

/// 进度回调：`0.0`–`1.0`，按**通道**粒度上报（不是按块）。
/// 传空函数表示不关心进度。
using IngestProgress = std::function<void(double)>;

/// 解析结果：成功带 `ParsedRun`，失败带 `IngestFailure`。
///
/// 为什么不用"返回类型兼表成功与失败"（A.7.5 对 `ExecutionOutcome` 的同一条理由）：
/// 一个 `ParsedRun` 里带着 `ResourceTicket`，若返回类型可同时表示失败，
/// 调用方就必须在失败路径上判断"这个 run 的票要不要退"，而那正是双重释放的来源。
struct IngestOutcome
{
    bool ok = false;
    ParsedRun run; // ok 时有效（move-only）
    IngestFailure failure; // !ok 时有效

    bool is_success() const noexcept { return ok; }
};

class IngestionService
{
public:
    /// 五个依赖：工厂（造 reader）、探测（T2/T3 的 stat）、账本（额度）、时钟（耗时）、
    /// **run 号来源**（P7-A2.5）。
    ///
    /// 全部用引用、**没有默认值**：装配漏了就在编译期报错。
    ///
    /// `ids` 为什么是必需的而不是"可选，缺了用内部计数器"：那个内部计数器
    /// （`next_run_id_ = 1`）每进程归零，而 `runs.run_id` 是主键——第二次启动
    /// 必然撞号，症状是"今天一条都存不进去"（`IdSource.h` 开头那段）。给它一个
    /// 默认值，就等于把这条缺陷留在产品里、只把发现它的时间推到用户那里。
    IngestionService(IReaderFactory &factory, IDirectoryProbe &probe, ResourceLedger &ledger,
                     IClock &clock, IRunIdSource &ids);

    /// 解析一个已准入的文件。
    ///
    /// 后置条件（§10.3）：
    ///   ① reader 已 `close()`（成功/失败/取消三条路径，靠 `unique_ptr` 的 RAII）；
    ///   ② `TestRun` 元数据与 SDK 一致；
    ///   ③ 每通道要么有样本、要么被显式标记 `kInvalid` 且原因非空；
    ///   ④ 耗时/点数/峰值内存进诊断。
    ///
    /// 读的是 `identity.key.canonical_path`。
    IngestOutcome ingest(const FileIdentity &identity, StopToken stop = StopToken{},
                         IngestProgress on_progress = IngestProgress{});

    /// 解析**指定路径**，身份仍用 `identity`。
    ///
    /// ## 为什么需要"身份"和"读哪份"分开
    ///
    /// "先归档后解析"的流水线里：身份是**源文件**的 L2（去重、台账、结果追溯都用它），
    /// 而真正被读的是本地副本。把两者合成一个字段只有两种下场——要么改了身份里的
    /// 路径（去重键变了，重启后同一个文件变成"新文件"），要么在解析服务里偷偷
    /// 加一个"当前副本路径"的全局状态（并发下必错）。
    ///
    /// ## T2/T3 的判据**没有放松**
    ///
    /// 仍然是"读之前、读之后各 stat 一次，size+mtime 必须等于 `identity.key` 的冻结值"。
    /// 副本要满足这条，靠的是 `ArchiveService::archive_source()` 保留 mtime 并自校验
    /// （不一致时报 `copy_meta_mismatch`，根本进不到这里）。所以这个重载**不是**
    /// 一个可以拿任意路径绕过准入检查的后门：路径换了，判据没换。
    IngestOutcome ingest(const FileIdentity &identity, const std::string &parse_path,
                         StopToken stop = StopToken{},
                         IngestProgress on_progress = IngestProgress{});

    /// 已解析次数（诊断用）。**不**替代 reader 的 opened/closed 计数。
    std::uint64_t parsed_files() const noexcept { return parsed_files_; }
    std::uint64_t failed_files() const noexcept { return failed_files_; }

private:
    IReaderFactory &factory_;
    IDirectoryProbe &probe_;
    ResourceLedger &ledger_;
    IClock &clock_;
    IRunIdSource &ids_;
    std::uint64_t parsed_files_ = 0;
    std::uint64_t failed_files_ = 0;
};

/// 计算单通道统计（§10.3 的 `compute_stats`）。**导出**是为了让测试能单独钉住
/// NaN/Inf 计数与 rms 的定义——它们是 `ChannelStats.valid` 的判据来源之一。
ChannelStats compute_channel_stats(const std::vector<double> &samples);

} // namespace application
} // namespace dva
