// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 对比协调器 M7（P5-S5-02，对应 §3.6 / §10.7 / ADR-P5-F、F-10 / F-36）
//
// ## 这一组用例在防什么
//
// 旧系统"对比"没有对象（`FormRTA.cs:1926-1951` 的 `FileDB()` 全是注释），
// 所以它从来不需要回答下面这些问题。新系统必须回答，而每一条答错都**不会崩**：
//
//   * `kAcrossChannels` 被拆成两个任务 → 轴心轨迹算不出来，但两张时域图看起来
//     "也有数据"（最隐蔽的一种错）；
//   * `kAcrossRuns` 被合成一个任务 → 违反 P4 的 I-1，输入指纹跨了两个文件；
//   * `kind` 与两侧关系不符时"自动改判" → 用户以为在做文件对比，其实在做通道对比；
//   * 对齐策略缺失时默认"从 0 开始" → 两张图看起来对齐，实际错位。
//
// ## `failure_code` 必须按**提交顺序**取，不按到达顺序
//
// 这是本文件里最容易被写成"能过但错"的一条：如果按终结到达顺序取第一个失败，
// 同一份输入两次运行会给出不同的 `failure_code`（调度决定谁先报错）。
// 用例**故意让右侧先终结**，再断言 `failure_code` 是左侧的码——按到达顺序取会红。
//
// DVA_MUTATION:
//   * `kAcrossChannels` 也提交两个任务 → "只有 1 个任务"变红；
//   * `validate_comparison_plan` 对 `kAcrossParameters` 也要求对齐策略 → F-10 的
//     对照组（"同参数对比不需要策略"）变红；
//   * `commit_terminal_locked` 改成"取最后一个失败"或"取先到的" → F-36 顺序断言变红；
//   * `start()` 回滚时不填 `orphans` → "已提交那个必须交还调用方"变红。

#include "dva/application/ComparisonCoordinator.h"

#include "dva/application/RunRepository.h"

#include <cstdio>
#include <functional>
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
                  std::uint64_t sample_count = 100000)
{
    ParsedRun parsed;
    for (const ChannelId id : ids) {
        domain::Channel channel;
        channel.id = id;
        channel.native_index = id;
        channel.name = "ch" + std::to_string(id);
        channel.unit = "g";
        channel.role = domain::ChannelRole::vibration;
        channel.kind = domain::ChannelKind::sync;
        domain::UniformTimeAxis axis;
        axis.sample_rate_hz = kFs;
        channel.axis = domain::AxisSpec::make_uniform_time(axis);
        channel.sample_count = sample_count;
        parsed.run.channels.push_back(channel);
    }
    return repo.add(std::move(parsed));
}

/// 可编排的提交器：逐次给出接受/拒绝，并记录每次请求。
struct ScriptedSubmit
{
    struct Decision
    {
        bool ok = true;
        std::string code;
    };

    std::vector<Decision> script;
    std::vector<AnalysisRequest> requests;
    TaskId next_task_id = 1000;
    /// 脚本下标。**独立于 `requests`**：`requests` 是给断言看的累计列表，
    /// 而脚本必须逐次前进——用 `requests.size()` 当下标会让"清空请求记录"
    /// 顺手把脚本指针也拨回去（第一版就是这么错的，回滚用例因此假红）。
    std::size_t calls = 0;
    /// 提交时的回调（用来构造"终态比 start() 先到"的竞态）。
    std::function<void(TaskId)> on_submit;

    void reset()
    {
        requests.clear();
        calls = 0;
    }

    ComparisonSubmitResult operator()(const AnalysisRequest &request)
    {
        requests.push_back(request);
        const std::size_t index = calls++;
        ComparisonSubmitResult result;
        if (index < script.size() && !script[index].ok) {
            result.ok = false;
            result.error_code = script[index].code;
            result.error_message = "脚本注入：" + script[index].code;
            return result;
        }
        result.ok = true;
        result.task_id = next_task_id++;
        if (on_submit) {
            on_submit(result.task_id);
        }
        return result;
    }
};

