// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 真 `.dxd` 走 `PipelineHost` 的端到端（SC-ING-06 / SC-ING-07 的装配层证据）
// + R-1 的耗时实测。
//
// ## 它与已有三条用例的分工
//
//   * `p9.pipeline_host`：假 reader + 假引擎，验**顺序、回写、收敛**（快、稳）；
//   * `p5.scenario_s2`：真 109 MB 文件，只到**解析**为止（不经流水线装配）；
//   * `p9.vertical_slice`：真文件 + 真引擎，但**手工提交一个任务**（不经批次）；
//   * 本用例：**真文件 + 真引擎 + 真流水线 + 真批次**，四段全在。
//
// 缺的就是这一条：前面三条各自绿，仍然证明不了"投一个真文件进去，60 项特征
// 会自己跑完"。而"自己跑完"正是产品要的那件事。
//
// ## 真数据把两条假绿照出来了（本用例第一次跑就红了）
//
// 1. **转速通道被当成可分析通道**：真文件 4 路里第 4 路是转速（1567 点、
//    `sample_rate_hz == 0`）。`BatchCoordinator::is_usable` 只看"质量/样本数/
//    角色"，而 `io.dxd` 不给通道指派 `role`（`Channel.h`：角色只有上层能指派），
//    于是它被判为可用 → 提交 20 项 `fs = 0` 的任务 → 20 项全失败。
//    修法：流水线按"有均匀时间轴且 fs > 0"挑通道（`analysable_channels`），
//    与窗口计算用同一个清单。
// 2. **`l` 必须由批次给**：目录里 `feature.analysis` 的 `l` 是 required 无默认，
//    `BatchCoordinator` 只填 `fs`/`feature_id`——不给 `l` 就是 60 项全失败。
//
// ## 环境
//
// 需要 `io.dxd` / `engine.m2c` 插件与 `../data/my_data_zhongjian.dxd`。
// 缺任何一项打印 SKIP 并返回 2（not_run，不是 fail）。
//
// 输出：`p9.ingest_real_dxd: PASS` / `FAIL: <n> 项`

#include "adapters/engine_facade.h"
#include "adapters/file_query.h"
#include "adapters/op_catalog.h"
#include "adapters/reader.h"
#include "pipeline_host.h"
#include "pipeline_runner.h"

#include "dva/application/AnalysisService.h"
#include "dva/application/Archive.h"
#include "dva/application/BackendGate.h"
#include "dva/application/BatchCoordinator.h"
#include "dva/application/EventBus.h"
#include "dva/application/ExecutionBackend.h"
#include "dva/application/InMemoryIdSource.h"
#include "dva/application/Feature.h"
#include "dva/application/FileAdmission.h"
#include "dva/application/IngestionService.h"
#include "dva/application/Journal.h"
#include "dva/application/PathText.h"
#include "dva/application/Resource.h"
#include "dva/application/ResultAssembler.h"
#include "dva/application/RunRepository.h"
#include "dva/application/Scheduler.h"
#include "dva/application/SerialEngineFacade.h"
#include "dva/application/TaskManager.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DirectoryProbe.h"
#include "dva/application/ports/LedgerSink.h"
#include "dva/application/ports/ResultStore.h"

#include "dva/bridge/PluginHost.h"

#include "adapters/batch_terminal_pump.h"
#include "plugin_paths.h"

#include "../p5/rss.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

int g_failures = 0;

