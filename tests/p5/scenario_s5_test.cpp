// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// P5-S5 场景：SC-07 文件对比 + SC-08 双通道轴心轨迹（对应 §11.3、§3.6、§10.7）
//
// ## 夹具是**按实测事实构造**的，不是真实 `.dxd`
//
// 本用例的通道布局照抄 R-01 的实测元数据（`P5-S0-FACTS.md`）：
// ch0 / ch1 = 7,680,000 点 @ 25600 Hz 同步振动；ch4 = 1,567 点异步转速通道。
// 但**样本不来自真实文件**，理由要写清楚，否则下一个人会以为这是端到端证据：
//
//   * SC-07 / SC-08 的被测性质（组合形态、绑定顺序、长度不一致拒绝、输出轴类型）
//     与样本内容无关——换成真实 109 MB 文件只会让同一个结论多跑几分钟；
//   * 真实文件上的通道事实由 S2 的 data 层覆盖（SC-04a / REC-03/04/05，
//     `p5.scenario_s2` 真的打开 `.dxd` 并读样本）。
//
// 所以本用例挂在 `fast` 标签，**不是** `data` 标签。别把它当"跑过真实数据"。
//
// ## SC-08 ③ 的反循环写法
//
// "输出轴不是时间轴"如果只断言 `ctx.output_axes` 里放的是 `none`，那是在断言
// 自己写的夹具。所以这里跑 **M11 的 `validate()`**，断言的是**产物**的轴；
// 再用一次"故意喂时间轴"的**对照**证明这条断言是敏感的（喂什么就变什么）。
//
// DVA_MUTATION:
//   * `kAcrossChannels` 改成提交两个任务 → SC-08 ① 变红；
//   * `make_request` 里把两侧 inputs 顺序写反 → SC-08 ② 变红；
//   * M11 的 `o.axis = ctx.output_axes[i]` 删掉（保留候选自带的轴）→ SC-08 ③ 变红；
//   * `start()` 去掉 `length_mismatch` 检查 → SC-08 ④ 变红。

#include "dva/application/ComparisonCoordinator.h"

#include "dva/application/ExecutionBackend.h"
#include "dva/application/InMemoryIdSource.h"
#include "dva/application/Resource.h"
#include "dva/application/ResultAssembler.h"
#include "dva/application/RunRepository.h"
#include "dva/application/TaskManager.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/EngineFacade.h"
#include "dva/application/ports/ResultStore.h"

#include <cstdio>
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

// R-01 的实测事实（`P5-S0-FACTS.md` §1）
constexpr double kFs = 25600.0;
constexpr std::uint64_t kVibSamples = 7680000; // ch0 / ch1
constexpr std::uint64_t kRpmSamples = 1567; // ch4

/// 一个同步振动通道。
domain::Channel vibration(ChannelId id, std::uint64_t count)
{
    domain::Channel ch;
    ch.id = id;
    ch.native_index = id;
    ch.name = "测点" + std::to_string(id);
    ch.unit = "g";
    ch.role = domain::ChannelRole::vibration;
    ch.kind = domain::ChannelKind::sync;
    domain::UniformTimeAxis axis;
    axis.sample_rate_hz = kFs;
    ch.axis = domain::AxisSpec::make_uniform_time(axis);
    ch.sample_count = count;
    return ch;
}

/// 异步转速通道（ch4）。**不是等间隔采样**——把它当 `uniform_time` 就是 SC-08 要暴露的错。
domain::Channel rpm_channel(ChannelId id, std::uint64_t count)
{
    domain::Channel ch;
    ch.id = id;
    ch.native_index = id;
    ch.name = "转速";
    ch.unit = "rpm";
    ch.role = domain::ChannelRole::speed;
    ch.kind = domain::ChannelKind::async;
    domain::TimestampedAxis stamped;
    stamped.source = domain::TimestampedAxis::Source::native;
    stamped.t0_s = 0.0;
    stamped.t_last_s = 300.0;
    ch.axis = domain::AxisSpec::make_timestamped(stamped);
    ch.sample_count = count;
    return ch;
}

TestRunId add_vibration_run(InMemoryRunRepository &repo, const std::vector<ChannelId> &ids)
{
    ParsedRun parsed;
    for (const ChannelId id : ids) {
        parsed.run.channels.push_back(vibration(id, kVibSamples));
    }
    return repo.add(std::move(parsed));
}

