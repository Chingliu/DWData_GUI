// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 批次协调器的实现（P5-S4-01，对应 §3.3.1 / §10.6、F-08 / F-09 / F-35）
//
// 计数规则全部来自 §3.3.1 的"计入规则终核表"。四条硬规则里最容易写错的是第 2 条：
// **"已 accepted 但还在排队"被取消 → `cancelled`，不是 `skipped`**。
// 写成 `skipped` 会让 `accepted + rejected + skipped == planned` 这个不变式
// **看起来成立但含义错乱**（同一项被两个计数认领过）。
//
// `skipped` 因此**只能**由 `refresh_locked()` 一处产生，且只统计
// "从未提交"的计划项（`items.size() - cursor`）。

#include "dva/application/BatchCoordinator.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace dva {
namespace application {
namespace {

// 参数名与 `dva/api/params.h` 的 `kFs` / `kFeatureId` / `kSegLength` 一致。
// 这里不 include 那个头：`api` 不在 application 的 may_include 里（dependency-rules），
// 而为一个字符串常量放开分层限制不值得。
constexpr const char *kParamFs = "fs";
constexpr const char *kParamFeatureId = "feature_id";
constexpr const char *kOpFeatureAnalysis = "feature.analysis";

} // namespace

BatchCoordinator::BatchCoordinator(IRunRepository &repo, SubmitFn submit, IDiagnosticsSink *diag)
    : repo_(repo), diag_(diag), submit_(std::move(submit))
{
}

void BatchCoordinator::set_on_terminal(TerminalFn fn)
{
    std::lock_guard<std::mutex> lock(mu_);
    on_terminal_ = std::move(fn);
}

void BatchCoordinator::set_max_in_flight(std::uint32_t limit)
{
    if (limit == 0) {
        // 0 会让 `expand_locked()` 一个都不提交，然后批次永远停在 kRunning——
        // 这是"看起来在跑"的死锁。构造期就拒掉，比运行期排查便宜得多。
        throw std::invalid_argument("BatchCoordinator: max_in_flight 必须 >= 1");
    }
    std::lock_guard<std::mutex> lock(mu_);
    max_in_flight_ = limit;
}

bool BatchCoordinator::is_usable(const domain::Channel &channel)
{
    if (channel.quality != domain::ChannelQuality::ok
        && channel.quality != domain::ChannelQuality::degraded) {
        return false; // unverified / empty 不是"有效通道"
    }
    if (channel.sample_count == 0) {
        return false;
    }
    // 转速与键相通道不是特征分析的对象：对它们算峭度没有物理意义，
    // 而"算出来了"比"没算"更危险（会出现在趋势图上）。
    if (channel.role == domain::ChannelRole::speed
        || channel.role == domain::ChannelRole::keyphasor) {
        return false;
    }
    return true;
}

std::vector<ChannelId> BatchCoordinator::usable_channels(TestRunId run) const
{
    std::vector<ChannelId> out;
    const domain::TestRun *test_run = repo_.find(run);
    if (test_run == nullptr) {
        return out;
    }
    for (const domain::Channel &channel : test_run->channels) {
        if (is_usable(channel)) {
            out.push_back(channel.id);
        }
    }
    return out;
}

void BatchCoordinator::refresh_locked(Record &record)
{
    const std::uint32_t not_submitted =
            static_cast<std::uint32_t>(record.items.size() - record.cursor);
    if (record.cancel_requested || record.fail_fast_stop) {
        // 停下来了：剩下的永远不会提交，计 skipped（它们从未尝试提交）。
        record.outcome.skipped = not_submitted;
    } else {
        // 只是被 M_batch 暂缓展开——**不是**跳过，一个都不能算。
        record.outcome.skipped = 0;
    }
}

void BatchCoordinator::expand_locked(Record &record)
{
    const domain::TestRun *test_run = repo_.find(record.plan.run);

    while (!record.cancel_requested && !record.fail_fast_stop && record.live.size() < max_in_flight_
           && record.cursor < record.items.size()) {
        const Item item = record.items[record.cursor];
        ++record.cursor;

        AnalysisRequest request;
        request.request_id = ++next_request_id_;
        InputRef input;
        input.run = record.plan.run;
        input.channel = item.channel;
        input.start = record.plan.window.start;
        // 窗口（见 `BatchWindow`）：0 = 到通道末尾；>0 = 最多这么多点，通道更短时
        // 取通道长度。**不在这里判 `start` 越界**——那是 `resolve_range` 的唯一职权，
        // 在这里再写一遍就是第二个区间语义（GATE-P5-19 抓的正是这个）。
        input.count = 0;
        if (record.plan.window.max_points > 0 && test_run != nullptr) {
            if (const domain::Channel *channel = test_run->find(item.channel)) {
                if (channel->sample_count > input.start) {
                    input.count = std::min(record.plan.window.max_points,
                                           channel->sample_count - input.start);
                }
            }
        }
        request.inputs.push_back(input);
        request.operator_id = kOpFeatureAnalysis;
        request.parameters = record.plan.common_params;
        if (!record.plan.engine_id.empty()) {
            // 空串**不覆盖**：那会让 `TaskManager` 记录里的默认引擎被清掉，
            // 于是门面按空 id 找不到插件（`no_lease`），而症状像"引擎坏了"。
            request.engine_id = record.plan.engine_id;
        }

        // fs 取自通道轴，**不推导、不取整**（旧系统 `Convert.ToInt32(1/mean(Δt))`
        // 得到 25599 这类偏差值，偏差 1 Hz 会让阶次分析整体错位）。
        double fs = 0.0;
        if (test_run != nullptr) {
            if (const domain::Channel *channel = test_run->find(item.channel)) {
                if (channel->axis.kind == domain::AxisSpec::Kind::uniform_time) {
                    fs = channel->axis.uniform.sample_rate_hz;
                }
            }
        }
        request.parameters[kParamFs] = ParamValue::make_f64(fs);
        request.parameters[kParamFeatureId] =
                ParamValue::make_f64(static_cast<double>(item.feature.value));

        request.options.priority = 2; // 批量
        request.options.batch = record.outcome.id;
        request.options.input_policy = InputPolicy::kRejectIfExceeds;
        if (record.plan.per_task_timeout.count() > 0) {
            request.options.timeout_ms =
                    static_cast<std::uint32_t>(record.plan.per_task_timeout.count());
        }

        const BatchSubmitResult submitted = submit_(request);
        if (submitted.ok) {
            ++record.outcome.accepted;
            record.outcome.children.push_back(submitted.task_id);
            record.live.push_back(submitted.task_id);
            record.items_of[submitted.task_id] = item;
            task_to_batch_[submitted.task_id] = record.outcome.id;
        } else {
            // 被拒**不触发 fail-fast**（§3.3.1 硬规则 3）：一次队列满不该让整个
            // 批次崩掉，那与"部分成功"的业务价值相反。
            ++record.outcome.rejected;
            if (record.outcome.first_error_code.empty()) {
                record.outcome.first_error_code = submitted.error_code;
                record.outcome.first_error_message = submitted.error_message;
            }
        }
    }

    refresh_locked(record);
}

void BatchCoordinator::maybe_finalize_locked(Record &record, std::vector<BatchOutcome> *pending)
{
    if (record.terminal_committed) {
        return;
    }
    // 完成条件（§3.3）：**计划项全部得到终局处置**，而不是"已创建的子任务都结束了"。
    const std::uint32_t settled =
            record.outcome.succeeded + record.outcome.failed + record.outcome.cancelled;
    if (!record.outcome.disposed() || settled != record.outcome.accepted) {
        return;
    }
    record.outcome.state = record.outcome.finalize(record.cancel_requested);
    record.terminal_committed = true;
    if (diag_ != nullptr) {
        const BatchOutcome &out = record.outcome;
        const std::string detail = "batch terminal: accepted=" + std::to_string(out.accepted)
                + " succeeded=" + std::to_string(out.succeeded) + " failed="
                + std::to_string(out.failed) + " cancelled=" + std::to_string(out.cancelled)
                + " rejected=" + std::to_string(out.rejected)
                + " skipped=" + std::to_string(out.skipped);
        diag_->note("batch",
                    out.failed > 0 || out.rejected > 0 ? "batch_partial_or_failed"
                                                       : "batch_completed",
                    detail.c_str(), static_cast<std::int64_t>(out.id),
                    out.failed > 0 ? DiagLevel::kWarn : DiagLevel::kInfo);
    }
    pending->push_back(record.outcome);
}

BatchCoordinator::StartResult BatchCoordinator::start(const BatchPlan &plan)
{
    StartResult result;

    std::vector<ChannelId> channels = plan.channels;
    if (channels.empty()) {
        channels = usable_channels(plan.run);
    }

    std::vector<FeatureId> ids;
    if (plan.feature_ids.empty()) {
        for (std::uint32_t i = 1; i <= 35; ++i) {
            ids.push_back(FeatureId(i));
        }
    } else {
        for (const std::uint32_t raw : plan.feature_ids) {
            const FeatureId id(raw);
            if (!id.valid()) {
                // 不静默丢弃：一个非法 id 让整批拒绝，因为"少算一项"没人会发现。
                result.error_code = "invalid_request";
                result.error_message =
                        "批次里有非法特征编号 " + std::to_string(raw) + "（合法 1..35）";
                return result;
            }
            ids.push_back(id);
        }
    }

    const std::uint64_t planned =
            static_cast<std::uint64_t>(channels.size()) * static_cast<std::uint64_t>(ids.size());
    if (planned == 0) {
        // F-09：空批次在**提交时**就拒，不创建批次、不占队列。
        result.error_code = "empty_batch";
        result.error_message = "批次没有任何可展开的计划项（有效通道 "
                + std::to_string(channels.size()) + " × 特征 " + std::to_string(ids.size()) + "）";
        return result;
    }
    if (planned > 0xFFFFFFFFull) {
        result.error_code = "invalid_request";
        result.error_message = "批次计划项数超出 32 位计数范围";
        return result;
    }

    std::vector<BatchOutcome> pending;
    {
        std::lock_guard<std::mutex> lock(mu_);
        Record record;
        record.plan = plan;
        record.outcome.id = ++next_batch_id_;
        record.outcome.label_zh = plan.label_zh;
        record.outcome.planned = static_cast<std::uint32_t>(planned);
        record.outcome.state = BatchState::kRunning;
        record.outcome.retry_of =
                plan.batch_id == 0 ? std::nullopt : std::optional<BatchId>(plan.batch_id);
        // 旧系统同构：通道外循环、特征内循环（`FormRTA.cs:434-553`）。
        record.items.reserve(static_cast<std::size_t>(planned));
        for (const ChannelId channel : channels) {
            for (const FeatureId id : ids) {
                record.items.push_back(Item{ channel, id });
            }
        }

        expand_locked(record);
        // 全被拒 → 立刻终态（F-35：不能停在 kRunning 等一个永远不会来的子任务）。
        maybe_finalize_locked(record, &pending);

        result.ok = true;
        result.id = record.outcome.id;
        result.outcome = record.outcome;
        batches_.emplace(record.outcome.id, std::move(record));
    }

    TerminalFn callback;
    {
        std::lock_guard<std::mutex> lock(mu_);
        callback = on_terminal_;
    }
    for (const BatchOutcome &outcome : pending) {
        if (callback) {
            callback(outcome);
        }
    }
    return result;
}

void BatchCoordinator::on_child_terminal(TaskId task_id, TaskState state, std::string error_code,
                                         std::string error_message)
{
    if (!is_terminal(state)) {
        // 非终态通知是调用方的错误用法。**不能**顺手把子任务移出在途集合：
        // 那会让 `settled == accepted` 提前成立，批次在子任务还在跑时就宣告完成。
        return;
    }

    std::vector<BatchOutcome> pending;
    {
        std::lock_guard<std::mutex> lock(mu_);
        const auto link = task_to_batch_.find(task_id);
        if (link == task_to_batch_.end()) {
            return; // 不属于任何批次
        }
        const auto batch = batches_.find(link->second);
        if (batch == batches_.end()) {
            return;
        }
        Record &record = batch->second;

        // 幂等：重复通知不重复计数。
        const auto live = std::find(record.live.begin(), record.live.end(), task_id);
        if (live == record.live.end()) {
            return;
        }
        record.live.erase(live);

        switch (state) {
        case TaskState::kSucceeded:
            ++record.outcome.succeeded;
            break;
        case TaskState::kCancelled:
            ++record.outcome.cancelled;
            break;
        case TaskState::kTimedOut:
        case TaskState::kFailed: {
            // 超时按失败计：对批次语义来说"没算出结果"就是失败，
            // 单独一个计数会让 UI 少显示一类失败项。
            ++record.outcome.failed;
            record.outcome.failed_tasks.push_back(task_id);

            ChildFailure failure;
            failure.task_id = task_id;
            const auto item = record.items_of.find(task_id);
            if (item != record.items_of.end()) {
                failure.channel = item->second.channel;
                failure.feature = item->second.feature;
            }
            failure.op_id = kOpFeatureAnalysis;
            // 空错误码会让 UI 显示一个没有原因的失败，所以这里兜底成稳定码。
            failure.error_code = !error_code.empty()
                    ? error_code
                    : (state == TaskState::kTimedOut ? "timeout" : "child_failed");
            failure.error_message = !error_message.empty()
                    ? error_message
                    : (state == TaskState::kTimedOut ? std::string("子任务超时")
                                                     : std::string("子任务执行失败"));
            record.outcome.child_failures.push_back(failure);

            if (record.outcome.first_error_code.empty()) {
                record.outcome.first_error_code = failure.error_code;
                record.outcome.first_error_message = failure.error_message;
            }
            if (record.plan.policy == BatchPolicy::kFailFast) {
                record.fail_fast_stop = true;
            }
            break;
        }
        default:
            break;
        }

        expand_locked(record); // 腾出在途名额后继续展开（M_batch）
        maybe_finalize_locked(record, &pending);
    }

    TerminalFn callback;
    {
        std::lock_guard<std::mutex> lock(mu_);
        callback = on_terminal_;
    }
    for (const BatchOutcome &outcome : pending) {
        if (callback) {
            callback(outcome);
        }
    }
}

std::vector<TaskId> BatchCoordinator::cancel(BatchId id, const std::string &reason)
{
    std::vector<BatchOutcome> pending;
    std::vector<TaskId> live;
    {
        std::lock_guard<std::mutex> lock(mu_);
        const auto batch = batches_.find(id);
        if (batch == batches_.end() || batch->second.terminal_committed) {
            return live;
        }
        Record &record = batch->second;
        record.cancel_requested = true;
        record.cancel_reason = reason;
        record.fail_fast_stop = true; // 停止后续提交
        live = record.live; // 这些**已 accepted**，由调用方去叫停
        refresh_locked(record); // 未提交项 → skipped
        maybe_finalize_locked(record, &pending);
    }

    TerminalFn callback;
    {
        std::lock_guard<std::mutex> lock(mu_);
        callback = on_terminal_;
    }
    for (const BatchOutcome &outcome : pending) {
        if (callback) {
            callback(outcome);
        }
    }
    return live;
}

bool BatchCoordinator::find(BatchId id, BatchOutcome *out) const
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto batch = batches_.find(id);
    if (batch == batches_.end()) {
        return false;
    }
    if (out != nullptr) {
        *out = batch->second.outcome;
    }
    return true;
}

std::vector<BatchId> BatchCoordinator::batch_ids() const
{
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<BatchId> out;
    out.reserve(batches_.size());
    // `std::map` 的迭代顺序就是 id 升序——不再排一次，避免"两个排序规则"。
    for (const auto &kv : batches_) {
        out.push_back(kv.first);
    }
    return out;
}

std::size_t BatchCoordinator::live_batches() const
{
    std::lock_guard<std::mutex> lock(mu_);
    std::size_t n = 0;
    for (const auto &kv : batches_) {
        if (!kv.second.terminal_committed) {
            ++n;
        }
    }
    return n;
}

} // namespace application
} // namespace dva