void check(bool ok, const char *what, const std::string &detail = std::string())
{
    if (!ok) {
        ++g_failures;
        std::printf("  [FAIL] %s%s%s\n", what, detail.empty() ? "" : " — ", detail.c_str());
    } else {
        std::printf("  [ok]   %s\n", what);
    }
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

/// 插件产物的目录名与文件名不同（`plugins/io.dxd/` 里是 `dva_io_dxd.dll`）。
std::string find_plugin(const char *dir, const char *target)
{
    // 路径由 CMake 注入完整产物名（见 `plugin_paths.h`）：MSVC 上是
    // `plugins/<插件>/Release/dva_xxx.dll`，麒麟上是 `plugins/<插件>/dva_xxx.so`。
    // 原先拼 "Release/" + ".dll" 在麒麟上永远找不到（2026-11-07 实测）。
    return dva_test::find_plugin(dir, target);
}

std::string find_sample(std::string *note = nullptr)
{
    // 共用实现见 `tests/plugin_paths.h`（含 git-lfs 指针识别）。
    return dva_test::find_sample(note);
}

template <typename Pred>
bool wait_until(Pred pred, int timeout_ms)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return pred();
}

std::int64_t ms_since(const std::chrono::steady_clock::time_point &t0)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()
                                                                 - t0)
            .count();
}

} // namespace