ComparisonPlan across_runs(TestRunId left_run, ChannelId left_ch, TestRunId right_run,
                           ChannelId right_ch, std::string policy = "time_origin")
{
    ComparisonPlan plan;
    plan.kind = ComparisonKind::kAcrossRuns;
    plan.left.input.run = left_run;
    plan.left.input.channel = left_ch;
    plan.left.label_zh = "左侧";
    plan.right.input.run = right_run;
    plan.right.input.channel = right_ch;
    plan.right.label_zh = "右侧";
    plan.alignment_policy = std::move(policy);
    plan.operator_id = "spectrum.bode";
    plan.params["fs"] = ParamValue::make_f64(kFs);
    return plan;
}

ComparisonPlan across_channels(TestRunId run, ChannelId left_ch, ChannelId right_ch,
                               std::string policy = "sample_index")
{
    ComparisonPlan plan;
    plan.kind = ComparisonKind::kAcrossChannels;
    plan.left.input.run = run;
    plan.left.input.channel = left_ch;
    plan.right.input.run = run;
    plan.right.input.channel = right_ch;
    plan.alignment_policy = std::move(policy);
    plan.operator_id = "plot.orbit";
    return plan;
}

ComparisonPlan across_params(TestRunId run, ChannelId ch, std::string policy = "")
{
    ComparisonPlan plan;
    plan.kind = ComparisonKind::kAcrossParameters;
    plan.left.input.run = run;
    plan.left.input.channel = ch;
    plan.right.input.run = run;
    plan.right.input.channel = ch;
    plan.alignment_policy = std::move(policy);
    plan.operator_id = "spectrum.bode";
    plan.left.params_override["n"] = ParamValue::make_f64(1024.0);
    plan.right.params_override["n"] = ParamValue::make_f64(2048.0);
    return plan;
}

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    // ============================================================ F-10 对齐策略
    {
        InMemoryRunRepository repo;
        ScriptedSubmit submit;
        ComparisonCoordinator coordinator(repo,
                                          [&](const AnalysisRequest &r) { return submit(r); });

        const TestRunId r1 = add_run(repo, { 0, 1 });
        const TestRunId r2 = add_run(repo, { 0 });

        const ComparisonCoordinator::StartResult runs =
                coordinator.start(across_runs(r1, 0, r2, 0, ""));
        check(!runs.ok, "F-10 跨文件对比未声明对齐策略 → 拒绝");
        check(runs.error_code == "alignment_policy_missing",
              "F-10 拒绝码是 alignment_policy_missing");
        check(submit.requests.empty(), "F-10 被拒时一个任务都没提交");

        const ComparisonCoordinator::StartResult channels =
                coordinator.start(across_channels(r1, 0, 1, ""));
        check(!channels.ok, "F-10 通道对比未声明对齐策略 → 拒绝");
        check(channels.error_code == "alignment_policy_missing", "F-10 通道对比拒绝码一致");

        // ★ 对照组：`kAcrossParameters` **不需要**对齐策略（同一输入）。
        //   若把"必须声明策略"写成无条件检查，这一条会红。
        const ComparisonCoordinator::StartResult params =
                coordinator.start(across_params(r1, 0, ""));
        check(params.ok, "F-10 对照组：同参数对比不需要对齐策略（同一输入）");

        // 声明了就按声明执行，并**回写**到结果（否则"看起来对齐"是假的）。
        const ComparisonCoordinator::StartResult declared =
                coordinator.start(across_runs(r1, 0, r2, 0, "time_origin"));
        check(declared.ok, "F-10 声明对齐策略后接受");
        check(declared.result.alignment_policy == "time_origin", "F-10 对齐策略回写到结果");
        check(submit.requests.size() == 4, "F-10 两条被接受各提交 2 个任务，共 4 次");
    }

    // ====================================================== F-36 kind × 关系
    {
        InMemoryRunRepository repo;
        ScriptedSubmit submit;
        ComparisonCoordinator coordinator(repo,
                                          [&](const AnalysisRequest &r) { return submit(r); });

        const TestRunId r1 = add_run(repo, { 0, 1 });
        const TestRunId r2 = add_run(repo, { 0, 1 });

        // ① 说"跨文件"但两侧同一个 run
        const ComparisonCoordinator::StartResult same_run =
                coordinator.start(across_runs(r1, 0, r1, 1, "time_origin"));
        check(!same_run.ok, "F-36 kAcrossRuns 但同 run → 拒绝");
        check(same_run.error_code == "invalid_request", "F-36 拒绝码是 invalid_request");

        // ② 说"跨通道"但两侧跨 run
        const ComparisonCoordinator::StartResult cross_run =
                coordinator.start(across_channels(r2, 0, 1));
        // 上面这个是合法的（同 run 不同通道），先确认它确实通过，避免"一律拒绝"混过去
        check(cross_run.ok, "F-36 对照组：同 run 不同通道的 kAcrossChannels 通过");

        ComparisonPlan bad_channels = across_channels(r1, 0, 1);
        bad_channels.right.input.run = r2;
        const ComparisonCoordinator::StartResult not_same_run = coordinator.start(bad_channels);
        check(!not_same_run.ok, "F-36 kAcrossChannels 但跨 run → 拒绝");
        check(not_same_run.error_code == "invalid_request", "F-36 跨 run 拒绝码是 invalid_request");

        // ③ 说"跨通道"但两侧同一个通道
        const ComparisonCoordinator::StartResult same_channel =
                coordinator.start(across_channels(r1, 0, 0));
        check(!same_channel.ok, "F-36 kAcrossChannels 但两侧通道相同 → 拒绝");

        // ④ 说"同参数"但通道不同
        ComparisonPlan bad_params = across_params(r1, 0);
        bad_params.right.input.channel = 1;
        const ComparisonCoordinator::StartResult param_diff_channel = coordinator.start(bad_params);
        check(!param_diff_channel.ok, "F-36 kAcrossParameters 但通道不同 → 拒绝");

        // ⑤ **不得自动改判**：被拒之后不能留下一个"其实是另一种 kind"的对比
        const std::size_t before = submit.requests.size();
        const ComparisonCoordinator::StartResult reinterpreted =
                coordinator.start(across_runs(r1, 0, r1, 1, "time_origin"));
        check(!reinterpreted.ok && reinterpreted.error_code == "invalid_request",
              "F-36 再次同 run 仍拒绝（不改判成 kAcrossChannels）");
        check(submit.requests.size() == before, "F-36 拒绝路径不提交任何任务");
        check(coordinator.live() == 1, "F-36 只有那条合法的 kAcrossChannels 在飞");

        // ⑥ 单任务多输入只有一套参数：填了 per-side 覆盖 → 拒绝（不静默忽略）
        ComparisonPlan override_channels = across_channels(r1, 0, 1);
        override_channels.left.params_override["n"] = ParamValue::make_f64(1024.0);
        const ComparisonCoordinator::StartResult overridden = coordinator.start(override_channels);
        check(!overridden.ok,
              "F-36 kAcrossChannels 带 per-side 参数覆盖 → 拒绝（单任务只有一套参数）");
    }

    // ================================================== 任务形态按 kind 分岔
    {
        InMemoryRunRepository repo;
        ScriptedSubmit submit;
        ComparisonCoordinator coordinator(repo,
                                          [&](const AnalysisRequest &r) { return submit(r); });

        const TestRunId r1 = add_run(repo, { 0, 1 });
        const TestRunId r2 = add_run(repo, { 0, 1 });

        // kAcrossRuns → 2 个任务，每个任务只有 1 路输入
        const ComparisonCoordinator::StartResult runs =
                coordinator.start(across_runs(r1, 0, r2, 0));
        check(runs.ok, "形态 kAcrossRuns 接受");
        check(runs.result.children.size() == 2, "形态 kAcrossRuns 产生 2 个任务");
        check(submit.requests.size() == 2, "形态 kAcrossRuns 提交 2 次");
        check(submit.requests[0].inputs.size() == 1 && submit.requests[1].inputs.size() == 1,
              "形态 kAcrossRuns 每个任务只有 1 路输入（I-1 同 run）");
        check(submit.requests[0].inputs[0].run == r1 && submit.requests[1].inputs[0].run == r2,
              "形态 kAcrossRuns 左侧任务绑 r1、右侧任务绑 r2（顺序不乱）");
        check(runs.result.left_run == r1 && runs.result.right_run == r2,
              "形态 kAcrossRuns 结果引用两侧 run");

        submit.requests.clear();

        // kAcrossChannels → **1 个**任务，2 路输入
        const ComparisonCoordinator::StartResult channels =
                coordinator.start(across_channels(r1, 0, 1));
        check(channels.ok, "形态 kAcrossChannels 接受");
        check(channels.result.children.size() == 1, "形态 kAcrossChannels 只有 1 个任务");
        check(submit.requests.size() == 1, "形态 kAcrossChannels 只提交 1 次");
        check(submit.requests[0].inputs.size() == 2, "形态 kAcrossChannels 该任务有 2 路输入");
        check(channels.result.left_task == channels.result.right_task,
              "形态 kAcrossChannels 两侧共用同一个任务（多输入算子的正常形态）");

        submit.requests.clear();

        // kAcrossParameters → 2 个任务，参数各自覆盖（DEV-014）
        const ComparisonCoordinator::StartResult params = coordinator.start(across_params(r1, 0));
        check(params.ok, "形态 kAcrossParameters 接受");
        check(params.result.children.size() == 2, "形态 kAcrossParameters 产生 2 个任务");
        check(submit.requests.size() == 2, "形态 kAcrossParameters 提交 2 次");
        const auto left_n = submit.requests[0].parameters.find("n");
        const auto right_n = submit.requests[1].parameters.find("n");
        check(left_n != submit.requests[0].parameters.end() && left_n->second.scalar == 1024.0,
              "形态 kAcrossParameters 左侧用 1024");
        check(right_n != submit.requests[1].parameters.end() && right_n->second.scalar == 2048.0,
              "形态 kAcrossParameters 右侧用 2048（两套参数真的不同）");
    }

    // ======================================================== 终态聚合
    {
        InMemoryRunRepository repo;
        ScriptedSubmit submit;
        std::vector<ComparisonResult> terminals;
        ComparisonCoordinator coordinator(repo,
                                          [&](const AnalysisRequest &r) { return submit(r); });
        coordinator.set_on_terminal([&](const ComparisonResult &r) { terminals.push_back(r); });

        const TestRunId r1 = add_run(repo, { 0 });
        const TestRunId r2 = add_run(repo, { 0 });

        // 两侧都成功
        const ComparisonCoordinator::StartResult both =
                coordinator.start(across_runs(r1, 0, r2, 0));
        check(both.ok, "聚合 两侧都成功：对比创建");
        check(terminals.empty(), "聚合 未全部终结时不发终态");
        coordinator.on_child_terminal(both.result.left_task, TaskState::kSucceeded, 11);
        check(terminals.empty(), "聚合 只有一侧终结时仍不发终态（不得输出半边对比）");
        coordinator.on_child_terminal(both.result.right_task, TaskState::kSucceeded, 12);
        check(terminals.size() == 1, "聚合 两侧都终结 → 发一次终态");
        check(terminals[0].complete, "聚合 两侧都成功 → complete == true");
        check(terminals[0].failure_code.empty(), "聚合 成功时 failure_code 为空");
        check(terminals[0].left_result_id == 11 && terminals[0].right_result_id == 12,
              "聚合 两侧结果 id 各自归位（左 11 / 右 12）");

        // 重复通知幂等
        coordinator.on_child_terminal(both.result.right_task, TaskState::kSucceeded, 12);
        check(terminals.size() == 1, "聚合 重复终态通知不重复发事件");

        // 左侧成功、右侧失败 → complete=false，失败侧 id 为 0
        const ComparisonCoordinator::StartResult one_fail =
                coordinator.start(across_runs(r1, 0, r2, 0));
        coordinator.on_child_terminal(one_fail.result.left_task, TaskState::kSucceeded, 21);
        coordinator.on_child_terminal(one_fail.result.right_task, TaskState::kFailed, 0,
                                      "execution_failed", "右侧算子报错");
        check(terminals.size() == 2, "聚合 单侧失败也发一次终态");
        check(!terminals[1].complete, "聚合 任一侧失败 → complete == false");
        check(terminals[1].failure_code == "execution_failed", "聚合 失败码来自失败侧");
        check(terminals[1].failure_message_zh == "右侧算子报错", "聚合 失败消息来自失败侧");
        check(terminals[1].right_result_id == 0, "聚合 失败侧没有结果 id");
        check(terminals[1].left_result_id == 21,
              "聚合 成功侧的结果 id 保留（那是事实；消费方靠 complete 判可否比较）");

        // ★ 顺序断言：两侧都失败，**故意让右侧先到**
        const ComparisonCoordinator::StartResult both_fail =
                coordinator.start(across_runs(r1, 0, r2, 0));
        coordinator.on_child_terminal(both_fail.result.right_task, TaskState::kFailed, 0,
                                      "right_err", "右侧先失败");
        coordinator.on_child_terminal(both_fail.result.left_task, TaskState::kFailed, 0, "left_err",
                                      "左侧后失败");
        check(terminals.size() == 3, "聚合 两侧都失败也发一次终态");
        check(terminals[2].failure_code == "left_err",
              "聚合 failure_code 按提交顺序取左侧（不是先到的右侧）");

        // 取消与超时都算失败（不是"没发生"）
        const ComparisonCoordinator::StartResult cancelled =
                coordinator.start(across_runs(r1, 0, r2, 0));
        coordinator.on_child_terminal(cancelled.result.left_task, TaskState::kCancelled, 0,
                                      "cancelled", "用户取消");
        coordinator.on_child_terminal(cancelled.result.right_task, TaskState::kSucceeded, 31);
        check(terminals.size() == 4, "聚合 取消也走终态");
        check(!terminals[3].complete && terminals[3].failure_code == "cancelled",
              "聚合 取消算失败（不是「没发生」）");

        // 非终态通知被忽略
        const ComparisonCoordinator::StartResult ignored =
                coordinator.start(across_runs(r1, 0, r2, 0));
        coordinator.on_child_terminal(ignored.result.left_task, TaskState::kRunning);
        coordinator.on_child_terminal(ignored.result.left_task, TaskState::kCancelRequested);
        check(terminals.size() == 4, "聚合 非终态通知不触发终态");
        coordinator.on_child_terminal(ignored.result.left_task, TaskState::kSucceeded, 41);
        coordinator.on_child_terminal(ignored.result.right_task, TaskState::kTimedOut, 0, "timeout",
                                      "超时");
        check(terminals.size() == 5, "聚合 先收到 kRunning 不影响后续终态");
        check(!terminals[4].complete && terminals[4].failure_code == "timeout",
              "聚合 kTimedOut 算失败");
    }

    // ======================================================== 回滚与孤儿
    {
        InMemoryRunRepository repo;
        ScriptedSubmit submit;
        std::vector<ComparisonResult> terminals;
        ComparisonCoordinator coordinator(repo,
                                          [&](const AnalysisRequest &r) { return submit(r); });
        coordinator.set_on_terminal([&](const ComparisonResult &r) { terminals.push_back(r); });

        const TestRunId r1 = add_run(repo, { 0 });
        const TestRunId r2 = add_run(repo, { 0 });

        submit.script = { { true, {} }, { false, "queue_full" } };
        const ComparisonCoordinator::StartResult partial =
                coordinator.start(across_runs(r1, 0, r2, 0));
        check(!partial.ok, "回滚 第二个任务提交失败 → 整个对比失败");
        check(partial.error_code == "queue_full", "回滚 错误码来自提交校验");
        check(partial.orphans.size() == 1, "回滚 已提交那个任务交还调用方（不是假装没提交）");
        // `!empty()` 必须先判：空 vector 上 `orphans[0]` 是**未定义行为**，
        // 而它在变异测试里"恰好通过"过一次（读到了相邻内存里的 1000）。
        // 一条靠 UB 通过的断言比没有断言更糟——它会把"没交还"伪装成"交还了"。
        check(!partial.orphans.empty() && partial.orphans[0] == 1000,
              "回滚 孤儿是第一个提交的任务 id");
        check(coordinator.live() == 0, "回滚 不留下半个对比");
        check(terminals.empty(), "回滚 不发终态事件");

        // 两侧都失败 → 一个孤儿都没有
        submit.reset();
        submit.script = { { false, "not_found" }, { false, "not_found" } };
        const ComparisonCoordinator::StartResult none =
                coordinator.start(across_runs(r1, 0, r2, 0));
        check(!none.ok && none.orphans.empty(), "回滚 第一个就失败 → 无孤儿");
    }

    // ==================================================== 输入校验（not_found / 区间）
    {
        InMemoryRunRepository repo;
        ScriptedSubmit submit;
        ComparisonCoordinator coordinator(repo,
                                          [&](const AnalysisRequest &r) { return submit(r); });

        const TestRunId r1 = add_run(repo, { 0, 1 }, 1000);

        // `kAcrossChannels` 的校验先比 run 关系，所以"run 不存在"必须用
        // `kAcrossRuns` 构造——否则会被 `invalid_request` 先拦下，
        // 断言拿到的是另一个码（第一版就这么错了，红在"预期 not_found"）。
        const ComparisonCoordinator::StartResult missing_run =
                coordinator.start(across_runs(r1, 0, 999, 0));
        check(!missing_run.ok && missing_run.error_code == "not_found",
              "校验 不存在的 TestRun → not_found");

        ComparisonPlan bad_channel = across_channels(r1, 0, 7);
        const ComparisonCoordinator::StartResult missing_ch = coordinator.start(bad_channel);
        check(!missing_ch.ok && missing_ch.error_code == "not_found",
              "校验 不存在的通道 → not_found");

        ComparisonPlan bad_range = across_channels(r1, 0, 1);
        bad_range.left.input.start = 2000; // 通道只有 1000 点
        const ComparisonCoordinator::StartResult out_of_range = coordinator.start(bad_range);
        check(!out_of_range.ok && out_of_range.error_code == "invalid_request",
              "校验 区间越界 → invalid_request（M5 的 8 个码里区间错归这一类）");
        check(submit.requests.empty(), "校验 全部被拒时一个任务都没提交");
    }

    // ============================================ 终态比 start() 先到（暂存回放）
    {
        InMemoryRunRepository repo;
        ScriptedSubmit submit;
        std::vector<ComparisonResult> terminals;
        ComparisonCoordinator coordinator(repo,
                                          [&](const AnalysisRequest &r) { return submit(r); });
        coordinator.set_on_terminal([&](const ComparisonResult &r) { terminals.push_back(r); });

        const TestRunId r1 = add_run(repo, { 0 });
        const TestRunId r2 = add_run(repo, { 0 });

        // 提交函数在**返回之前**就把终态喂进来——模拟"秒失败的任务在
        // start() 还没登记 children 之前就终结了"。丢弃这条通知会让对比
        // 永远等不到终结（UI 上表现为"一直转圈"）。
        submit.on_submit = [&](TaskId tid) {
            coordinator.on_child_terminal(tid, TaskState::kFailed, 0, "instant_fail", "秒失败");
        };
        const ComparisonCoordinator::StartResult raced =
                coordinator.start(across_runs(r1, 0, r2, 0));
        check(raced.ok, "竞态 先到的终态不影响对比创建");
        check(terminals.size() == 1, "竞态 两条先到的终态被回放 → 立刻出终态");
        check(!terminals[0].complete && terminals[0].failure_code == "instant_fail",
              "竞态 回放的终态生效（不是丢在地上）");
        check(coordinator.live() == 0, "竞态 对比不挂在运行中");
    }

    evidence.set_failures(failures);
    if (failures == 0) {
        std::printf("\nP5_COMPARISON_PASSED\n");
        return 0;
    }
    std::printf("\nP5_COMPARISON_FAILED: %d\n", failures);
    return 1;
}
