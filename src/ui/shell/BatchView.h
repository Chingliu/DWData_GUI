// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 在线分析页看到的**窄接口**（S2）：批次，不是任务。
//
// ## 为什么是"批次"而不是"任务表"
//
// 一个文件 = 有效通道 × 项目特征子集（真实样本是 3 × 20 = 60 个子任务）。
// 把 60 行任务铺在页面上，用户看不出"这个文件算完没有"，也看不出"哪 3 项没算"——
// 旧系统的 `CurrentFileAnalyseSucceed` 布尔就是这个问题的极端形态
// （`INGEST-PIPELINE-DESIGN` §3.2、`Batch.h` 的头注释）。
//
// 所以页面只显示**批次**：`planned / accepted / succeeded / failed / rejected /
// skipped` 六个数字 + 失败项明细。这也是 `BatchCoordinator` 存在的理由。
//
// ## 为什么失败明细要带上通道号与特征号
//
// SC-04b 要求"35 项里 3 项失败**各有独立诊断**"。只有 `first_error_code` 时，
// 用户知道"有 3 项没算"，但不知道是哪个通道的哪一项——于是只能整批重跑。
//
// ## 线程
//
// 实现在 `apps/dva/adapters/batch_query.cpp`，读的是 `BatchCoordinator` 的
// 加锁快照；页面在 GUI 线程按 500 ms 轮询（与源数据页同一套节流纪律）。

#pragma once

#include <QString>

#include <cstddef>
#include <cstdint>
#include <vector>

namespace dva {
namespace ui {
namespace shell {

/// 一个失败子任务（`ChildFailure` 的界面形态）。
struct BatchFailureRow
{
    int channel = -1; ///< 通道下标（-1 = 未知，**不猜 0**）
    int feature = 0; ///< 特征编号 1..35（0 = 未知）
    QString code; ///< 稳定错误码
    QString message; ///< 面向用户的一句话
};

struct BatchRow
{
    std::uint64_t id = 0;
    QString label; ///< "项目 3 · 20 项特征"
    QString state; ///< 中文状态（运行中 / 已完成 / 部分成功 / 失败 / 已取消）
    bool live = false; ///< 还没提交终态
    std::uint32_t planned = 0;
    std::uint32_t accepted = 0;
    std::uint32_t succeeded = 0;
    std::uint32_t failed = 0;
    std::uint32_t cancelled = 0;
    std::uint32_t rejected = 0;
    std::uint32_t skipped = 0;
    QString first_error_code;
    QString first_error_message;
    /// 失败明细。**上限 8 条**：一个 60 项的批次全失败时，把 60 行塞进页面
    /// 既读不完也拖慢重绘；页面会额外显示"另有 N 项"。
    std::vector<BatchFailureRow> failures;
    std::uint32_t failures_total = 0;
};

/// 统计卡用的汇总（不随 `recent()` 的条数变化）。
struct BatchStats
{
    std::size_t live = 0; ///< 运行中的批次数
    std::size_t total = 0; ///< 已建立过的批次数
    std::uint64_t succeeded = 0; ///< 成功子任务数（全部批次累计）
    std::uint64_t failed = 0; ///< 失败子任务数（全部批次累计）
};

class IBatchQuery
{
public:
    virtual ~IBatchQuery() = default;

    /// 最近 `limit` 个批次，**新的在前**。未装配时返回空（页面据此走空态）。
    virtual std::vector<BatchRow> recent(std::size_t limit) = 0;
    virtual BatchStats stats() = 0;
};

} // namespace shell
} // namespace ui
} // namespace dva