int main()
{
    using namespace dva;
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    std::string sample_note;
    const std::string sample = find_sample(&sample_note);
    const std::string io_plugin = find_plugin("io.dxd", "dva_io_dxd");
    const std::string engine_plugin = find_plugin("engine.m2c", "dva_engine_m2c");
    if (sample.empty() || io_plugin.empty() || engine_plugin.empty()) {
        std::printf("p9.ingest_real_dxd: SKIP — 缺样本或插件（sample='%s' io='%s' engine='%s'）\n",
                    sample.c_str(), io_plugin.c_str(), engine_plugin.c_str());
        if (!sample_note.empty()) {
            std::printf("  样本原因：%s\n", sample_note.c_str());
        }
        return 2;
    }

    // ---------------------------------------------------------------- 插件
    bridge::plugin_host host;
    if (!host.load(io_plugin).ok) {
        std::printf("p9.ingest_real_dxd: SKIP — io.dxd 加载失败\n");
        return 2;
    }
    {
        const bridge::manifest_result m =
                bridge::load_manifest("plugins/engine.m2c/engine.m2c.manifest.json");
        if (!m.ok) {
            std::printf("p9.ingest_real_dxd: SKIP — engine manifest 解析失败：%s\n",
                        m.message.c_str());
            return 2;
        }
        bridge::manifest decl = m.value;
        decl.library_path = engine_plugin;
        const bridge::load_result lr = host.load(decl);
        if (!lr.ok) {
            std::printf("p9.ingest_real_dxd: SKIP — engine.m2c 加载失败：%s\n", lr.error.c_str());
            return 2;
        }
    }

    app::OpCatalogAdapter catalog;
    std::string err;
    const std::string catalog_text = read_file("ops/catalog.json");
    if (catalog_text.empty() || !catalog.load(catalog_text, &err)) {
        std::printf("p9.ingest_real_dxd: FAIL — 目录加载失败：%s\n", err.c_str());
        return 1;
    }
    app::EngineFacadeAdapter facade(host, catalog);
    catalog.set_engine_available(
            [&facade](const std::string &id) { return facade.available(id, nullptr); });

    // 项目特征子集：真 `TestItems.ini`（第 0 个项目 20 项特征）。
    application::TestItemsCatalog test_items =
            application::load_test_items_ini("config/TestItems.ini");
    if (!test_items.ok || test_items.policies.empty()) {
        std::printf("p9.ingest_real_dxd: FAIL — TestItems.ini 不可用（%s）\n",
                    test_items.error_code.c_str());
        return 1;
    }
    const std::size_t feature_count = test_items.policies.front().feature_ids.size();
    check(feature_count == 20, "TestItems 第 0 个项目有 20 项特征", std::to_string(feature_count));

    // ---------------------------------------------------------------- 服务栈
    application::ResourceLedger ledger(1ULL << 31);
    application::SteadyClock clock;
    application::InMemoryResultStore store;
    application::NullDiagnosticsSink diag;
    application::EventBus bus(diag, clock);
    application::TaskManager tasks(ledger, clock, store, &bus);
    application::InMemoryRunRepository repo;
    application::SerialEngineFacade serial_facade(facade);
    application::BackendGate gate([&catalog](const std::string &op_id) {
        const app::OpMeta *m = catalog.meta(op_id);
        return m != nullptr && m->caps.thread_safe;
    });
    application::ExecutionBackend backend(serial_facade, &clock, nullptr, nullptr, &gate);
    dva::application::InMemoryIdSource ids;
    application::ResultAssembler assembler(backend, tasks, clock, ids, nullptr);

    app::PipelineRunner::Deps runner_deps;
    runner_deps.catalog = &catalog;
    runner_deps.runs = &repo;
    runner_deps.assembler = &assembler;
    runner_deps.engine = &serial_facade;
    runner_deps.store = &store;
    runner_deps.clock = &clock;
    runner_deps.caps = nullptr;
    app::PipelineRunner runner(runner_deps);

    application::Scheduler scheduler(tasks, clock, runner, nullptr);
    scheduler.start();

    application::AnalysisService analysis(repo, catalog, tasks, scheduler, ledger, clock, nullptr,
                                          &gate);
    application::BatchCoordinator batches(
            repo, [&analysis](const application::AnalysisRequest &request) {
                application::BatchSubmitResult out;
                const application::SubmitOutcome submitted =
                        analysis.submit(request, application::TaskClass::kBatch);
                out.ok = submitted.ok;
                out.task_id = submitted.task.tid;
                out.error_code = submitted.error.code;
                out.error_message = submitted.error.message_zh;
                return out;
            });
    app::BatchTerminalPump pump(bus, batches, tasks);
    if (bus.register_subscriber(&pump) != application::RegisterOutcome::kAccepted) {
        std::printf("p9.ingest_real_dxd: FAIL — 终态泵注册失败\n");
        return 1;
    }
    bus.start();

    std::mutex batch_mu;
    std::vector<application::BatchOutcome> finished;

    // ---------------------------------------------------------------- 流水线
    const fs::path root = fs::temp_directory_path() / "dva_p9_ingest_real";
    std::error_code ec;
    fs::remove_all(root, ec);
    const fs::path src = root / "share";
    const fs::path arch = root / "archive";
    fs::create_directories(src, ec);
    fs::create_directories(arch, ec);

    application::NativeDirectoryProbe probe;
    application::SeenSet seen;
    application::FileAdmissionJournal journal(application::path_to_utf8(root / "journal"));
    if (journal.open() != application::JournalStatus::kOk) {
        std::printf("p9.ingest_real_dxd: FAIL — journal 打不开\n");
        return 1;
    }
    application::InMemoryLedgerSink ledger_sink;
    app::FileQueryAdapter files;
    application::ArchiveConfig acfg;
    acfg.root = application::path_to_utf8(arch);
    application::ArchiveService archive(acfg, ledger_sink);

    std::string why;
    auto reader_factory = app::PluginReaderFactory::from_host(host, &why);
    if (reader_factory == nullptr) {
        std::printf("p9.ingest_real_dxd: FAIL — 读取工厂不可用：%s\n", why.c_str());
        return 1;
    }
    application::IngestionService ingestion(*reader_factory, probe, ledger, clock, ids);

    app::PipelineDeps deps;
    deps.clock = &clock;
    deps.probe = &probe;
    deps.seen = &seen;
    deps.journal = &journal;
    deps.ledger = &ledger_sink;
    deps.ingestion = &ingestion;
    deps.archive = &archive;
    deps.files = &files;
    deps.runs = &repo;
    deps.batches = &batches;
    deps.test_items = &test_items;

    app::PipelineConfig cfg;
    cfg.directory = application::path_to_utf8(src);
    cfg.archive_root = application::path_to_utf8(arch);
    cfg.stable_source_id = "p9-ingest-real";
    cfg.scan_period_ms = 100;
    cfg.stability_quiet_ms = 200; // 生产 2000；这里只等"文件写完"，真文件是复制出来的
    cfg.queue_capacity = 8;
    cfg.start_policy = application::SessionStartPolicy::kOnlyNew;
    cfg.analysis_max_points = 50000;
    // 生产里由 `EngineRouter` 解析后填入；测试直接写 manifest id。
    cfg.engine_id = app::kEngineIdM2c;

    app::PipelineHost pipeline(deps, cfg);
    // 批次终态 → 释放数据集（与 `main.cpp` 同一条接线）。**不能只记 outcome**：
    // 不转发这一句，`repo` 里那份 184 MB 永远不会被放掉。
    batches.set_on_terminal([&](const application::BatchOutcome &outcome) {
        pipeline.on_batch_terminal(outcome.id);
        std::lock_guard<std::mutex> lock(batch_mu);
        finished.push_back(outcome);
    });
    std::string start_err;
    if (!pipeline.start(&start_err)) {
        std::printf("p9.ingest_real_dxd: FAIL — 流水线启动失败：%s\n", start_err.c_str());
        return 1;
    }
    // 基线登记：先跑一轮，让"投放前就存在的文件"被排除。
    wait_until([&]() { return pipeline.snapshot().counters.rounds >= 2; }, 3000);

    // ---------------------------------------------------------------- 投放真文件
    const auto t0 = std::chrono::steady_clock::now();
    const fs::path target = src / fs::path(sample).filename();
    fs::copy_file(fs::path(sample), target, fs::copy_options::overwrite_existing, ec);
    check(!ec, "真文件已投放到监控目录（109 MB 复制）", ec.message());

    const bool parsed = wait_until([&]() { return pipeline.snapshot().parsed >= 1; }, 180000);
    const std::int64_t parse_ms = ms_since(t0);
    // RSS 要在**样本还在内存里**的时候取：批次终态后数据集已被释放，
    // 那时读到的是 17 MB（看起来"内存很小"），而峰值其实在解析完成那一刻。
    const std::uint64_t rss_after_parse = test::current_rss_bytes();
    check(parsed, "M1→M2→M4→M3：文件被发现、复制到归档、解析完成");
    if (!parsed) {
        pipeline.shutdown();
        return 1;
    }

    const bool batch_done = wait_until(
            [&]() {
                std::lock_guard<std::mutex> lock(batch_mu);
                return !finished.empty();
            },
            300000);
    const std::int64_t total_ms = ms_since(t0);
    check(batch_done, "批次收敛到终态（终态泵 + 协调器）");
    if (!batch_done) {
        pipeline.shutdown();
        return 1;
    }

    // ---------------------------------------------------------------- 断言
    const application::BatchOutcome outcome = [&]() {
        std::lock_guard<std::mutex> lock(batch_mu);
        return finished.front();
    }();
    const std::int64_t batch_ms = total_ms - parse_ms;
    const double per_feature_ms =
            outcome.planned > 0 ? static_cast<double>(batch_ms) / outcome.planned : 0.0;

    // 失败时把第一条失败原因打出来：只说"60 项全失败"没法定位，
    // 而 `first_error_code` 是稳定码（`engine_error` / `capability_exceeded` …）。
    if (!outcome.first_error_code.empty()) {
        std::printf("\n  [失败原因] %s：%s\n", outcome.first_error_code.c_str(),
                    outcome.first_error_message.c_str());
        for (const application::ChildFailure &f : outcome.child_failures) {
            std::printf("  [失败明细] 通道 %u 特征 %u %s：%s\n", static_cast<unsigned>(f.channel),
                        f.feature.value, f.error_code.c_str(), f.error_message.c_str());
            break; // 只打第一条：60 条同样的原因没有信息量
        }
    }

    std::printf("\n  [R-1] 复制+解析 %lld ms（含 200 ms 稳定窗口）\n",
                static_cast<long long>(parse_ms));
    std::printf("  [R-1] 批次 %lld ms / %u 项 → %.1f ms/项\n", static_cast<long long>(batch_ms),
                outcome.planned, per_feature_ms);
    std::printf("  [R-1] 端到端 %lld ms；§9.2 的估算预算 %u × 60 ms = %u ms\n",
                static_cast<long long>(total_ms), outcome.planned, outcome.planned * 60);
    const std::uint64_t rss_end = test::current_rss_bytes();
    // `windows.h` 把 `max` 定义成宏（rss.h 里 include 的），`std::max` 会被替换成
    // `std::(((a) > (b)) ? ...)` → 语法错误。用三元，别跟宏较劲。
    const std::uint64_t rss = rss_after_parse > rss_end ? rss_after_parse : rss_end;
    if (rss != 0) {
        std::printf("  [R-1] 峰值 RSS %.0f MB（解析后 %.0f MB / 释放后 %.0f MB，预算 1536 MB）\n",
                    static_cast<double>(rss) / (1024.0 * 1024.0),
                    static_cast<double>(rss_after_parse) / (1024.0 * 1024.0),
                    static_cast<double>(rss_end) / (1024.0 * 1024.0));
    } else {
        std::printf("  [R-1] 峰值 RSS 未取到（不计入判据）\n");
    }

    // 4 路通道里 1 路是转速（无采样率）→ 3 路可分析 × 20 特征 = 60。
    check(outcome.planned == 60, "计划项 = 3 可分析通道 × 20 特征（转速通道被排除）",
          std::to_string(outcome.planned));
    check(outcome.rejected == 0, "没有提交被拒（能力/区间/资源）",
          std::to_string(outcome.rejected));
    check(outcome.succeeded == outcome.planned, "全部子任务成功",
          std::to_string(outcome.succeeded) + "/" + std::to_string(outcome.planned));
    check(outcome.failed == 0, "没有失败子任务", std::to_string(outcome.failed));
    check(store.size() == outcome.planned, "结果全部进了可查询集合", std::to_string(store.size()));
    check(wait_until([&]() { return repo.size() == 0; }, 10000),
          "批次终态后数据集被释放（repo 归零）");

    // 窗口：真文件 7,680,000 点，只算前 50,000 点。
    bool window_ok = !outcome.children.empty();
    for (const application::TaskId tid : outcome.children) {
        const std::optional<application::TaskView> view = tasks.view(tid);
        application::AnalysisResult result;
        if (!view.has_value() || !view->result_id.has_value()
            || !store.query(*view->result_id, &result)) {
            window_ok = false;
            break;
        }
        if (result.input_ranges.empty() || result.input_ranges.front().analysed_count != 50000
            || result.input_ranges.front().original_count != 7680000) {
            window_ok = false;
            break;
        }
    }
    check(window_ok, "窗口：结果是前 50,000 点，且记住原始 7,680,000 点");

    // 预算：§9.2 写"4 通道 × 20 特征 < 10 s"，这里是 3 × 20。
    // 硬判据只防"十分钟级"的回归；真实数字打印在上面供 R-1 记账。
    check(batch_ms < 60000, "批次耗时不是分钟级（< 60 s）", std::to_string(batch_ms) + " ms");
    if (rss != 0) {
        check(rss < (1536ULL << 20), "峰值内存 < 1.5 GiB",
              std::to_string(rss / (1024 * 1024)) + " MB");
    }

    // ---------------------------------------------------------------- 收尾
    pipeline.shutdown();
    bus.stop();
    bus.unregister_subscriber(pump.id());
    scheduler.stop();
    fs::remove_all(root, ec);

    if (g_failures == 0) {
        std::printf("\nP9_INGEST_REAL_DXD_PASSED\n");
        return 0;
    }
    std::printf("\nP9_INGEST_REAL_DXD_FAILED: %d\n", g_failures);
    return 1;
}
