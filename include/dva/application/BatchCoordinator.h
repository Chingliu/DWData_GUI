// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 批次协调器（P5-S4-01，对应 P5 详细设计 §3.3 / §3.3.1 / §10.6 / ADR-P5-A、F-08 / F-09 / F-35）
//
// ## 它为什么必须是一个对象，而不是调用方写两层循环
//
// 旧系统 `FormRTA.cs:434-553` 就是"通道 × 35 特征"双循环 + 一个
// `CurrentFileAnalyseSucceed` 布尔。后果有三个，全都无法在调用方补救：
//   * "35 项里 3 项失败"表达不出来（用户看不出哪几项没算）；
//   * 没有 `BatchId`，P9 无法显示"这个文件的结果集"，P7 无法按批次聚合落库；
//   * 无法单独取消/重试某个子项。
//
// ## 它**不拥有**任务生命周期
//
// 协调器只负责展开、计数、判终态。子任务的取消要由调用方（任务管理器）执行，
// 所以 `cancel()` 返回"还活着、需要你去叫停"的子任务列表，而不是自己把状态
// 改掉。替别人改终态会让"终态唯一"（I-01）出现第二个写入者。
//
// ## `M_batch = 16` 是"暂缓展开"，不是"拒绝"
//
// Q-03：同一 `BatchId` 在途子任务超过上限时**暂停展开**，等子任务终结再继续。
// 把超限项直接计成 `rejected` 会让"一个文件 35 项特征"在并发受限时莫名其妙
// 只剩 16 项结果，而用户看到的失败原因是"队列满"——与真实原因无关。

#pragma once

#include "dva/application/Batch.h"
#include "dva/application/Feature.h"
#include "dva/application/Request.h"
#include "dva/application/RunRepository.h"
#include "dva/application/TaskStateMachine.h"
#include "dva/application/Types.h"
#include "dva/application/ports/DiagnosticsSink.h"

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace dva {
namespace application {

/// `SubmitOutcome` 在 `AnalysisService.h` 里；这里只用它的两个字段，
/// 所以不 include 整个服务头（避免 application 内部不必要的耦合）。
struct BatchSubmitResult
{
    bool ok = false;
    TaskId task_id = 0;
    std::string error_code;
    std::string error_message;
};

class BatchCoordinator
{
public:
    /// 提交一个子任务。返回 `ok=false` 时计 `rejected` 并**继续**提交后续项。
    using SubmitFn = std::function<BatchSubmitResult(const AnalysisRequest &)>;
    /// 批次终态提交（只调用一次）。
    using TerminalFn = std::function<void(const BatchOutcome &)>;

    /// Q-03 的 `M_batch`。
    static constexpr std::uint32_t kMaxInFlightPerBatch = 16;

    BatchCoordinator(IRunRepository &repo, SubmitFn submit, IDiagnosticsSink *diag = nullptr);

    void set_on_terminal(TerminalFn fn);
    /// 测试用小上限（例如 2），默认 `kMaxInFlightPerBatch`。0 视为非法，构造时抛。
    void set_max_in_flight(std::uint32_t limit);

    struct StartResult
    {
        bool ok = false;
        BatchId id = 0;
        BatchOutcome outcome; // ok 时的初始骨架（`state == kRunning` 或已终态）
        std::string error_code;
        std::string error_message;
    };

    /// 展开并提交。`planned == 0` → `error_code == "empty_batch"`（F-09），
    /// **不创建批次、不占队列**。
    StartResult start(const BatchPlan &plan);

    /// 子任务终结通知（可来自任意线程）。重复通知幂等。
    ///
    /// `error_code` / `error_message` 只在失败/超时时使用：它们会进
    /// `BatchOutcome.child_failures`，让"35 项里哪 3 项没算、为什么"可查
    /// （SC-04b）。空码时填 `child_failed` / `子任务执行失败`，**不留空串**——
    /// 空错误码会让 UI 显示一个没有原因的失败。
    void on_child_terminal(TaskId task_id, TaskState state, std::string error_code = {},
                           std::string error_message = {});

    /// 请求取消。返回"已接受但未终结、需要调用方去叫停"的子任务。
    /// 尚未提交的计划项直接计入 `skipped`（它们从未尝试提交，§3.3.1 硬规则 2）。
    std::vector<TaskId> cancel(BatchId id, const std::string &reason);

    bool find(BatchId id, BatchOutcome *out) const;
    std::size_t live_batches() const;
    std::uint32_t max_in_flight() const noexcept { return max_in_flight_; }

    /// 已建立的全部批次 id（按 id 升序）。页面"最近批次"与诊断用。
    ///
    /// 只给 id、不给 `BatchOutcome`：每个 outcome 带 `children` / `child_failures`
    /// 两个向量，一次复制 N 个在批次多时是没必要的分配。调用方按需 `find()`。
    std::vector<BatchId> batch_ids() const;

    /// 一个通道是否参与特征分析（有效通道 = 质量 ok/degraded、有样本、
    /// 不是转速/键相）。
    ///
    /// **公开**是为了让"批次之外的调用方"（在线流水线的窗口计算、将来的
    /// 页面通道列表）与批次用**同一个**判据。各写一份的后果是"计划项里有 3 路，
    /// 窗口却按 4 路算"，而两边都自认为对。
    static bool is_usable(const domain::Channel &channel);

private:
    struct Item
    {
        ChannelId channel = 0;
        FeatureId feature;
    };

    struct Record
    {
        BatchPlan plan;
        BatchOutcome outcome;
        std::vector<Item> items;
        std::size_t cursor = 0; // 下一个待提交的计划项
        std::vector<TaskId> live; // 已接受但未终结
        /// `TaskId → 计划项`：失败时要能说清"是哪一项"（SC-04b 的独立诊断）。
        std::map<TaskId, Item> items_of;
        bool cancel_requested = false;
        bool fail_fast_stop = false;
        bool terminal_committed = false;
        std::string cancel_reason;
    };

    /// 提交直到达到在途上限或计划项用完。**调用方必须持锁**。
    void expand_locked(Record &record);
    /// 刷新 `skipped` 并把已终结计数与在途数对齐。**调用方必须持锁**。
    void refresh_locked(Record &record);
    /// 满足完成条件时提交终态，把事件放进 `pending`。**调用方必须持锁**。
    void maybe_finalize_locked(Record &record, std::vector<BatchOutcome> *pending);
    std::vector<ChannelId> usable_channels(TestRunId run) const;

    IRunRepository &repo_;
    IDiagnosticsSink *diag_ = nullptr;
    SubmitFn submit_;
    TerminalFn on_terminal_;
    std::uint32_t max_in_flight_ = kMaxInFlightPerBatch;

    mutable std::mutex mu_;
    BatchId next_batch_id_ = 0;
    RequestId next_request_id_ = 0;
    std::map<BatchId, Record> batches_;
    std::map<TaskId, BatchId> task_to_batch_;
};

} // namespace application
} // namespace dva
