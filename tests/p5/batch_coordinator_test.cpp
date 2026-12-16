// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 批次协调器（P5-S4-01 / S4-06，对应 §3.3.1 / §10.6 / Q-03 / Q-11、F-08 / F-09 / F-34 / F-35）
//
// ## 四条最容易写错的计数规则，这里逐条钉住
//
// 1. `accepted + rejected + skipped == planned` 在任何时刻成立；
// 2. **"已 accepted 但还在排队"被取消 → `cancelled`，不是 `skipped`**；
// 3. `rejected` 永不触发 fail-fast；
// 4. `M_batch` 只"暂缓展开"，被暂缓的项**不能**计入 `skipped`。
//
// 第 4 条是最隐蔽的：把"还没轮到"记成"跳过了"，批次会在只跑了 16 项时就
// 宣告完成，而用户看到的是"35 项里 19 项被跳过"——一个根本不存在的事实。
//
// ## F-35 的判据不是终态，是"能不能分清"
//
// 全被拒与全失败终态都是 `kFailed`。真正要断言的是 `all_rejected()`：
// 前者 `accepted == 0 && rejected == planned`，后者 `accepted == planned && failed == planned`。
// 只断言 `state == kFailed` 的用例对这两种情形一视同仁，等于没测。
//
// DVA_MUTATION:
//   * 把 `refresh_locked()` 里 `else { skipped = 0; }` 改成 `skipped = not_submitted`
//     → "M_batch 暂缓展开的项不计 skipped"变红；
//   * 把 `cancel()` 里的 `refresh_locked()` 挪到 `maybe_finalize_locked()` 之后
//     → "取消时未提交项计 skipped"变红；
//   * 把 `all_rejected()` 的 `accepted == 0` 去掉 → F-35 的对照组变红；
//   * 把 `expand_locked()` 的 `BatchWindow` 分支删掉（恒 `count = 0`）
//     → "窗口生效 / 短通道取通道长度" 两条变红，而"未设窗口"仍绿。

#include "dva/application/BatchCoordinator.h"
#include "dva/application/Feature.h"
#include "dva/application/RunRepository.h"
#include "dva/application/Scheduler.h"

#include <cstdio>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "evidence.h"

