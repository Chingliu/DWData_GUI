// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// T-APP-043：矩阵输出的二维形状必须由宿主装配层回填。
//
// ## 缺陷（2026-11-12 实测，离线分析窗口 EMD/EEMD/VMD 全部"数据长度不一致，无法绘制"）
//
// 引擎按目录契约把矩阵输出拆成"扁平数据 + <name>_rows/<name>_cols 标量"三槽；
// `ExecutionBackend` 却把每路 `dims` 写成一维 `{written}`（它自认"多维形状由
// M11 对账"，而对账从未实现）。下游 `PlotSpecBuilder::expand:"rows"` 依赖二维
// dims，于是 k×n 的扁平矩阵被当 1 条序列，横轴长度不符 → 每个面板空 → 占位文字。
//
// ## 为什么用真插件、真目录、真全链
//
// p9 既有窗口/探针测试都**手工伪造**二维 dims（plot_probe main.cpp:633），生产
// 装配路径（ExecutionBackend → ResultAssembler → store）零覆盖——这正是缺陷
// 存活至今的原因。本用例因此只信生产同构链：真 `ops/catalog.json` +
// 真 `dva_engine_m2c.dll` + 真调度，断言落在 store 取回的 `AnalysisResult` 上。
//
// 修复前：imf/freq/mag 的 dims 是一维 → 用例红；修复后：二维且与 rows/cols
// 标量、载荷长度三者自洽 → 绿。向量输出（t）保持一维，防止回填过度。

#include "adapters/engine_facade.h"
#include "adapters/op_catalog.h"
#include "pipeline_runner.h"
#include "plugin_paths.h"

#include "dva/application/ExecutionBackend.h"
#include "dva/application/InMemoryIdSource.h"
#include "dva/application/ResultAssembler.h"
#include "dva/application/RunRepository.h"
#include "dva/application/SerialEngineFacade.h"
#include "dva/application/Scheduler.h"
#include "dva/application/TaskManager.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/ResultStore.h"
#include "dva/bridge/PluginHost.h"
#include "dva/domain/Channel.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace dva;
using namespace dva::application;

