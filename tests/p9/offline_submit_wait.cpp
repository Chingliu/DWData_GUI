// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 离线路径"提交后等终态"（S3）——**队列不再只进不出**。
//
// ## 这条用例的靶子
//
// 改造前：`OfflineWorkflow::run()` 在 `submit()` 之后**自己**执行任务。而
// `submit()` 内部已经 `scheduler.enqueue(tid)`，那条队列记录永远没人取走：
//
//   * 交互队列 32 个槽位，第 33 次提交就被 `queue_full` 拒（实测，见
//     `docs/status/INGEST-S1-S2-REPORT.md` 的记录）；
//   * 一旦派发线程打开，同一个任务还会被**执行两次**。
//
// 改造后：本用例连续跑 40 次"提交 → 等终态 → 取结果"，判据是三条：
//   ① 40 次全部成功（没有一次 `queue_full`）；
//   ② 引擎被调用 **恰好 40 次**（不多不少——多一次就是双重执行，少一次就是没执行）；
//   ③ 每次结束后队列是空的（槽位当场释放）。
//
// ## DVA_MUTATION
//
//   * 把离线改回"提交后自己 start + assemble"→ ① 在第 33 次变红；
//   * 让 `wait_terminal` 直接返回 false（不等）→ ①② 同时变红；
//   * 把派发线程停掉（不 `scheduler.start()`）→ ② 变红（引擎一次都没被调）。

#include "pipeline_runner.h"

#include "adapters/op_catalog.h"

#include "dva/application/AnalysisService.h"
#include "dva/application/BackendGate.h"
#include "dva/application/ExecutionBackend.h"
#include "dva/application/InMemoryIdSource.h"
#include "dva/application/Resource.h"
#include "dva/application/ResultAssembler.h"
#include "dva/application/RunRepository.h"
#include "dva/application/Scheduler.h"
#include "dva/application/SerialEngineFacade.h"
#include "dva/application/TaskManager.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/EngineFacade.h"
#include "dva/application/ports/ResultStore.h"
#include "dva/domain/Channel.h"

#include <atomic>
#include <cstdio>
#include <fstream>
#include <memory>
#include <string>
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

/// 数调用次数的假引擎：每次 `invoke` 记一笔，返回等长数组。
class CountingLease final : public IEngineLease
{
public:
    explicit CountingLease(std::atomic<int> *calls) : calls_(calls) { }

    EngineReply invoke(const OperatorId &, const ParameterSet &,
                       const std::vector<std::vector<double>> &inputs,
                       const std::vector<std::uint64_t> &output_elements) override
    {
        calls_->fetch_add(1);
        EngineReply r;
        r.status = kEngineStatusOk;
        const std::uint64_t fallback = inputs.empty() ? 1 : inputs[0].size();
        for (const std::uint64_t cap : output_elements) {
            const std::uint64_t n = cap > 0 ? cap : fallback;
            r.outputs.emplace_back(n, 1.0);
            r.written.push_back(n);
        }
        return r;
    }

    bool held() const noexcept override { return true; }

private:
    std::atomic<int> *calls_ = nullptr;
};

class CountingFacade final : public IEngineFacade
{
public:
    std::atomic<int> calls{ 0 };

    std::unique_ptr<IEngineLease> acquire(const std::string &, std::string *) override
    {
        return std::unique_ptr<IEngineLease>(new CountingLease(&calls));
    }
    bool available(const std::string &, std::string *) const override { return true; }
};