namespace {

using namespace dva::application;
namespace domain = dva::domain;

int failures = 0;

dva::test::Evidence evidence(DVA_TEST_ID);

void check(bool ok, const char *what)
{
    // 断言计数必须进证据：run.json 的 assertions 字段原先恒为 0，
    // 读者会以为"一条断言都没做"（N-03/A-1 要抓的正是这个形态）。
    evidence.add_assertions(1);
    if (!ok) {
        std::printf("[FAIL] %s\n", what);
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

constexpr double kFs = 25600.0;

TestRunId add_run(InMemoryRunRepository &repo, const std::vector<ChannelId> &ids,
                  domain::ChannelRole role = domain::ChannelRole::vibration,
                  std::uint64_t sample_count = 100000)
{
    ParsedRun parsed;
    parsed.run_id = 0;
    for (const ChannelId id : ids) {
        domain::Channel channel;
        channel.id = id;
        channel.native_index = id;
        channel.name = "ch" + std::to_string(id);
        channel.unit = "g";
        channel.role = role;
        channel.kind = domain::ChannelKind::sync;
        domain::UniformTimeAxis axis;
        axis.sample_rate_hz = kFs;
        axis.t0_s = 0.0;
        channel.axis = domain::AxisSpec::make_uniform_time(axis);
        channel.sample_count = sample_count;
        parsed.run.channels.push_back(channel);
    }
    return repo.add(std::move(parsed));
}

/// 可编排的提交器：记录每次请求，按脚本接受或拒绝。
struct ScriptedSubmit
{
    bool reject_all = false;
    std::string reject_code = "queue_full";
    TaskId next_task_id = 1000;
    std::vector<AnalysisRequest> requests;

    BatchSubmitResult operator()(const AnalysisRequest &request)
    {
        requests.push_back(request);
        BatchSubmitResult result;
        if (reject_all) {
            result.ok = false;
            result.error_code = reject_code;
            result.error_message = "脚本注入：队列满";
            return result;
        }
        result.ok = true;
        result.task_id = next_task_id++;
        return result;
    }
};

BatchPlan make_plan(TestRunId run, std::uint32_t features, ChannelId channel)
{
    BatchPlan plan;
    plan.run = run;
    plan.channels.push_back(channel);
    for (std::uint32_t i = 1; i <= features; ++i) {
        plan.feature_ids.push_back(i);
    }
    plan.common_params["l"] = ParamValue::make_f64(2000.0);
    return plan;
}

std::uint32_t in_flight_of(const BatchOutcome &outcome)
{
    const std::uint32_t settled = outcome.succeeded + outcome.failed + outcome.cancelled;
    return outcome.accepted >= settled ? outcome.accepted - settled : 0;
}

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    // ============================================================ F-09 空批次
    {
        InMemoryRunRepository repo;
        ScriptedSubmit submit;
        BatchCoordinator coordinator(repo, [&](const AnalysisRequest &r) { return submit(r); });

        // 只有转速通道 → 没有"有效通道" → planned == 0
        const TestRunId run = add_run(repo, { 0 }, domain::ChannelRole::speed);
        BatchPlan plan = make_plan(run, 35, 0);
        plan.channels.clear();

        const BatchCoordinator::StartResult result = coordinator.start(plan);
        check(!result.ok, "F-09 空批次被拒（start 不返回 BatchId）");
        check(result.error_code == "empty_batch", "F-09 拒绝码是 empty_batch");
        check(coordinator.live_batches() == 0, "F-09 不创建批次（不占队列）");
        check(submit.requests.empty(), "F-09 一个子任务都没提交");

        // 明确指定的通道不存在 → 协调器**不替提交校验做判断**，照样提交，
        // 让 `AnalysisService` 的八步校验给出真实诊断（not_found / invalid_request）。
        // 在这里静默丢弃会让"通道号写错了"表现为"批次成功但少了几项"。
        const TestRunId run2 = add_run(repo, { 0, 1 });
        BatchPlan plan2 = make_plan(run2, 2, 99);
        const BatchCoordinator::StartResult result2 = coordinator.start(plan2);
        check(result2.ok, "指定不存在的通道时批次仍创建");
        check(result2.outcome.planned == 2, "计划项数按用户给的通道算（不偷偷改）");
        check(result2.outcome.accepted == 2,
              "不存在的通道仍被提交（诊断由提交校验给，协调器不静默丢弃）");
    }

    // ===================================================== F-08 a 全部成功
    {
        InMemoryRunRepository repo;
        ScriptedSubmit submit;
        std::vector<BatchOutcome> terminals;
        BatchCoordinator coordinator(repo, [&](const AnalysisRequest &r) { return submit(r); });
        coordinator.set_on_terminal([&](const BatchOutcome &o) { terminals.push_back(o); });

        const TestRunId run = add_run(repo, { 0 });
        const BatchCoordinator::StartResult started = coordinator.start(make_plan(run, 3, 0));
        check(started.ok, "F-08a 批次创建成功");
        check(started.outcome.planned == 3, "F-08a planned == 3");
        check(started.outcome.accepted == 3, "F-08a 三项都被接受");
        check(started.outcome.state == BatchState::kRunning, "F-08a 起手是 kRunning");
        check(terminals.empty(), "F-08a 还没终结时不发终态事件");

        // 请求内容：fs 与 feature_id 必须逐项对应（不能串位）
        bool fs_ok = true;
        bool ids_ok = true;
        bool batch_tagged = true;
        bool priority_ok = true;
        for (std::size_t i = 0; i < submit.requests.size(); ++i) {
            const AnalysisRequest &request = submit.requests[i];
            const auto fs = request.parameters.find("fs");
            if (fs == request.parameters.end() || fs->second.scalar != kFs) {
                fs_ok = false;
            }
            const auto fid = request.parameters.find("feature_id");
            if (fid == request.parameters.end()
                || fid->second.scalar != static_cast<double>(i + 1)) {
                ids_ok = false;
            }
            if (!request.options.batch.has_value() || *request.options.batch != started.id) {
                batch_tagged = false;
            }
            if (request.options.priority != 2) {
                priority_ok = false;
            }
        }
        check(fs_ok, "F-08a 每个子任务都带通道的 fs（25600，不推导不取整）");
        check(ids_ok, "F-08a feature_id 逐项对应（1,2,3，没有串位）");
        check(batch_tagged, "F-08a 每个子任务都打上了 BatchId");
        check(priority_ok, "F-08a 批量优先级是 2");

        for (const TaskId task : started.outcome.children) {
            coordinator.on_child_terminal(task, TaskState::kSucceeded);
        }

        BatchOutcome final_outcome;
        check(coordinator.find(started.id, &final_outcome), "F-08a 批次可查");
        check(final_outcome.state == BatchState::kSucceeded, "F-08a 全成功 → kSucceeded");
        check(final_outcome.succeeded == 3 && final_outcome.failed == 0, "F-08a 三个成功、零失败");
        check(final_outcome.disposed(), "F-08a 计划项全部终局处置");
        check(final_outcome.all_succeeded(), "F-08a all_succeeded");
        check(!final_outcome.all_rejected(), "F-08a 不是全被拒");
        check(terminals.size() == 1, "F-08a 终态事件恰好一次");
        check(terminals[0].state == BatchState::kSucceeded, "F-08a 终态事件内容正确");
        check(coordinator.live_batches() == 0, "F-08a 终结后没有活跃批次");

        // 幂等：重复通知不重复计数
        coordinator.on_child_terminal(started.outcome.children.front(), TaskState::kSucceeded);
        BatchOutcome after_dup;
        coordinator.find(started.id, &after_dup);
        check(after_dup.succeeded == 3, "F-08a 重复的终态通知不重复计数");
        check(terminals.size() == 1, "F-08a 重复通知不再发终态事件");
    }

    // ===================================================== F-08 b 部分失败
    {
        InMemoryRunRepository repo;
        ScriptedSubmit submit;
        std::vector<BatchOutcome> terminals;
        BatchCoordinator coordinator(repo, [&](const AnalysisRequest &r) { return submit(r); });
        coordinator.set_on_terminal([&](const BatchOutcome &o) { terminals.push_back(o); });

        const TestRunId run = add_run(repo, { 0 });
        const BatchCoordinator::StartResult started = coordinator.start(make_plan(run, 3, 0));

        coordinator.on_child_terminal(started.outcome.children[0], TaskState::kSucceeded);
        coordinator.on_child_terminal(started.outcome.children[1], TaskState::kFailed);
        coordinator.on_child_terminal(started.outcome.children[2], TaskState::kSucceeded);

        BatchOutcome outcome;
        coordinator.find(started.id, &outcome);
        check(outcome.state == BatchState::kPartiallySucceeded,
              "F-08b 部分失败 → kPartiallySucceeded（不报「成功」）");
        check(outcome.succeeded == 2 && outcome.failed == 1, "F-08b 计数如实：2 成功 1 失败");
        check(outcome.failed_tasks.size() == 1,
              "F-08b 失败子任务可单独重试（failed_tasks 有 1 项）");
        check(!outcome.first_error_code.empty(), "F-08b 带首个错误码（不是只有计数）");
        check(terminals.size() == 1 && terminals[0].state == BatchState::kPartiallySucceeded,
              "F-08b 终态事件是 kPartiallySucceeded");
    }

    // ===================================================== F-08 c 全部失败
    {
        InMemoryRunRepository repo;
        ScriptedSubmit submit;
        BatchCoordinator coordinator(repo, [&](const AnalysisRequest &r) { return submit(r); });

        const TestRunId run = add_run(repo, { 0 });
        const BatchCoordinator::StartResult started = coordinator.start(make_plan(run, 3, 0));
        for (const TaskId task : started.outcome.children) {
            coordinator.on_child_terminal(task, TaskState::kFailed);
        }

        BatchOutcome outcome;
        coordinator.find(started.id, &outcome);
        check(outcome.state == BatchState::kFailed, "F-08c 全失败 → kFailed");
        check(outcome.failed == 3 && outcome.succeeded == 0, "F-08c 三个都失败");
        check(!outcome.all_rejected(), "F-08c 全失败**不是**全被拒（accepted == planned）");
    }

    // ======================================= F-08 d 取消：已接受的计 cancelled
    {
        InMemoryRunRepository repo;
        ScriptedSubmit submit;
        BatchCoordinator coordinator(repo, [&](const AnalysisRequest &r) { return submit(r); });

        const TestRunId run = add_run(repo, { 0 });
        const BatchCoordinator::StartResult started = coordinator.start(make_plan(run, 4, 0));
        check(started.outcome.accepted == 4, "F-08d 四项全部 accepted");

        const std::vector<TaskId> live = coordinator.cancel(started.id, "user_cancel");
        check(live.size() == 4, "F-08d cancel 返回 4 个需要叫停的子任务");

        BatchOutcome after_cancel;
        coordinator.find(started.id, &after_cancel);
        check(after_cancel.skipped == 0,
              "F-08d 已 accepted 的项**不计** skipped（§3.3.1 硬规则 2）");
        check(after_cancel.state == BatchState::kRunning, "F-08d 子任务未终结前批次仍在跑");

        for (const TaskId task : live) {
            coordinator.on_child_terminal(task, TaskState::kCancelled);
        }
        BatchOutcome outcome;
        coordinator.find(started.id, &outcome);
        check(outcome.cancelled == 4, "F-08d 四个都计 cancelled");
        check(outcome.state == BatchState::kCancelled, "F-08d 取消且无成功 → kCancelled");
        check(outcome.disposed(), "F-08d 取消后计划项仍全部有归属");
    }

    // ============================== F-08 e 取消：已完成的部分不被隐藏
    {
        InMemoryRunRepository repo;
        ScriptedSubmit submit;
        BatchCoordinator coordinator(repo, [&](const AnalysisRequest &r) { return submit(r); });

        const TestRunId run = add_run(repo, { 0 });
        const BatchCoordinator::StartResult started = coordinator.start(make_plan(run, 4, 0));
        coordinator.on_child_terminal(started.outcome.children[0], TaskState::kSucceeded);
        coordinator.on_child_terminal(started.outcome.children[1], TaskState::kSucceeded);

        const std::vector<TaskId> live = coordinator.cancel(started.id, "user_cancel");
        for (const TaskId task : live) {
            coordinator.on_child_terminal(task, TaskState::kCancelled);
        }

        BatchOutcome outcome;
        coordinator.find(started.id, &outcome);
        check(outcome.succeeded == 2 && outcome.cancelled == 2, "F-08e 2 成功 + 2 取消");
        check(outcome.state == BatchState::kPartiallySucceeded,
              "F-08e 取消不隐藏已成功结果 → kPartiallySucceeded（不是 kCancelled）");
    }

    // =========================== F-08 f 取消时"尚未提交"才计 skipped
    {
        InMemoryRunRepository repo;
        ScriptedSubmit submit;
        BatchCoordinator coordinator(repo, [&](const AnalysisRequest &r) { return submit(r); });
        coordinator.set_max_in_flight(2);

        const TestRunId run = add_run(repo, { 0 });
        const BatchCoordinator::StartResult started = coordinator.start(make_plan(run, 6, 0));
        check(started.outcome.accepted == 2, "F-08f 在途上限 2：只提交了 2 项");

        const std::vector<TaskId> live = coordinator.cancel(started.id, "user_cancel");
        BatchOutcome after_cancel;
        coordinator.find(started.id, &after_cancel);
        check(after_cancel.skipped == 4, "F-08f 未提交的 4 项计 skipped");
        check(after_cancel.accepted == 2, "F-08f accepted 不因取消而变（历史事实）");

        for (const TaskId task : live) {
            coordinator.on_child_terminal(task, TaskState::kCancelled);
        }
        BatchOutcome outcome;
        coordinator.find(started.id, &outcome);
        check(outcome.cancelled == 2 && outcome.skipped == 4,
              "F-08f cancelled=2 / skipped=4（两者不重叠）");
        check(outcome.disposed(), "F-08f 2+0+4 == 6 == planned");
        check(outcome.state == BatchState::kCancelled, "F-08f 终态 kCancelled");
    }

    // ===================================================== F-35 全被拒 vs 全失败
    {
        InMemoryRunRepository repo;
        ScriptedSubmit submit;
        submit.reject_all = true;
        submit.reject_code = "queue_full";
        std::vector<BatchOutcome> terminals;
        BatchCoordinator coordinator(repo, [&](const AnalysisRequest &r) { return submit(r); });
        coordinator.set_on_terminal([&](const BatchOutcome &o) { terminals.push_back(o); });

        const TestRunId run = add_run(repo, { 0 });
        const BatchCoordinator::StartResult started = coordinator.start(make_plan(run, 5, 0));
        check(started.ok, "F-35 全被拒时批次仍然创建（有身份才能查）");
        check(started.outcome.accepted == 0, "F-35 一个都没跑起来（accepted == 0）");
        check(started.outcome.rejected == 5, "F-35 五项全部 rejected");
        check(started.outcome.state == BatchState::kFailed, "F-35 全被拒 → kFailed");
        check(started.outcome.all_rejected(), "F-35 all_rejected() 为真（可与「全失败」区分）");
        check(started.outcome.first_error_code == "queue_full", "F-35 带队列满的错误码");
        check(terminals.size() == 1, "F-35 全被拒立刻提交终态（不停在 kRunning）");
        check(coordinator.live_batches() == 0, "F-35 全被拒的批次不留在活跃集合里");

        // 对照：同样的 planned，但子任务跑起来后全失败
        InMemoryRunRepository repo2;
        ScriptedSubmit submit2;
        BatchCoordinator coordinator2(repo2, [&](const AnalysisRequest &r) { return submit2(r); });
        const TestRunId run2 = add_run(repo2, { 0 });
        const BatchCoordinator::StartResult started2 = coordinator2.start(make_plan(run2, 5, 0));
        for (const TaskId task : started2.outcome.children) {
            coordinator2.on_child_terminal(task, TaskState::kFailed);
        }
        BatchOutcome outcome2;
        coordinator2.find(started2.id, &outcome2);
        check(outcome2.state == BatchState::kFailed, "F-35 对照组也是 kFailed（终态一样）");
        check(!outcome2.all_rejected(), "F-35 对照组 all_rejected() 为假（这才是区别所在）");
        check(outcome2.accepted == 5, "F-35 对照组 accepted == planned（真的跑过）");
    }

    // ============================================ M_batch：暂缓展开不是跳过
    {
        InMemoryRunRepository repo;
        ScriptedSubmit submit;
        BatchCoordinator coordinator(repo, [&](const AnalysisRequest &r) { return submit(r); });
        coordinator.set_max_in_flight(2);

        const TestRunId run = add_run(repo, { 0 });
        const BatchCoordinator::StartResult started = coordinator.start(make_plan(run, 6, 0));
        check(started.outcome.accepted == 2, "M_batch 在途上限 2：先提交 2 项");
        check(started.outcome.skipped == 0,
              "M_batch 被暂缓的 4 项**不计** skipped（它们还会被提交）");
        check(!started.outcome.disposed(), "M_batch 暂缓期间批次未完成");

        std::vector<TaskId> live = started.outcome.children;
        std::uint32_t observed_max = in_flight_of(started.outcome);
        std::uint32_t settled = 0;
        while (!live.empty()) {
            const TaskId task = live.front();
            live.erase(live.begin());
            coordinator.on_child_terminal(task, TaskState::kSucceeded);
            ++settled;

            BatchOutcome snapshot;
            coordinator.find(started.id, &snapshot);
            observed_max = std::max(observed_max, in_flight_of(snapshot));
            // 新展开的子任务加入待终结列表
            for (std::size_t i = settled + live.size(); i < snapshot.children.size(); ++i) {
                live.push_back(snapshot.children[i]);
            }
        }

        BatchOutcome outcome;
        coordinator.find(started.id, &outcome);
        check(outcome.accepted == 6, "M_batch 六项最终全部提交（一个都没丢）");
        check(outcome.succeeded == 6, "M_batch 六项全部成功");
        check(observed_max <= 2, "M_batch 在途子任务从未超过上限 2");
        check(outcome.state == BatchState::kSucceeded, "M_batch 最终 kSucceeded");
        check(coordinator.max_in_flight() == 2, "max_in_flight 可配置并生效");

        bool threw = false;
        try {
            coordinator.set_max_in_flight(0);
        } catch (const std::invalid_argument &) {
            threw = true;
        }
        check(threw, "max_in_flight == 0 被拒（否则批次永远停在 kRunning）");
    }

    // ===================================================== 非法特征编号
    {
        InMemoryRunRepository repo;
        ScriptedSubmit submit;
        BatchCoordinator coordinator(repo, [&](const AnalysisRequest &r) { return submit(r); });
        const TestRunId run = add_run(repo, { 0 });

        BatchPlan plan = make_plan(run, 2, 0);
        plan.feature_ids.push_back(36);
        const BatchCoordinator::StartResult result = coordinator.start(plan);
        check(!result.ok && result.error_code == "invalid_request",
              "非法特征编号 36 → invalid_request（不静默丢弃）");
        check(submit.requests.empty(), "非法批次一个子任务都没提交");
    }

    // ===================================================== F-34 反饥饿量化上界
    {
        // Q-11 的口径：给定"交互队列持续有新任务、批量队列有 1 个任务、
        // m2c 并发 = 1"，批量必须在 ≤ 2×K_STARVE 次**符合条件派发**内执行。
        //
        // 这里用纯函数 `pick_class` 逐次模拟：每派发一次交互，`interactive_streak`
        // +1；数到批量被选中为止。`k_starve` 取 1/2/4/8 四档，避免"只有 8 成立"
        // 这种把常数写死的假绿。
        bool all_bounded = true;
        bool all_reached = true;
        for (const std::uint32_t k : { 1u, 2u, 4u, 8u }) {
            DispatchState state;
            state.queued_interactive = true;
            state.slot_interactive = true;
            state.queued_batch = true;
            state.slot_batch = true;

            std::uint32_t eligible = 0;
            PickResult pick = PickResult::kNone;
            const std::uint32_t guard = 4 * k + 8; // 防死循环的上界
            while (eligible < guard) {
                ++eligible;
                pick = pick_class(state, k);
                if (pick == PickResult::kBatch) {
                    break;
                }
                ++state.interactive_streak; // 派发了一次交互
            }
            if (pick != PickResult::kBatch) {
                all_reached = false;
            }
            if (eligible > 2 * k) {
                all_bounded = false;
            }
        }
        check(all_reached, "F-34 交互持续到达时批量最终一定被派发（不会永久饥饿）");
        check(all_bounded, "F-34 批量在 ≤ 2×K_STARVE 次符合条件派发内执行（k=1/2/4/8 四档）");

        // 批量不可派发时 streak 不得推进——否则"让位"会让给一个空类，
        // 表现为派发器空转（v2.1 的忙循环变体）。
        DispatchState no_batch_slot;
        no_batch_slot.queued_interactive = true;
        no_batch_slot.slot_interactive = true;
        no_batch_slot.queued_batch = true; // 有活但没槽
        no_batch_slot.slot_batch = false;
        no_batch_slot.interactive_streak = 8;
        check(pick_class(no_batch_slot, 8) == PickResult::kInteractive,
              "F-34 批量有活但无槽时仍派发交互（不返回不可派发的类）");
    }

    // ================================================ 分析窗口（BatchWindow）
    //
    // 在线流水线给每个计划项选一个窗口（旧系统是"前 5 万点"）。窗口写错的表现
    // 不是崩，而是**算的是整条 10 万点**——结果看着对，耗时与内存却是两倍，
    // 而且没有任何地方能看出来。所以这里断言请求体里的 `count`，不是断言"提交了"。
    {
        InMemoryRunRepository repo;
        ScriptedSubmit submit;
        BatchCoordinator coordinator(repo, [&](const AnalysisRequest &r) { return submit(r); });

        const TestRunId run = add_run(repo, { 0 });
        BatchPlan plan = make_plan(run, 2, 0);
        plan.window.start = 0;
        plan.window.max_points = 50000;

        const BatchCoordinator::StartResult started = coordinator.start(plan);
        check(started.ok, "带窗口的批次能启动");
        check(submit.requests.size() == 2, "窗口批次提交了两个计划项（窗口不改变项数）");

        bool window_honoured = submit.requests.size() == 2;
        for (const AnalysisRequest &r : submit.requests) {
            window_honoured = window_honoured && !r.inputs.empty() && r.inputs[0].start == 0
                    && r.inputs[0].count == 50000;
        }
        check(window_honoured, "窗口生效：count=50000（不是 0——0 会算整条 10 万点）");
    }

    // 短通道：窗口比通道长时必须取通道长度。否则 `resolve_range` 会以
    // `SpanOutOfRange` 把整批拒掉，而"文件短"本身是合法输入。
    {
        InMemoryRunRepository repo;
        ScriptedSubmit submit;
        BatchCoordinator coordinator(repo, [&](const AnalysisRequest &r) { return submit(r); });

        const TestRunId run = add_run(repo, { 0 }, domain::ChannelRole::vibration, 3000);
        BatchPlan plan = make_plan(run, 1, 0);
        plan.window.max_points = 50000;

        const BatchCoordinator::StartResult started = coordinator.start(plan);
        check(started.ok, "短通道批次能启动");
        check(submit.requests.size() == 1 && !submit.requests[0].inputs.empty()
                      && submit.requests[0].inputs[0].count == 3000,
              "短通道取通道长度（3000），不是 50000");
    }

    // 不设窗口 = 整通道：P5 冻结时的行为不能因为新增字段而改变。
    {
        InMemoryRunRepository repo;
        ScriptedSubmit submit;
        BatchCoordinator coordinator(repo, [&](const AnalysisRequest &r) { return submit(r); });

        const TestRunId run = add_run(repo, { 0 });
        BatchPlan plan = make_plan(run, 1, 0);
        const BatchCoordinator::StartResult started = coordinator.start(plan);
        check(started.ok && submit.requests.size() == 1 && !submit.requests[0].inputs.empty()
                      && submit.requests[0].inputs[0].count == 0,
              "未设窗口时 count=0（整通道，与 P5 冻结行为一致）");
    }

    evidence.set_failures(failures);
    if (failures == 0) {
        std::printf("\nP5_BATCH_COORDINATOR_PASSED\n");
        return 0;
    }
    std::printf("\nP5_BATCH_COORDINATOR_FAILED: %d\n", failures);
    return 1;
}
