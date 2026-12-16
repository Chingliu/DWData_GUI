// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 数据集历史查询端口（P7-S0 冻结物 F-1，对应 P7 详细设计 §3.2 / §4.5 / §4.6）
//
// ## 为什么不是 `IRunRepository`
//
// `IRunRepository::find_parsed()` 返回的是**含样本**的 `ParsedRun`
// （`RunRepository.h:48`）。P7 的既定非目标是"原始样本永不入库"（§0.3），
// 所以任何 SQLite 实现都拿不出样本——它能做的只有两种坏事：
//   ① 返回一个 0 样本的 `ParsedRun`（调用方以为拿到了完整数据集）；
//   ② 把 `release()` 实现成静默成功（端口注释明令禁止，`RunRepository.h:60-70`）。
//
// 所以职责拆开：**内存里的 `IRunRepository` 管样本与生命周期，本端口管跨重启的元数据**。
// `runs` 表是 `ParsedRun` 的**墓碑**，不是它的替身。方法名因此叫 `find_meta()` 而不是
// `find()`——同名不同语义是本仓库栽过的坑（`Feature.cpp:8` 的"下标 vs 标识"）。
//
// ## 重启后要重算怎么办
//
// 重开源文件（§7.6）。本端口**不**承诺能还原样本，也不该有人指望它。
//
// ## 为什么没有"列出所有 run"
//
// P7 没有"数据集历史"页面（§11 A3 只交付"重启后能查到某个 run 的元数据"）。
// 加一个 `recent()` 就必须回答"里面的 channels 是空还是没加载"，而空集二义正是
// 本仓库反复吃亏的地方（G12 的单位空串）。**要列表时再加，不预埋。**

#pragma once

#include "dva/application/Types.h"
#include "dva/domain/Axis.h"
#include "dva/domain/Channel.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace dva {
namespace application {

/// 一个通道的持久化元数据（`channels` 表的一行，§4.6）。
///
/// **不携带 `domain::Channel`**：那是会话对象（含 role、kind、样本计数等运行期状态），
/// 而 role 是"上层显式指派"的（`Channel.h:11-13`），不入库也不该从历史里"猜"回来。
/// 这里只给"重开文件后仍需要"的那几项：名字、单位、长度、轴、质量。
struct ChannelMeta
{
    ChannelId id = 0;

    std::string name; ///< UTF-8
    std::string unit; ///< 空串 = 无量纲（与 `Channel::unit` 同义）

    std::uint64_t sample_count = 0;
    double sample_rate_hz = 0.0; ///< 非时间轴为 0（转速通道就是 0，§4.6）

    /// 轴的种类，取值逐字等于 `domain::AxisSpec::Kind`（`Axis.h:95-103`）。
    ///
    /// 存的是整数而不是字符串：枚举已经冻结在领域层，库里再立一套字符串映射
    /// 只会多一处"两套编号"的机会（v1.0 的 `axis_kind TEXT` 还漏了 `none` 与 `rpm`）。
    domain::AxisSpec::Kind axis_kind = domain::AxisSpec::Kind::none;

    /// 该通道第一点相对文件起点的偏移（秒）。
    ///
    /// **只有 `uniform_time` / `timestamped` 有值**，其余为 `nullopt`。
    /// 用 `optional` 而不是 0：0 是一个合法的时间点（文件开头），拿它表示"没有"
    /// 会让段起点在 t=0 处凭空多出一个假点（§4.13 纪律 2）。
    std::optional<double> axis_t0_s;

    /// 数据质量。**与 `kind` 正交**（`Channel.h:47-53`）：一个 sync 通道也可能降级。
    domain::ChannelQuality quality = domain::ChannelQuality::ok;
};

/// 一次打开会话的持久化元数据（`runs` 表 + 其 `channels`，§4.5）。
///
/// 字段名逐字对齐领域模型，不做"顺手改名"：
/// `relative_t0_s` 就是 `TestRun::origin.relative_t0_s`（`TestRun.h:44`），
/// 名字里的 "relative" 是防"有人拿它当绝对时间"的唯一提示（`TestRun.h:33-39`）。
struct RunMeta
{
    TestRunId run_id = 0; ///< = `TestRun::run_id`（数字），由 `IRunIdSource` 给号（`IdSource.h`）

    /// 源文件的稳定身份（`files.identity_key`，`"v1|path|size|mtime_ns"`）。
    /// **不是路径**：同一路径不同 size/mtime 是另一个文件（`Identity.h:34-48`）。
    std::string source_identity_key;
    std::string source_path; ///< 仅供显示与"文件去哪了"的提示

    int test_item_index = -1; ///< -1 = 未识别（不是 0，0 是合法项目号）

    // ---- 来源与快照（设计 §7.5）：`find_meta()` 补齐，历史调用方以默认值兼容 ----
    //
    /// 来源事件（经 `runs.source_occurrence_id` 反查）。`nullopt` = 没挂
    /// Occurrence（历史行 / 登记失败的行），调用方按 `Legacy/Unknown` 显示。
    std::optional<std::int64_t> source_occurrence_id;
    /// 0=monitor 1=offline_import 2=manual；与 occurrence 二选一非空。
    std::optional<int> origin;
    /// 来源指向的项目快照主键（v2 `test_item_snapshots.snapshot_id`）。
    std::string test_item_snapshot_id;

    double relative_t0_s = 0.0;
    bool epoch_known = false;
    /// 只有 `epoch_known == true` 才非空（`CHECK (epoch_known = 1 OR absolute_unix_ns IS NULL)`）。
    std::optional<std::int64_t> absolute_unix_ns;

    std::uint32_t channel_count = 0;
    std::uint64_t parse_ms = 0;
    std::uint64_t peak_bytes = 0;
    std::string app_version;
    std::int64_t created_unix_ms = 0;

    /// `find_meta()` 填充；`find_channel()` 不涉及。
    std::vector<ChannelMeta> channels;
};

/// 跨重启的数据集元数据查询。**只读**，没有任何写入方法。
///
/// 写入路径在 `store` 层（`SqliteRunHistory` 的 `record_run()`），不对外暴露：
/// 端口一旦能写，就会有人绕开 `IngestionService` 直接造 run 行，`run_id` 的单调性
/// 与 `id_sequences` 的唯一性立刻失效。
struct IRunHistoryQuery
{
    virtual ~IRunHistoryQuery() = default;

    /// 找不到返回 `nullopt`（不是"空 RunMeta"——那会让调用方以为 `run_id` 是 0）。
    virtual std::optional<RunMeta> find_meta(TestRunId id) const = 0;

    /// 单查一个通道；不存在返回 `nullopt`。
    ///
    /// 存在的理由：趋势图要按 `(run_id, channel_id)` 反查 `fs` 与 `t0` 来算段起点
    /// （§4.13），而调用方通常只持有这两个 id，不持有整个 `RunMeta`。
    virtual std::optional<ChannelMeta> find_channel(TestRunId run_id, ChannelId channel) const = 0;

    /// 已登记的数据集数量（诊断用；**不是**分页依据）。
    virtual std::size_t size() const = 0;
};

} // namespace application
} // namespace dva
