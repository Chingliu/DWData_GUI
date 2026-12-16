// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `PipelineRunner`（S2）的用例：**任务真的被执行**，结果可追溯。
//
// ## 这条用例的靶子
//
// S1 之前 `Scheduler` 的执行器是 `NoopRunner`，所以"提交成功"与"算出了结果"
// 之间没有任何东西。这条用例把四段串起来跑一遍：
//
//     TaskManager::create → Scheduler 派发 → PipelineRunner
//        → 取样本/区间 → M10（假引擎）→ M11 组装 → store
//
// 判据落在**结果的可追溯字段**上（`test_run_id` / `channel_id` / `input_ranges`），
// 不是"任务变成 Succeeded"——后者在"算了个空"的实现上也是绿的。
//
// ## 为什么用假引擎
//
// 真 `engine.m2c` 会把用例绑到插件与 109 MB 样本上；而这里要验的是
// "上下文怎么拼、结果怎么落"，与算子算法无关。真引擎的端到端在
// `p5.scenario_s2` 与 `p9.production_assembly`。
//
// ## 变异
//
//   * 让 `TaskManager::snapshot()` 不填 `input_refs` → "结果带 run/channel" 变红
//     （runner 会报 `no_input`）；
//   * 把 `ctx.channel_id` 写成 0 而请求是通道 1 → "通道号与请求一致" 变红；
//   * 把 `ctx.ranges` 清空 → "区间被记录" 变红。

#include "pipeline_runner.h"

#include "adapters/op_catalog.h"

#include "dva/application/AnalysisService.h"
#include "dva/application/ExecutionBackend.h"
#include "dva/application/InMemoryIdSource.h"
#include "dva/application/ResultAssembler.h"
#include "dva/application/RunRepository.h"
#include "dva/application/Scheduler.h"
#include "dva/application/TaskManager.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/EngineFacade.h"
#include "dva/application/ports/ResultStore.h"
#include "dva/domain/Channel.h"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace dva;
using namespace dva::application;