ParsedRun make_run(TestRunId id, ChannelId channel, std::uint64_t samples)
{
    ParsedRun run;
    run.run_id = id;
    domain::TestRun meta;
    meta.id = "synthetic";
    domain::Channel ch;
    ch.id = channel;
    ch.native_index = channel;
    ch.name = "CH";
    ch.unit = "g";
    ch.sample_count = samples;
    ch.kind = domain::ChannelKind::sync;
    ch.axis.uniform.sample_rate_hz = 25600.0;
    meta.channels.push_back(std::move(ch));
    run.run = std::move(meta);
    std::vector<double> data(samples, 1.0);
    run.samples[channel] = std::move(data);
    ChannelStats st;
    st.sample_count = samples;
    st.valid = true;
    run.stats[channel] = st;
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

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    app::OpCatalogAdapter catalog;
    const std::string text = read_file("ops/catalog.json");
    std::string err;
    if (text.empty() || !catalog.load(text, &err)) {
        std::printf("[SKIP] 读不到 ops/catalog.json（工作目录应为仓库根）：%s\n", err.c_str());
        return 2;
    }
    catalog.set_backend_probe([](const std::string &, app::EngineScope) { return true; });
    catalog.set_engine_available([](const std::string &) { return true; });

    InMemoryRunRepository repo;
    const TestRunId rid = repo.add(make_run(1, 0, 4096));
    check(rid != 0, "数据集已入仓库");

    ResourceLedger ledger(1ULL << 30);
    SteadyClock clock;
    InMemoryResultStore store;
    TaskManager tasks(ledger, clock, store);

    CountingFacade facade;
    SerialEngineFacade serial(facade);
    BackendGate gate([](const std::string &) { return false; });
    ExecutionBackend backend(serial, &clock, nullptr, nullptr, &gate);
    dva::application::InMemoryIdSource ids;
    ResultAssembler assembler(backend, tasks, clock, ids, nullptr);

    app::PipelineRunner::Deps deps;
    deps.catalog = &catalog;
    deps.runs = &repo;
    deps.assembler = &assembler;
    deps.engine = &serial;
    deps.store = &store;
    deps.clock = &clock;
    app::PipelineRunner runner(deps);

    Scheduler scheduler(tasks, clock, runner, nullptr);
    AnalysisService analysis(repo, catalog, tasks, scheduler, ledger, clock, nullptr, &gate);
    scheduler.start();

    // 40 > 交互队列容量 32：改造前第 33 次必然 `queue_full`。
    constexpr int kRounds = 40;
    int ok_rounds = 0;
    int result_missing = 0;
    std::string first_error;

    for (int i = 0; i < kRounds; ++i) {
        // 每轮等待上限 5 s：正常路径一轮几十毫秒，而"派发线程没起"这类故障
        // 必须**几秒内变红**。给 30 s 的话，40 轮挂成 20 分钟，CI 只会看到超时。
        AnalysisRequest req;
        InputRef ref;
        ref.run = rid;
        ref.channel = 0;
        ref.start = 0;
        ref.count = 512;
        req.inputs.push_back(ref);
        req.operator_id = "spectrum.envelope";

        const SubmitOutcome sub = analysis.submit(req, TaskClass::kInteractive);
        if (!sub.ok) {
            if (first_error.empty()) {
                first_error = sub.error.code + " / " + sub.error.message_zh;
            }
            break;
        }
        TaskView view;
        if (!tasks.wait_terminal(sub.task.tid, 5000, &view)) {
            if (first_error.empty()) {
                first_error = "wait_terminal 超时（派发线程没起？）";
            }
            break;
        }
        if (view.state != TaskState::kSucceeded) {
            if (first_error.empty()) {
                first_error =
                        "终态 " + std::string(to_string(view.state)) + " / " + view.error_code;
            }
            break;
        }
        if (!view.result_id.has_value() || !store.acquire(*view.result_id)) {
            ++result_missing;
            break;
        }
        ++ok_rounds;
    }

    if (!first_error.empty()) {
        std::printf("[info] 首次失败原因：%s\n", first_error.c_str());
    }
    check(ok_rounds == kRounds, "连续 40 次「提交 → 等终态 → 取结果」全部成功（无 queue_full）");
    check(result_missing == 0, "每轮都能从 store 取回结果");
    check(facade.calls.load() == kRounds, "引擎被调用恰好 40 次（多一次=双重执行，少一次=没执行）");
    check(gate.in_flight("spectrum.envelope") == 0, "在途计数归零（enter/leave 成对）");

    scheduler.stop();

    if (failures != 0) {
        std::printf("\n%d 处失败\n", failures);
        return 1;
    }
    std::printf("\n全部通过\n");
    return 0;
}