namespace {

int failures = 0;

void check(bool ok, const char *what, const std::string &detail = {})
{
    if (!ok) {
        ++failures;
        std::printf("[FAIL] %s%s%s\n", what, detail.empty() ? "" : " — ", detail.c_str());
        return;
    }
    std::printf("[PASS] %s\n", what);
}

std::string read_file(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return {};
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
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

/// 合成通道：fs=25600、2048 点、100/400/1200 Hz 三正弦叠加——EMD 可稳定分出多层。
ParsedRun make_run(TestRunId id, ChannelId channel)
{
    constexpr std::uint64_t kN = 2048;
    constexpr double kFs = 25600.0;
    ParsedRun run;
    run.run_id = id;
    domain::TestRun meta;
    meta.id = "synthetic-emd";
    domain::Channel ch;
    ch.id = channel;
    ch.native_index = channel;
    ch.name = "CH-emd";
    ch.unit = "g";
    ch.sample_count = kN;
    ch.kind = domain::ChannelKind::sync;
    ch.axis.uniform.sample_rate_hz = kFs;
    meta.channels.push_back(std::move(ch));
    run.run = std::move(meta);
    std::vector<double> data(kN);
    for (std::uint64_t i = 0; i < kN; ++i) {
        const double t = static_cast<double>(i) / kFs;
        const double w = 2.0 * 3.14159265358979323846;
        data[static_cast<std::size_t>(i)] = std::sin(w * 100.0 * t) + 0.5 * std::sin(w * 400.0 * t)
                + 0.25 * std::sin(w * 1200.0 * t);
    }
    run.samples[channel] = std::move(data);
    ChannelStats stats;
    stats.sample_count = kN;
    stats.valid = true;
    run.stats[channel] = stats;
    run.identity.key.canonical_path = "synthetic-emd.dxd";
    run.identity.key.size = kN * sizeof(double);
    return run;
}

/// 目录输出下标（decomp.emd.all 的 catalog 顺序 == 引擎 ABI 顺序，见 catalog.json）。
constexpr std::size_t kOutT = 0;
constexpr std::size_t kOutImf = 1;
constexpr std::size_t kOutImfRows = 2;
constexpr std::size_t kOutImfCols = 3;
constexpr std::size_t kOutFreq = 4;
constexpr std::size_t kOutFreqRows = 5;
constexpr std::size_t kOutFreqCols = 6;
constexpr std::size_t kOutMag = 7;
constexpr std::size_t kOutMagRows = 8;
constexpr std::size_t kOutMagCols = 9;

bool scalar_at(const AnalysisResult &r, std::size_t idx, double *v)
{
    if (idx >= r.outputs.size() || r.outputs[idx].data.size() != 1) {
        return false;
    }
    *v = r.outputs[idx].data[0];
    return true;
}

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    // ---------------------------------------------------------------- 1) 目录 + 插件
    const std::string catalog_text = read_file("ops/catalog.json");
    if (catalog_text.empty()) {
        std::printf("p9.decomp_matrix_dims: SKIP — 读不到 ops/catalog.json（CWD 应为 dva/）\n");
        return 2;
    }
    app::OpCatalogAdapter catalog;
    std::string err;
    if (!catalog.load(catalog_text, &err)) {
        std::printf("p9.decomp_matrix_dims: SKIP — 目录解析失败：%s\n", err.c_str());
        return 2;
    }
    const auto entry = catalog.find("decomp.emd.all");
    check(entry.has_value(), "目录里有 decomp.emd.all");
    if (!entry.has_value()) {
        return 1;
    }

    const std::string lib = dva_test::engine_plugin();
    if (lib.empty()) {
        std::printf("p9.decomp_matrix_dims: SKIP — 找不到 dva_engine_m2c 插件\n");
        return 2;
    }
    const dva::bridge::manifest_result parsed =
            dva::bridge::load_manifest("plugins/engine.m2c/engine.m2c.manifest.json");
    if (!parsed.ok) {
        std::printf("p9.decomp_matrix_dims: SKIP — manifest 解析失败：%s\n",
                    parsed.message.c_str());
        return 2;
    }
    dva::bridge::manifest decl = parsed.value;
    decl.library_path = lib;
    dva::bridge::plugin_host host;
    const dva::bridge::load_result loaded = host.load(decl);
    if (!loaded.ok) {
        std::printf("p9.decomp_matrix_dims: SKIP — 插件加载失败：%s\n", loaded.error.c_str());
        return 2;
    }

    app::EngineFacadeAdapter facade(host, catalog);
    check(facade.available("org.dva.engine.m2c", &err), "m2c 引擎 available", err);
    SerialEngineFacade serial(facade);

    // ---------------------------------------------------------------- 2) 生产同构装配
    InMemoryRunRepository repo;
    const TestRunId run_id = repo.add(make_run(1, 1));
    check(run_id != 0, "合成数据集已入仓库");

    ResourceLedger ledger(1ULL << 30);
    SteadyClock clock;
    InMemoryResultStore store;
    TaskManager tasks(ledger, clock, store);
    ExecutionBackend backend(serial, &clock, nullptr, nullptr);
    InMemoryIdSource ids;
    ResultAssembler assembler(backend, tasks, clock, ids, nullptr);

    app::PipelineRunner::Deps deps;
    deps.catalog = &catalog;
    deps.runs = &repo;
    deps.assembler = &assembler;
    deps.engine = &serial; // 生产同构：engine.plan 参与容量规划
    deps.store = &store;
    deps.clock = &clock;
    deps.caps = nullptr;
    app::PipelineRunner runner(deps);

    Scheduler scheduler(tasks, clock, runner, nullptr);
    scheduler.start();

    // ---------------------------------------------------------------- 3) 提交 decomp.emd.all
    constexpr double kN = 2048.0;
    AnalysisRequest req;
    req.request_id = 1;
    req.operator_id = "decomp.emd.all";
    // 生产里由 EngineRouter 回退链解析后填（无配置时回退 m2c）；测试直接写实值。
    req.engine_id = "org.dva.engine.m2c";
    InputRef in;
    in.run = run_id;
    in.channel = 1;
    in.start = 0;
    in.count = 2048;
    req.inputs.push_back(in);
    req.parameters.emplace("fs", domain::ParamValue::make_f64(25600.0));
    req.parameters.emplace("n", domain::ParamValue::make_f64(kN));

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
            30000);
    check(done, "任务在 30 s 内到达终态");

    const TaskState final_state = tasks.state_of(tid);
    if (final_state != TaskState::kSucceeded) {
        const std::optional<TaskView> v = tasks.view(tid);
        std::printf("[info] 终态=%s 原因=%s\n", application::to_string(final_state),
                    v.has_value() ? v->error_code.c_str() : "(no view)");
    }
    check(final_state == TaskState::kSucceeded, "decomp.emd.all 在真插件上算成功");
    if (final_state != TaskState::kSucceeded) {
        scheduler.stop();
        std::printf("\np9.decomp_matrix_dims: FAILED: %d\n", failures);
        return 1;
    }

    const std::optional<TaskView> view = tasks.view(tid);
    AnalysisResult result;
    check(view.has_value() && view->result_id.has_value() && store.query(*view->result_id, &result),
          "结果能从 store 取回");
    if (result.outputs.empty()) {
        scheduler.stop();
        return 1;
    }
    check(result.outputs.size() == 11, "11 路输出", std::to_string(result.outputs.size()));