namespace {

int failures = 0;

void check(bool ok, const char *what)
{
    if (!ok) {
        std::printf("[FAIL] %s\n", what);
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

/// 假引擎：按请求的容量返回等长数组，值恒 1.0。
class FixedLease final : public IEngineLease
{
public:
    EngineReply invoke(const OperatorId &, const ParameterSet &,
                       const std::vector<std::vector<double>> &inputs,
                       const std::vector<std::uint64_t> &output_elements) override
    {
        EngineReply r;
        r.status = kEngineStatusOk; // 忘了它 → 后端一律按 internal_error 拒（状态码 6）
        const std::uint64_t fallback = inputs.empty() ? 1 : inputs[0].size();
        for (const std::uint64_t cap : output_elements) {
            const std::uint64_t n = cap > 0 ? cap : fallback;
            r.outputs.emplace_back(n, 1.0);
            r.written.push_back(n);
        }
        return r;
    }
    bool held() const noexcept override { return true; }
};

class FixedFacade final : public IEngineFacade
{
public:
    std::unique_ptr<IEngineLease> acquire(const std::string &, std::string *) override
    {
        return std::unique_ptr<IEngineLease>(new FixedLease());
    }
    bool available(const std::string &, std::string *) const override { return true; }
};

/// 一个通道 1000 点、采样率 25600 的数据集。
ParsedRun make_run(TestRunId id, ChannelId channel, std::uint64_t samples)
{
    ParsedRun run;
    run.run_id = id;
    domain::TestRun meta;
    meta.id = "synthetic";
    domain::Channel ch;
    ch.id = channel;
    ch.native_index = channel;
    ch.name = "CH" + std::to_string(channel);
    ch.unit = "g";
    ch.sample_count = samples;
    ch.kind = domain::ChannelKind::sync;
    ch.axis.uniform.sample_rate_hz = 25600.0;
    meta.channels.push_back(std::move(ch));
    run.run = std::move(meta);
    std::vector<double> data(samples);
    for (std::uint64_t i = 0; i < samples; ++i) {
        data[i] = static_cast<double>(i % 100) * 0.01;
    }
    run.samples[channel] = std::move(data);
    ChannelStats stats;
    stats.sample_count = samples;
    stats.valid = true;
    run.stats[channel] = stats;
    run.identity.key.canonical_path = "synthetic.dxd";
    run.identity.key.size = samples * sizeof(double);
    return run;
}

std::string read_file(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return {};
    }
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

template <typename Pred>
bool wait_until(Pred pred, int timeout_ms)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    app::OpCatalogAdapter catalog;
    const std::string catalog_text = read_file("ops/catalog.json");
    std::string catalog_err;
    if (catalog_text.empty() || !catalog.load(catalog_text, &catalog_err)) {
        std::printf("[SKIP] 读不到 ops/catalog.json（工作目录应为仓库根）：%s\n",
                    catalog_err.c_str());
        return 2;
    }
    check(true, "算子目录已加载");

    const std::string op_id = "spectrum.envelope";
    const auto entry = catalog.find(op_id);
    check(entry.has_value(), "目录里有 spectrum.envelope");
    if (!entry.has_value()) {
        return 1;
    }
    const std::uint32_t out_count = static_cast<std::uint32_t>(entry->outputs.size());
    check(out_count >= 2, "spectrum.envelope 至少 2 路输出");

    InMemoryRunRepository repo;
    const TestRunId run_id = repo.add(make_run(1, 1, 1000));
    check(run_id != 0, "数据集已入仓库（通道号故意用 1，避免与默认 0 混淆）");

    ResourceLedger ledger(1ULL << 30);
    SteadyClock clock;
    InMemoryResultStore store;
    TaskManager tasks(ledger, clock, store);
    FixedFacade facade;
    ExecutionBackend backend(facade, &clock, nullptr, nullptr);
    dva::application::InMemoryIdSource ids;
    ResultAssembler assembler(backend, tasks, clock, ids, nullptr);

    app::PipelineRunner::Deps deps;
    deps.catalog = &catalog;
    deps.runs = &repo;
    deps.assembler = &assembler;
    deps.engine = nullptr; // 不给 plan：走"按输入点数兜底 + 留痕"的分支
    deps.store = &store;
    deps.clock = &clock;
    deps.caps = nullptr;
    app::PipelineRunner runner(deps);

    Scheduler scheduler(tasks, clock, runner, nullptr);
    scheduler.start();

    AnalysisRequest req;
    req.request_id = 1;
    req.operator_id = op_id;
    InputRef in;
    in.run = run_id;
    in.channel = 1;
    in.start = 100;
    in.count = 500;
    req.inputs.push_back(in);
    req.parameters["requested_n"] = domain::ParamValue::make_f64(500.0);

    const TaskId tid = tasks.create(req, TaskClass::kBatch, std::nullopt, 0, false);
    check(tid != 0, "任务已创建");
    if (tid == 0) {
        return 1;
    }
    const Scheduler::EnqueueResult er = scheduler.enqueue(tid, TaskClass::kBatch);
    check(er.ok, "任务已入队");

    const bool done = wait_until(
            [&]() {
                const TaskState st = tasks.state_of(tid);
                return st == TaskState::kSucceeded || st == TaskState::kFailed
                        || st == TaskState::kCancelled || st == TaskState::kTimedOut;
            },
            10000);
    check(done, "任务在 10 s 内到达终态");

    const TaskState final_state = tasks.state_of(tid);
    if (final_state != TaskState::kSucceeded) {
        const std::optional<TaskView> v = tasks.view(tid);
        std::printf("[info] 终态=%s 原因=%s\n", application::to_string(final_state),
                    v.has_value() ? v->error_code.c_str() : "(no view)");
    }
    check(final_state == TaskState::kSucceeded, "任务终态是 Succeeded（执行器真的跑了）");

    const std::optional<TaskView> view = tasks.view(tid);
    check(view.has_value() && view->result_id.has_value(), "任务带出了 result_id");
    if (view.has_value() && view->result_id.has_value()) {
        AnalysisResult result;
        check(store.query(*view->result_id, &result), "结果能从 store 取回");
        // ---- 可追溯性：这三条是 S2 的全部意义 ----
        check(result.test_run_id == run_id, "结果记下了 test_run_id");
        check(result.channel_id == 1, "结果记下了请求的通道号（不是默认 0）");
        check(!result.input_ranges.empty() && result.input_ranges.front().start == 100
                      && result.input_ranges.front().analysed_count == 500,
              "结果记下了请求的区间（start=100, analysed=500）");
        check(result.op_id == op_id, "结果记下了算子 id");
        check(!result.engine_id.empty(), "结果记下了引擎 id");
        check(result.outputs.size() == out_count, "输出路数与目录一致");
        // P0：生产链上这三类元数据以前全丢，测试里直接给 AnalysisResult 赋值
        // 盖不住。这里走完整 PipelineRunner → ResultAssembler → store。
        const auto p = result.parameters.find("requested_n");
        check(p != result.parameters.end() && p->second.kind == domain::ParamValue::Kind::f64
                      && p->second.scalar == 500.0,
              "结果记下了请求参数（不是空的 {}）");
        check(result.started_unix_ms > 0 && result.finished_unix_ms >= result.started_unix_ms,
              "结果记下了开始/完成墙上时间");
        check(!result.outputs.empty() && !result.outputs.front().semantic_id.empty(),
              "输出带目录语义名（特征点配对要用）");
    }

    scheduler.stop();
    scheduler.stop();

    if (failures == 0) {
        std::printf("\nP9_PIPELINE_RUNNER_PASSED\n");
        return 0;
    }
    std::printf("\nP9_PIPELINE_RUNNER_FAILED: %d\n", failures);
    return 1;
}
