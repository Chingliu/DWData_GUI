// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `IOfflineWorkflow` 三个展示形态方法（T-UI-022）的契约用例：
//
//     attach_parsed_run（合成正弦，**不需要 .dxd 样本**）
//       → run_feature_analysis：四输出齐全、区间切片、5 万点截断、l 守卫
//       → run_spectrum：freq/mag_db、单边谱
//       → source_series：min/max 包络保真、秒轴换算、错误路径
//
// 真引擎（engine.m2c 插件，进程内）：插件不在时 SKIP（not_run，不是 pass）。
// 可见特征清单（FileInfo::visible_features）依赖 `load_file` 的真实解析路径，
// 由对话框级用例（analysis_compare_window）以脚本化 FileInfo 覆盖，此处不重复。

#include "offline_workflow.h"

#include "adapters/engine_facade.h"
#include "adapters/op_catalog.h"
#include "plugin_paths.h"
#include "pipeline_runner.h"

#include "dva/application/AnalysisService.h"
#include "dva/application/BackendGate.h"
#include "dva/application/ExecutionBackend.h"
#include "dva/application/Ingestion.h"
#include "dva/application/InMemoryIdSource.h"
#include "dva/application/ResultAssembler.h"
#include "dva/application/RunRepository.h"
#include "dva/application/Scheduler.h"
#include "dva/application/SerialEngineFacade.h"
#include "dva/application/TaskManager.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/ResultStore.h"
#include "dva/bridge/PluginHost.h"
#include "dva/domain/Axis.h"
#include "dva/domain/Channel.h"

#include <QApplication>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

using namespace dva;
using namespace dva::application;

