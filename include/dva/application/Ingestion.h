// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 解析产物与解析失败（P5-S2-03，对应 P5 详细设计 §10.3、§A.7.2、§A.1）
//
// ## `ParsedRun` 拥有样本，且只有它拥有
//
// `domain::TestRun` 刻意**不**持有样本（`TestRun.h` 开头那段：176 MiB 的样本
// 一旦挂到聚合根上，"打开一个文件"就决定了内存下界）。样本因此需要一个
// 明确的拥有者，这就是 `ParsedRun`：
//
//   谁拥有   —— `ParsedRun` 独占（`std::vector<double>`，拥有型）
//   谁借用   —— 任务只拿 `SampleView` 只读视图，不复制（§10.3 所有权表）
//   谁释放   —— `ParsedRun` 的 RAII 析构；`resident_ticket` 随之归还额度
//   何时释放 —— **最后一个引用任务终结后**，不是"解析完成"
//
// ## 为什么不用 `SampleView` 存
//
// `SampleView.h:39-41` 写得很清楚："不拥有内存，生命周期不超过被引用的
// `SampleBuffer`"。`SampleBuffer` 在 `Ingest()` 返回时就析构了，存一个指向它的
// 视图等于存一个悬垂指针——而且这种悬垂**在样本恰好还没被覆盖时能跑通**，
// 所以只会在特定时序下崩。
//
// ## 为什么无效通道不写 `{0,0,0}` 哨兵
//
// 旧系统把"通道不可用"编码成三个 0，于是下游必须靠
// `Length<=3 || ([0]==0 && [1]==0 && [2]==0)` 来猜（`FormRTA.cs:436-442` 等
// 10+ 处）。猜法的致命处不是丑，而是**它会把合法的全零数据判成不可用**。
// 这里改成：`samples` 里根本不出现该通道，`stats[ch].valid = false` 且
// `invalid_reason` 非空。下游没有"猜"这个动作可做。

#pragma once

#include "dva/application/Identity.h"
#include "dva/application/Resource.h"
#include "dva/application/Result.h"
#include "dva/application/Types.h"
#include "dva/domain/TestRun.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace dva {
namespace application {

/// M3 的 9 个稳定错误码（§A.7.2，封闭集合）。
///
/// **不加第 10 个**：错误码集合一旦开放，"未知原因"就会变成兜底字符串，
/// 而兜底字符串没法被测试断言、没法被 UI 分类、也没法决定"要不要重试"。
enum class IngestErrorCode {
    kChangedSinceAdmission = 0, // T2：准入后文件变了 → 重新准入
    kChangedDuringRead = 1, // T3：读期间变了 → 本次作废
    kUnsupportedFormat = 2, // 不是 .dxd / 打不开为数据集
    kOpenFailed = 3, // SDK 打开失败
    kNoChannel = 4, // 文件里没有通道
    kNoUsableChannel = 5, // 有通道但全部无效
    kResourceExhausted = 6, // 解析驻留预算不足（**可重试**，不降级为部分通道）
    kCancelled = 7, // 用户/关闭取消
    kInternal = 8, // 其它，必带诊断
};

const char *to_string(IngestErrorCode code) noexcept;

/// 解析失败。`retryable()` 由**码**决定，不由调用方猜（§A.7.2）。
struct IngestFailure
{
    IngestErrorCode code = IngestErrorCode::kInternal;
    std::string message_zh; // 给人看，进诊断；**不作为判定依据**
    std::string detail; // 可空：通道号 / 原始错误 / 区间

    bool retryable() const noexcept
    {
        return code == IngestErrorCode::kChangedSinceAdmission
                || code == IngestErrorCode::kChangedDuringRead
                || code == IngestErrorCode::kResourceExhausted;
    }
};

/// 单通道统计（§10.3）。`valid == false` 时 `invalid_reason` 必须非空——
/// 这条是"无效通道必须可解释"的机器判据：一个空原因的无效通道等于静默丢弃。
struct ChannelStats
{
    std::uint64_t sample_count = 0;
    double min = 0.0;
    double max = 0.0;
    double mean = 0.0;
    double rms = 0.0;
    std::uint64_t nan_count = 0;
    std::uint64_t inf_count = 0;
    bool valid = true;
    std::string invalid_reason; // "sdk_count_invalid" / "read_failed:…" / "read_partial:N/M"

    bool consistent() const noexcept { return valid || !invalid_reason.empty(); }
};

/// 解析产物（§10.3）。样本拥有型，move-only（`ResourceTicket` 只可移动）。
struct ParsedRun
{
    TestRunId run_id = 0;
    domain::TestRun run; // 只含元数据，不含样本
    /// 拥有型样本。无效通道**不出现**在这个 map 里（见文件头）。
    std::map<ChannelId, std::vector<double>> samples;
    std::map<ChannelId, ChannelStats> stats;
    std::string source_path;
    FileIdentity identity; // T1 冻结的身份
    /// 试验项目归属（设计 §3.7）。**默认 -1 = 未知**（不是 0——0 是合法项目，
    /// 把"没选项目"持久化成"项目 0"正是 v1.0 评审抓到的静默回退点）。
    /// 由调用方在解析后、入仓前从来源上下文填；`IngestionService` 不猜。
    std::int32_t test_item_index = -1;
    /// 稳定 ID / 显示名快照 / 快照主键（§3.7）。空 = 无项目上下文
    /// （历史路径/未选择的调用点）；结果层拿到空值按 `Legacy/Unknown` 显示。
    std::string test_item_id;
    std::string test_item_name;
    std::string test_item_snapshot_id;
    std::uint64_t parse_ms = 0;
    std::uint64_t peak_bytes = 0;
    ResourceTicket resident_ticket; // 持有期间占用 kParseResident
    std::vector<Diagnostic> diagnostics;

    ParsedRun() = default;
    ParsedRun(ParsedRun &&) noexcept = default;
    ParsedRun &operator=(ParsedRun &&) noexcept = default;
    ParsedRun(const ParsedRun &) = delete;
    ParsedRun &operator=(const ParsedRun &) = delete;

    /// 有样本的通道数。`NoUsableChannel` 的判据是它 == 0。
    std::size_t usable_channel_count() const noexcept { return samples.size(); }

    /// 被显式标记无效的通道数（含无样本与部分读取两类）。
    std::size_t invalid_channel_count() const noexcept
    {
        std::size_t n = 0;
        for (const auto &kv : stats) {
            if (!kv.second.valid) {
                ++n;
            }
        }
        return n;
    }
};

} // namespace application
} // namespace dva