struct ScriptedSubmit
{
    std::vector<AnalysisRequest> requests;
    TaskId next_task_id = 7000;
    std::string reject_code; // 非空 → 拒绝

    ComparisonSubmitResult operator()(const AnalysisRequest &request)
    {
        requests.push_back(request);
        ComparisonSubmitResult result;
        if (!reject_code.empty()) {
            result.ok = false;
            result.error_code = reject_code;
            return result;
        }
        result.ok = true;
        result.task_id = next_task_id++;
        return result;
    }
};

// ---------------------------------------------------------------- M11 夹具

class SilentLease final : public IEngineLease
{
public:
    EngineReply invoke(const OperatorId &, const ParameterSet &,
                       const std::vector<std::vector<double>> &inputs,
                       const std::vector<std::uint64_t> &) override
    {
        EngineReply reply;
        if (!inputs.empty()) {
            reply.written.push_back(static_cast<std::uint64_t>(inputs[0].size()));
        }
        return reply;
    }
    bool held() const noexcept override { return true; }
};

class SilentFacade final : public IEngineFacade
{
public:
    std::unique_ptr<IEngineLease> acquire(const std::string &, std::string *) override
    {
        return std::unique_ptr<IEngineLease>(new SilentLease());
    }
    bool available(const std::string &, std::string *) const override { return true; }
};

OutputDesc make_output(const std::string &id, std::uint64_t n)
{
    OutputDesc o;
    o.output_id = id;
    o.dims = { n };
    o.unit = "mm";
    o.data.assign(static_cast<std::size_t>(n), 0.25);
    return o;
}