namespace {

int g_failures = 0;

void check(bool ok, const char *what, const std::string &detail = std::string())
{
    if (!ok) {
        std::printf("[FAIL] %s%s%s\n", what, detail.empty() ? "" : " —— ", detail.c_str());
        ++g_failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

/// 合成通道：60 000 点 @ fs=1000（60 s），正弦 + 两个已知尖峰（包络保真的锚点）。
/// 点数超过 5 万，正好让"截断"这条判据可见。
application::ParsedRun make_synthetic_run()
{
    application::ParsedRun run;
    run.run.id = "synthetic";
    domain::Channel ch;
    ch.id = 0;
    ch.name = "CH0";
    ch.unit = "g";
    ch.sample_count = 60000;
    domain::UniformTimeAxis axis;
    axis.sample_rate_hz = 1000.0;
    axis.t0_s = 0.0;
    ch.axis = domain::AxisSpec::make_uniform_time(axis);
    run.run.channels.push_back(ch);

    std::vector<double> &s = run.samples[0];
    s.reserve(60000);
    for (int i = 0; i < 60000; ++i) {
        double v = std::sin(static_cast<double>(i) / 50.0);
        if (i == 7000) {
            v = 5.0; // 全局最大
        }
        if (i == 30000) {
            v = -5.0; // 全局最小
        }
        s.push_back(v);
    }
    application::ChannelStats st;
    st.sample_count = 60000;
    st.valid = true;
    run.stats[0] = st;
    return run;
}

std::string read_file(const char *path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return {};
    }
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

} // namespace

int main(int argc, char **argv)
{
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
    QApplication app(argc, argv);
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    // ---- 真引擎（engine.m2c 进程内插件）。不在 → SKIP，不是 pass。----
    // 插件位置由 CMake 注入（DVA-BTL-001 B）：见 `gui_ingest.cpp` 的同名注释。
    const std::string engine_plugin = dva_test::engine_plugin();
    if (engine_plugin.empty()) {
        std::printf("p9.workflow_series: SKIP — engine.m2c 插件不在（先构建 Release）\n");
        return 2;
    }
    dva::bridge::plugin_host host;
    {
        const dva::bridge::manifest_result m =
                dva::bridge::load_manifest("plugins/engine.m2c/engine.m2c.manifest.json");
        if (!m.ok) {
            std::printf("p9.workflow_series: SKIP — engine.m2c manifest 读不到\n");
            return 2;
        }
        dva::bridge::manifest decl = m.value;
        decl.library_path = engine_plugin;
        host.load(decl);
    }

    dva::app::OpCatalogAdapter catalog;
    std::string err;
    const std::string catalog_text = read_file("ops/catalog.json");
    if (catalog_text.empty() || !catalog.load(catalog_text, &err)) {
        std::printf("p9.workflow_series: FAIL — 目录加载失败（工作目录应为仓库根）：%s\n",
                    err.c_str());
        return 1;
    }
    dva::app::EngineFacadeAdapter facade(host, catalog);
    catalog.set_engine_available(
            [&facade](const std::string &id) { return facade.available(id, nullptr); });

    dva::application::ResourceLedger ledger(1ULL << 31);
    dva::application::SteadyClock clock;
    dva::application::InMemoryResultStore store;
    dva::application::TaskManager tasks(ledger, clock, store);
    dva::application::InMemoryRunRepository repo;
    dva::application::InMemoryIdSource ids;

    // 引擎串行化 + 容量门：与生产装配同一套（目录里 thread_safe=false）。
    dva::application::SerialEngineFacade serial_facade(facade);
    dva::application::BackendGate gate([&catalog](const std::string &op_id) {
        const dva::app::OpMeta *m = catalog.meta(op_id);
        return m != nullptr && m->caps.thread_safe;
    });
    dva::application::ExecutionBackend backend(serial_facade, &clock, nullptr, nullptr, &gate);
    dva::application::ResultAssembler assembler(backend, tasks, clock, ids, nullptr);

    dva::app::PipelineRunner::Deps runner_deps;
    runner_deps.catalog = &catalog;
    runner_deps.runs = &repo;
    runner_deps.assembler = &assembler;
    runner_deps.engine = &serial_facade;
    runner_deps.store = &store;
    runner_deps.clock = &clock;
    dva::app::PipelineRunner runner(runner_deps);

    dva::application::Scheduler scheduler(tasks, clock, runner, nullptr);
    scheduler.start();
    dva::application::AnalysisService analysis(repo, catalog, tasks, scheduler, ledger, clock,
                                               nullptr, &gate);

    dva::app::OfflineServices svc;
    svc.catalog = &catalog;
    svc.analysis = &analysis;
    svc.tasks = &tasks;
    svc.repo = &repo;
    svc.store = &store;
    svc.clock = &clock;
    // router 为空 → 回退 m2c 固定 id（offline_flow 同款），本用例不测路由。
    dva::app::OfflineWorkflow workflow(svc);

    // ---- 载入合成数据（不走 io 插件）----
    check(workflow.attach_parsed_run(make_synthetic_run()), "合成数据集已绑定");
    check(workflow.has_file(), "has_file() 为真");

    // ---- run_feature_analysis：全区间 ----
    {
        const dva::ui::shell::FeatureAnalysisSeries fa =
                workflow.run_feature_analysis(0, 100.0, 1, 0.0, 100.0);
        check(fa.ok, "feature.analysis 全区间成功", fa.error.toStdString());
        if (fa.ok) {
            check(fa.n == 50000, "5 万点截断生效（60000 → 50000）", std::to_string(fa.n));
            check(std::fabs(fa.l_used - 100.0) < 1e-9, "l 未触发守卫时原样使用",
                  std::to_string(fa.l_used));
            check(!fa.time_series.empty() && fa.time_series.size() == fa.feature.size(),
                  "time_series/feature 等长非空", std::to_string(fa.feature.size()));
            check(!fa.time_trends.empty() && fa.time_trends.size() == fa.feature_trends.size(),
                  "time_trends/feature_trends 等长非空", std::to_string(fa.feature_trends.size()));
        }
    }

    // ---- 区间切片 ----
    {
        const dva::ui::shell::FeatureAnalysisSeries half =
                workflow.run_feature_analysis(0, 100.0, 1, 0.0, 50.0);
        check(half.ok && half.n == 30000, "区间 0–50% → 30000 点",
              half.ok ? std::to_string(half.n) : half.error.toStdString());
    }

    // ---- l 守卫：l=5000、n=50000 → l*20 ≥ n → l = n/20 = 2500 ----
    {
        const dva::ui::shell::FeatureAnalysisSeries guarded =
                workflow.run_feature_analysis(0, 5000.0, 1, 0.0, 100.0);
        check(guarded.ok && std::fabs(guarded.l_used - 2500.0) < 1e-9,
              "l 守卫：5000 → 2500（n/20）",
              guarded.ok ? std::to_string(guarded.l_used) : guarded.error.toStdString());
    }

    // ---- run_spectrum ----
    {
        const dva::ui::shell::SpectrumSeries sp = workflow.run_spectrum(0, 0.0, 100.0);
        check(sp.ok, "spectrum.bode 全区间成功", sp.error.toStdString());
        if (sp.ok) {
            check(!sp.freq_hz.empty() && sp.freq_hz.size() == sp.mag_db.size(),
                  "freq/mag_db 等长非空", std::to_string(sp.freq_hz.size()));
            bool increasing = sp.freq_hz.size() > 1;
            for (std::size_t i = 1; i < sp.freq_hz.size(); ++i) {
                if (sp.freq_hz[i] <= sp.freq_hz[i - 1]) {
                    increasing = false;
                    break;
                }
            }
            check(increasing, "频率轴严格递增（单边谱）");
            check(sp.freq_hz.back() <= 500.0 + 1e-6, "频率上限 ≤ fs/2 = 500 Hz",
                  std::to_string(sp.freq_hz.back()));
        }
    }

    // ---- source_series：包络保真 + 秒轴 ----
    {
        const dva::ui::shell::SourceSeries src = workflow.source_series(0, 1024);
        check(src.ok, "source_series 成功", src.error.toStdString());
        if (src.ok) {
            check(src.sample_count == 60000, "源点数如实透传", std::to_string(src.sample_count));
            check(src.x_s.size() == src.y.size() && src.x_s.size() <= 2 * 1024 + 2,
                  "显示序列有界（≤ 2×预算 + 2）", std::to_string(src.x_s.size()));
            const bool has_max = std::find(src.y.begin(), src.y.end(), 5.0) != src.y.end();
            const bool has_min = std::find(src.y.begin(), src.y.end(), -5.0) != src.y.end();
            check(has_max && has_min, "包络保真：±5 尖峰原样在显示序列里");
            check(std::fabs(src.x_s.front()) < 1e-9, "x[0] == t0 (0)");
            check(std::fabs(src.x_s.back() - 59999.0 / 1000.0) < 1e-6, "x[last] == (n-1)/fs",
                  std::to_string(src.x_s.back()));
        }
    }

    // ---- 错误路径 ----
    {
        const dva::ui::shell::FeatureAnalysisSeries bad_channel =
                workflow.run_feature_analysis(99, 100.0, 1, 0.0, 100.0);
        check(!bad_channel.ok && !bad_channel.error.isEmpty(), "不存在的通道被拒绝",
              bad_channel.error.toStdString());
        const dva::ui::shell::SpectrumSeries bad_range = workflow.run_spectrum(0, 80.0, 20.0);
        check(!bad_range.ok && !bad_range.error.isEmpty(), "起始 ≥ 终止被拒绝",
              bad_range.error.toStdString());
    }

    if (g_failures == 0) {
        std::printf("\nP9_WORKFLOW_SERIES_PASSED\n");
        return 0;
    }
    std::printf("\nP9_WORKFLOW_SERIES_FAILED: %d\n", g_failures);
    return 1;
}