    // ---------------------------------------------------------------- 4) 二维形状契约
    // 靶心：装配层必须用引擎的 rows/cols 标量把矩阵输出的 dims 回填成二维。
    double imf_rows = 0.0;
    double imf_cols = 0.0;
    double freq_rows = 0.0;
    double freq_cols = 0.0;
    double mag_rows = 0.0;
    double mag_cols = 0.0;
    check(scalar_at(result, kOutImfRows, &imf_rows), "imf_rows 标量在位");
    check(scalar_at(result, kOutImfCols, &imf_cols), "imf_cols 标量在位");
    check(scalar_at(result, kOutFreqRows, &freq_rows), "freq_rows 标量在位");
    check(scalar_at(result, kOutFreqCols, &freq_cols), "freq_cols 标量在位");
    check(scalar_at(result, kOutMagRows, &mag_rows), "mag_rows 标量在位");
    check(scalar_at(result, kOutMagCols, &mag_cols), "mag_cols 标量在位");

    const OutputDesc &t = result.outputs[kOutT];
    const OutputDesc &imf = result.outputs[kOutImf];
    const OutputDesc &freq = result.outputs[kOutFreq];
    const OutputDesc &mag = result.outputs[kOutMag];

    check(imf.dims.size() == 2, "imf dims 是二维（expand:rows 的前提）",
          "dims.size()=" + std::to_string(imf.dims.size()));
    check(freq.dims.size() == 2, "freq dims 是二维",
          "dims.size()=" + std::to_string(freq.dims.size()));
    check(mag.dims.size() == 2, "mag dims 是二维",
          "dims.size()=" + std::to_string(mag.dims.size()));
    check(t.dims.size() == 1 && t.dims[0] == 2048, "t 保持一维 {n}（回填不越界）",
          "dims.size()=" + std::to_string(t.dims.size()));

    check(imf.dims.size() == 2 && imf.dims[0] == static_cast<std::uint64_t>(imf_rows)
                  && imf.dims[1] == static_cast<std::uint64_t>(imf_cols),
          "imf dims == {imf_rows, imf_cols}（与引擎标量一致）",
          "dims=" + std::to_string(imf.dims.size() >= 2 ? imf.dims[0] : 0) + "x"
                  + std::to_string(imf.dims.size() >= 2 ? imf.dims[1] : 0)
                  + " 标量=" + std::to_string(imf_rows) + "x" + std::to_string(imf_cols));
    check(freq.dims.size() == 2 && freq.dims[0] == static_cast<std::uint64_t>(freq_rows)
                  && freq.dims[1] == static_cast<std::uint64_t>(freq_cols),
          "freq dims == {freq_rows, freq_cols}",
          "标量=" + std::to_string(freq_rows) + "x" + std::to_string(freq_cols));
    check(mag.dims.size() == 2 && mag.dims[0] == static_cast<std::uint64_t>(mag_rows)
                  && mag.dims[1] == static_cast<std::uint64_t>(mag_cols),
          "mag dims == {mag_rows, mag_cols}",
          "标量=" + std::to_string(mag_rows) + "x" + std::to_string(mag_cols));

    const std::uint64_t imf_product = imf.dims.size() == 2 ? imf.dims[0] * imf.dims[1] : 0;
    const std::uint64_t mag_product = mag.dims.size() == 2 ? mag.dims[0] * mag.dims[1] : 0;
    check(imf_product == imf.data.size(), "imf 乘积 == 载荷长度（count_dims 变成真校验）",
          "乘积=" + std::to_string(imf_product) + " 载荷=" + std::to_string(imf.data.size()));
    check(mag_product == mag.data.size(), "mag 乘积 == 载荷长度",
          "乘积=" + std::to_string(mag_product) + " 载荷=" + std::to_string(mag.data.size()));

    // 分解结果本身的形状事实：层数 ≥1、列数 == n、频域列数 == n/2+1。
    check(imf_rows >= 1.0 && imf_rows <= 10.0, "IMF 层数在 1..10（MaxNumIMF 口径）",
          std::to_string(imf_rows));
    check(imf_cols == kN, "imf 列数 == n", std::to_string(imf_cols));
    check(freq_rows == 1.0 && freq_cols == kN / 2.0 + 1.0, "freq 是 1×(n/2+1)（X_FS 口径）",
          std::to_string(freq_rows) + "x" + std::to_string(freq_cols));
    check(mag_rows == imf_rows && mag_cols == freq_cols,
          "mag 与 imf 行数一致、与 freq 列数一致（Y_FS 口径）");

    scheduler.stop();

    if (failures == 0) {
        std::printf("\np9.decomp_matrix_dims: PASS\n");
        return 0;
    }
    std::printf("\np9.decomp_matrix_dims: FAILED: %d\n", failures);
    return 1;
}