InputRange make_range(std::uint64_t n)
{
    InputRange r;
    r.count = n;
    r.requested_span = n;
    r.original_count = n;
    r.analysed_count = n;
    r.decision = "as_requested";
    return r;
}

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    // ==================================================== SC-07 文件对比
    {
        InMemoryRunRepository repo;
        ScriptedSubmit submit;
        std::vector<ComparisonResult> terminals;
        ComparisonCoordinator coordinator(repo,
                                          [&](const AnalysisRequest &r) { return submit(r); });
        coordinator.set_on_terminal([&](const ComparisonResult &r) { terminals.push_back(r); });

        const TestRunId r1 = add_vibration_run(repo, { 0 });
        const TestRunId r2 = add_vibration_run(repo, { 0 });

        ComparisonPlan plan;
        plan.kind = ComparisonKind::kAcrossRuns;
        plan.left.input.run = r1;
        plan.left.input.channel = 0;
        plan.left.label_zh = "第一次采集";
        plan.right.input.run = r2;
        plan.right.input.channel = 0;
        plan.right.label_zh = "第二次采集";
        plan.alignment_policy = "time_origin";
        plan.operator_id = "spectrum.bode";
        plan.params["fs"] = ParamValue::make_f64(kFs);

        const ComparisonCoordinator::StartResult started = coordinator.start(plan);

        // ---- ① 两个独立子任务，各自 inputs 全属同一个 TestRun ----
        check(started.ok, "SC-07 ① 文件对比创建成功");
        check(started.result.children.size() == 2, "SC-07 ① 生成两个独立子任务");
        check(submit.requests.size() == 2, "SC-07 ① 提交了两次（不是一个合并任务）");
        bool single_run_each = true;
        for (const AnalysisRequest &req : submit.requests) {
            if (req.inputs.empty()) {
                single_run_each = false;
                break;
            }
            const TestRunId run = req.inputs[0].run;
            for (const InputRef &ref : req.inputs) {
                if (ref.run != run) {
                    single_run_each = false;
                }
            }
        }
        check(single_run_each,
              "SC-07 ① 每个子任务的 inputs 全部属于同一个 TestRun（I-1 未被破坏）");
        check(submit.requests[0].inputs[0].run == r1 && submit.requests[1].inputs[0].run == r2,
              "SC-07 ① 左任务绑 r1、右任务绑 r2（两个 run 各进一个任务）");
        check(submit.requests[0].inputs.size() == 1 && submit.requests[1].inputs.size() == 1,
              "SC-07 ① 每个子任务只有 1 路输入");

        // ---- ② 结果明确引用两个 run_id 与两个 task_id ----
        check(started.result.left_run == r1 && started.result.right_run == r2,
              "SC-07 ② 结果引用两个 run_id");
        check(started.result.left_task != 0 && started.result.right_task != 0
                      && started.result.left_task != started.result.right_task,
              "SC-07 ② 结果引用两个不同的 task_id");
        check(started.result.children[0] == started.result.left_task
                      && started.result.children[1] == started.result.right_task,
              "SC-07 ② children 顺序 = 左、右（与提交顺序一致）");
        check(started.result.alignment_policy == "time_origin", "SC-07 ② 对齐策略写进结果");
        check(started.result.left_range.requested_span == kVibSamples
                      && started.result.right_range.requested_span == kVibSamples,
              "SC-07 ② 两侧 input_range 都记录在结果里");

        // ---- ③ 任一侧失败 → 整体失败，不出"半边对比" ----
        coordinator.on_child_terminal(started.result.left_task, TaskState::kSucceeded, 501);
        check(terminals.empty(), "SC-07 ③ 只有一侧成功时不发终态（不得输出半边对比）");
        coordinator.on_child_terminal(started.result.right_task, TaskState::kFailed, 0,
                                      "execution_failed", "右侧算子返回错误");
        check(terminals.size() == 1, "SC-07 ③ 两侧都终结才发终态");
        check(!terminals[0].complete, "SC-07 ③ 一侧失败 → complete == false");
        check(terminals[0].failure_code == "execution_failed", "SC-07 ③ 失败码可追溯到失败侧");
        check(terminals[0].right_result_id == 0, "SC-07 ③ 失败侧没有结果 id（不会伪造一个）");

        // ---- ④ 两种 kind 走**不同**校验路径 ----
        ComparisonPlan same_run = plan;
        same_run.right.input.run = r1; // 说"跨文件"但同 run
        same_run.right.input.channel = 1;
        const ComparisonCoordinator::StartResult kind_runs = coordinator.start(same_run);
        check(!kind_runs.ok && kind_runs.error_code == "invalid_request",
              "SC-07 ④ kAcrossRuns 要求不同 run");

        ComparisonPlan cross_run = plan;
        cross_run.kind = ComparisonKind::kAcrossChannels;
        cross_run.alignment_policy = "sample_index";
        cross_run.operator_id = "plot.orbit";
        const ComparisonCoordinator::StartResult kind_channels = coordinator.start(cross_run);
        check(!kind_channels.ok && kind_channels.error_code == "invalid_request",
              "SC-07 ④ kAcrossChannels 要求同 run（与上一条是两条不同的判据）");
    }

    // ============================================== SC-08 双通道轴心轨迹
    {
        InMemoryRunRepository repo;
        ScriptedSubmit submit;
        std::vector<ComparisonResult> terminals;
        ComparisonCoordinator coordinator(repo,
                                          [&](const AnalysisRequest &r) { return submit(r); });
        coordinator.set_on_terminal([&](const ComparisonResult &r) { terminals.push_back(r); });

        // 一个 run 里同时有 ch0 / ch1（正交双通道）与 ch4（异步转速，1,567 点）
        ParsedRun parsed;
        parsed.run.channels.push_back(vibration(0, kVibSamples));
        parsed.run.channels.push_back(vibration(1, kVibSamples));
        parsed.run.channels.push_back(rpm_channel(4, kRpmSamples));
        const TestRunId r0 = repo.add(std::move(parsed));

        ComparisonPlan orbit;
        orbit.kind = ComparisonKind::kAcrossChannels;
        orbit.left.input.run = r0;
        orbit.left.input.channel = 0;
        orbit.left.input.count = 7680000;
        orbit.left.label_zh = "水平";
        orbit.right.input.run = r0;
        orbit.right.input.channel = 1;
        orbit.right.input.count = 7680000;
        orbit.right.label_zh = "垂直";
        orbit.alignment_policy = "sample_index";
        orbit.operator_id = "plot.orbit";

        const ComparisonCoordinator::StartResult started = coordinator.start(orbit);

        // ---- ① 只有一个任务，inputs 长度 2 ----
        check(started.ok, "SC-08 ① 轴心轨迹创建成功");
        check(started.result.children.size() == 1, "SC-08 ① 只有**一个** AnalysisTask");
        check(submit.requests.size() == 1, "SC-08 ① 只提交了一次（拆成两个就算不出轨迹）");
        check(submit.requests[0].inputs.size() == 2, "SC-08 ① 该任务有 2 路输入");
        check(started.result.left_task == started.result.right_task,
              "SC-08 ① 两侧共用同一个任务（多输入算子的正常形态，不是半边）");

        // ---- ② 两路绑定正确，且顺序被保留 ----
        check(submit.requests[0].inputs[0].channel == 0
                      && submit.requests[0].inputs[1].channel == 1,
              "SC-08 ② 输入顺序 = 左(ch0 水平)、右(ch1 垂直)");
        check(submit.requests[0].inputs[0].count == 7680000
                      && submit.requests[0].inputs[1].count == 7680000,
              "SC-08 ② 两路区间都按请求原样传递（没有被改写）");

        // 交换两侧 → 顺序必须跟着换（否则上一条只是"恰好有 2 路"）
        submit.requests.clear();
        ComparisonPlan swapped = orbit;
        swapped.left.input.channel = 1;
        swapped.right.input.channel = 0;
        const ComparisonCoordinator::StartResult swapped_result = coordinator.start(swapped);
        check(swapped_result.ok, "SC-08 ② 交换两侧后仍创建成功");
        check(submit.requests[0].inputs[0].channel == 1
                      && submit.requests[0].inputs[1].channel == 0,
              "SC-08 ② 交换后输入顺序跟着换（绑定不是写死的）");

        // ---- ③ 输出轴不是时间轴（跑 M11，断言产物）----
        {
            SilentFacade facade;
            ResourceLedger ledger(1ULL << 30);
            ManualClock clock;
            InMemoryResultStore store;
            TaskManager tasks(ledger, clock, store);
            ExecutionBackend backend(facade);
            dva::application::InMemoryIdSource ids;
            ResultAssembler assembler(backend, tasks, clock, ids, nullptr);

            Candidate cand;
            cand.outputs.push_back(make_output("xo", 1000));
            cand.outputs.push_back(make_output("yo", 1000));
            // ★ 候选自带一个**错的**轴：时间轴 + 输入的 fs。
            //
            // 这不是虚构——一个"照抄输入轴"的后端正是最可能的错法，而
            // `OutputDesc::axis` 的默认值恰好是 `none`。若候选留着默认值，
            // "产物轴是 none"这条断言在"根本没盖章"的实现下**照样通过**
            // （第一版就是这样，变异 3 只红在对照上）。把错轴放进去，
            // 断言才真的要求"目录契约覆盖了候选"。
            domain::UniformTimeAxis wrong_axis;
            wrong_axis.sample_rate_hz = kFs;
            cand.outputs[0].axis = domain::AxisSpec::make_uniform_time(wrong_axis);
            cand.outputs[1].axis = domain::AxisSpec::make_uniform_time(wrong_axis);
            cand.fed_counts.push_back(7680000);
            cand.fed_counts.push_back(7680000);

            ValidationContext ctx;
            ctx.tid = 1;
            ctx.test_run_id = r0;
            ctx.channel_id = 0;
            ctx.input_source = "run:1/ch:0+ch:1";
            ctx.ranges.push_back(make_range(7680000));
            ctx.ranges.push_back(make_range(7680000));
            ctx.op_id = "plot.orbit";
            ctx.op_version = "m2c-0.1.0";
            ctx.engine_id = "engine.m2c";
            ctx.engine_version = "0.1.0";
            ctx.expected_output_count = 2;
            ctx.plan_elements.assign(2, 1000);
            ctx.output_units.assign(2, "mm");
            // 目录契约（`ops/catalog.json` 的 `plot.orbit.outputs[].axes`）= ["none","none"]。
            // 这个值由 `check_output_axes`（p5_gates）从目录里读并与 Axis.h 的
            // 枚举名比对，所以这里写死 `none` 不是"自己证明自己"。
            ctx.output_axes.assign(2, domain::AxisSpec::make_none());
            ctx.engine_declared_quality = QualityLevel::kExact;

            const ValidationOutcome v = assembler.validate(cand, ctx);
            check(v.ok, "SC-08 ③ 轴心轨迹输出通过 M11 校验");
            check(v.result.outputs.size() == 2, "SC-08 ③ 两路输出都在");
            check(v.result.outputs[0].axis.kind == domain::AxisSpec::Kind::none
                          && v.result.outputs[1].axis.kind == domain::AxisSpec::Kind::none,
                  "SC-08 ③ 输出轴 kind == none（不是 uniform_time）");
            check(v.result.outputs[0].axis.uniform.sample_rate_hz == 0.0
                          && v.result.outputs[1].axis.uniform.sample_rate_hz == 0.0,
                  "SC-08 ③ 没有把输入的 fs=25600 塞进轴里（不出现伪造的时间轴）");

            // **对照**：同一份候选，把目录轴换成频率轴 → 产物的轴就变成频率轴。
            // 没有这条，"轴是 none"可能只是"候选本来就是 none"。
            ValidationContext with_freq = ctx;
            domain::FrequencyAxis freq_axis;
            freq_axis.f_max_hz = 12800.0;
            freq_axis.bins = 3201;
            freq_axis.resolution_hz = 4.0;
            with_freq.output_axes.assign(2, domain::AxisSpec::make_frequency(freq_axis));
            const ValidationOutcome control = assembler.validate(cand, with_freq);
            check(control.ok, "SC-08 ③ 对照：喂频率轴也能通过校验（证明断言不是靠拒绝）");
            check(control.result.outputs[0].axis.kind == domain::AxisSpec::Kind::frequency,
                  "SC-08 ③ 对照：目录轴覆盖候选自带的错轴（断言对输入敏感）");
        }

        // ---- ④ 第二路 1,567 点 → 必须拒绝，不得静默截到较短者 ----
        submit.requests.clear();
        ComparisonPlan mismatched = orbit;
        mismatched.right.input.channel = 4; // 异步转速通道，1,567 点
        mismatched.right.input.count = kRpmSamples;
        const ComparisonCoordinator::StartResult mismatch = coordinator.start(mismatched);
        check(!mismatch.ok, "SC-08 ④ 两路点数不同 → 拒绝");
        check(mismatch.error_code == "length_mismatch", "SC-08 ④ 拒绝码是 length_mismatch");
        check(submit.requests.empty(), "SC-08 ④ 拒绝时不提交任何任务（不截断、不硬算）");
        check(mismatch.error_message.find("1567") != std::string::npos,
              "SC-08 ④ 错误消息写出实际点数（用户要知道差多少）");

        // `count == 0`（到末尾）也要被解析成真实点数再比——否则 7680000 vs 1567
        // 会退化成 7680000 vs 0，两个都"不同"，只是恰好也拒绝。
        submit.requests.clear();
        ComparisonPlan implicit = orbit;
        implicit.left.input.count = 0;
        implicit.right.input.count = 0;
        const ComparisonCoordinator::StartResult same_span = coordinator.start(implicit);
        check(same_span.ok, "SC-08 ④ 两侧 count==0 时按通道全长解析 → 7680000 == 7680000 通过");

        ComparisonPlan implicit_bad = implicit;
        implicit_bad.right.input.channel = 4;
        const ComparisonCoordinator::StartResult implicit_mismatch =
                coordinator.start(implicit_bad);
        check(!implicit_mismatch.ok && implicit_mismatch.error_code == "length_mismatch",
              "SC-08 ④ 一侧 count==0、另一侧 1567 → 仍按解析后的点数拒绝");

        // ---- ⑤ 两路来自不同 TestRun → InvalidRequest ----
        const TestRunId other = add_vibration_run(repo, { 1 });
        ComparisonPlan cross = orbit;
        cross.right.input.run = other;
        const ComparisonCoordinator::StartResult cross_result = coordinator.start(cross);
        check(!cross_result.ok && cross_result.error_code == "invalid_request",
              "SC-08 ⑤ 两路来自不同 TestRun → InvalidRequest");

        // 全部通过后，把唯一那个任务的终态补上，确认"单任务失败 = 整体失败"
        // （§3.6 规则 6：`kAcrossChannels` 的"一侧失败"表现为整个任务失败）
        coordinator.on_child_terminal(swapped_result.result.left_task, TaskState::kFailed, 0,
                                      "orbit_failed", "轨迹算子报错");
        check(terminals.size() == 1 && !terminals[0].complete,
              "SC-08 单任务失败 → 整体 complete == false（没有第二个任务可以「半边成功」）");
    }

    // ============================================ 轴原语（T-APP-025 落地验收）
    //
    // GATE-P5-08 的判据在 Python 侧（`check_output_axes` 读目录、拿 `Axis.h`
    // 的枚举名比对）。这里补的是**词表的另一半**：名字 → `Kind` 的唯一解析器。
    // 两边缺一条，"目录写的是 `frequency`" 与 "代码认 `frequency`" 就可能对不上，
    // 而那种对不上不会崩——只会让轴静默变成 `none`。
    {
        check(std::string(domain::axis_kind_name(domain::AxisSpec::Kind::none)) == "none",
              "轴原语 none 的名字是 none");
        check(std::string(domain::axis_kind_name(domain::AxisSpec::Kind::uniform_time))
                      == "uniform_time",
              "轴原语 uniform_time 的名字");
        check(std::string(domain::axis_kind_name(domain::AxisSpec::Kind::timestamped))
                      == "timestamped",
              "轴原语 timestamped 的名字");
        check(std::string(domain::axis_kind_name(domain::AxisSpec::Kind::order)) == "order",
              "轴原语 order 的名字");
        check(std::string(domain::axis_kind_name(domain::AxisSpec::Kind::angle)) == "angle",
              "轴原语 angle 的名字");
        check(std::string(domain::axis_kind_name(domain::AxisSpec::Kind::frequency)) == "frequency",
              "轴原语 frequency 的名字（T-APP-025 新增）");
        check(std::string(domain::axis_kind_name(domain::AxisSpec::Kind::rpm)) == "rpm",
              "轴原语 rpm 的名字（T-APP-025 新增）");

        // 七个 Kind 全部双向闭合：name → kind → name 回到原值。
        const domain::AxisSpec::Kind all[] = {
            domain::AxisSpec::Kind::none,        domain::AxisSpec::Kind::uniform_time,
            domain::AxisSpec::Kind::timestamped, domain::AxisSpec::Kind::order,
            domain::AxisSpec::Kind::angle,       domain::AxisSpec::Kind::frequency,
            domain::AxisSpec::Kind::rpm,
        };
        bool round_trip = true;
        for (const domain::AxisSpec::Kind kind : all) {
            domain::AxisSpec::Kind back = domain::AxisSpec::Kind::none;
            if (!domain::axis_kind_from_name(domain::axis_kind_name(kind), &back) || back != kind) {
                round_trip = false;
            }
        }
        check(round_trip, "轴原语 七个 Kind 的 name ↔ kind 双向闭合");

        // 解析失败必须**不写** `*out`（不回退成 none）。
        domain::AxisSpec::Kind sentinel = domain::AxisSpec::Kind::angle;
        check(!domain::axis_kind_from_name("Frequency", &sentinel),
              "轴原语 大小写不同 → 解析失败（不认别名）");
        check(sentinel == domain::AxisSpec::Kind::angle, "轴原语 解析失败时不清空输出参数");
        check(!domain::axis_kind_from_name(" frequency", &sentinel), "轴原语 前导空白 → 解析失败");
        check(!domain::axis_kind_from_name("uniform-time", &sentinel),
              "轴原语 连字符写法 → 解析失败（不是 uniform_time）");
        check(!domain::axis_kind_from_name("freq", &sentinel),
              "轴原语 简写 freq → 解析失败（不是 frequency）");
        check(!domain::axis_kind_from_name("", &sentinel), "轴原语 空串 → 解析失败");

        // 工厂：设 kind 与载荷，不靠调用方手写字段。
        domain::FrequencyAxis freq_axis;
        freq_axis.f_min_hz = 0.0;
        freq_axis.f_max_hz = 12800.0;
        freq_axis.bins = 3201;
        freq_axis.resolution_hz = 4.0;
        const domain::AxisSpec made_freq = domain::AxisSpec::make_frequency(freq_axis);
        check(made_freq.kind == domain::AxisSpec::Kind::frequency,
              "轴原语 make_frequency 设对 kind");
        check(made_freq.freq.bins == 3201 && made_freq.freq.resolution_hz == 4.0,
              "轴原语 make_frequency 带上载荷");

        domain::RpmAxis rpm_axis;
        rpm_axis.rpm_min = 300.0;
        rpm_axis.rpm_max = 3000.0;
        rpm_axis.bins = 270;
        const domain::AxisSpec made_rpm = domain::AxisSpec::make_rpm(rpm_axis);
        check(made_rpm.kind == domain::AxisSpec::Kind::rpm, "轴原语 make_rpm 设对 kind");
        check(made_rpm.rpm.rpm_min == 300.0 && made_rpm.rpm.bins == 270,
              "轴原语 make_rpm 带上载荷");
    }

    // ============================== 轴合法性（M11 对新 kind 的校验，F-55 ④）
    {
        SilentFacade facade;
        ResourceLedger ledger(1ULL << 30);
        ManualClock clock;
        InMemoryResultStore store;
        TaskManager tasks(ledger, clock, store);
        ExecutionBackend backend(facade);
        dva::application::InMemoryIdSource ids;
        ResultAssembler assembler(backend, tasks, clock, ids, nullptr);

        Candidate cand;
        cand.outputs.push_back(make_output("mag", 100));
        cand.fed_counts.push_back(100);

        ValidationContext ctx;
        ctx.tid = 1;
        ctx.test_run_id = 1;
        ctx.channel_id = 0;
        ctx.input_source = "run:1/ch:0";
        ctx.ranges.push_back(make_range(100));
        ctx.op_id = "spectrum.bode";
        ctx.op_version = "m2c-0.1.0";
        ctx.engine_id = "engine.m2c";
        ctx.engine_version = "0.1.0";
        ctx.expected_output_count = 1;
        ctx.plan_elements.assign(1, 100);
        ctx.output_units.assign(1, "dB");
        ctx.engine_declared_quality = QualityLevel::kExact;

        domain::FrequencyAxis good_freq;
        good_freq.f_max_hz = 12800.0;
        good_freq.bins = 3201;
        good_freq.resolution_hz = 4.0;

        ctx.output_axes.assign(1, domain::AxisSpec::make_frequency(good_freq));
        check(assembler.validate(cand, ctx).ok, "轴合法性 合法频率轴通过");

        domain::FrequencyAxis zero_bins = good_freq;
        zero_bins.bins = 0;
        ctx.output_axes.assign(1, domain::AxisSpec::make_frequency(zero_bins));
        const ValidationOutcome no_bins = assembler.validate(cand, ctx);
        check(!no_bins.ok && no_bins.invalid.reason == "axis_kind",
              "轴合法性 bins == 0 → axis_kind（一个点都没有的谱不是谱）");

        domain::FrequencyAxis zero_df = good_freq;
        zero_df.resolution_hz = 0.0;
        ctx.output_axes.assign(1, domain::AxisSpec::make_frequency(zero_df));
        const ValidationOutcome no_df = assembler.validate(cand, ctx);
        check(!no_df.ok && no_df.invalid.reason == "axis_kind",
              "轴合法性 resolution_hz == 0 → axis_kind（横坐标不可计算）");

        domain::RpmAxis good_rpm;
        good_rpm.rpm_min = 300.0;
        good_rpm.rpm_max = 3000.0;
        good_rpm.bins = 270;
        ctx.output_axes.assign(1, domain::AxisSpec::make_rpm(good_rpm));
        check(assembler.validate(cand, ctx).ok, "轴合法性 合法转速轴通过");

        // 定转速族：min == max 是正常形态（不能用 `>` 把它判非法）
        domain::RpmAxis fixed_rpm;
        fixed_rpm.rpm_min = 1500.0;
        fixed_rpm.rpm_max = 1500.0;
        fixed_rpm.bins = 1;
        ctx.output_axes.assign(1, domain::AxisSpec::make_rpm(fixed_rpm));
        check(assembler.validate(cand, ctx).ok,
              "轴合法性 定转速（min == max, bins == 1）通过——那是正常形态");

        // 转速全 0 是旧系统"填充循环被注释"的症状，必须拒绝
        domain::RpmAxis zero_rpm;
        zero_rpm.rpm_min = 0.0;
        zero_rpm.rpm_max = 0.0;
        zero_rpm.bins = 1;
        ctx.output_axes.assign(1, domain::AxisSpec::make_rpm(zero_rpm));
        const ValidationOutcome no_rpm = assembler.validate(cand, ctx);
        check(!no_rpm.ok && no_rpm.invalid.reason == "axis_kind",
              "轴合法性 转速全 0 → axis_kind（旧系统变转速窗体正是这个症状）");
    }

    evidence.set_failures(failures);
    if (failures == 0) {
        std::printf("\nP5_SCENARIO_S5_PASSED\n");
        return 0;
    }
    std::printf("\nP5_SCENARIO_S5_FAILED: %d\n", failures);
    return 1;
}
