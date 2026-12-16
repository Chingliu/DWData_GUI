// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// **用户路径**的端到端：在源数据页点"启动监控" → 往监控目录丢一个真 `.dxd`
// → 三个页面各自显示自己该显示的东西。
//
// ## 它与其它用例的分工
//
//   * `p9.pipeline_host`：流水线对象本身（假 reader / 假引擎）；
//   * `p9.ingest_real_dxd`：真文件走完整流水线，但**不建页面**；
//   * `p9.online_batches` / `p9.results_page` / `p9.source_monitor`：页面逻辑，用假端口；
//   * 本用例：**真端口 + 真页面**，把最后那道缝补上——页面拿到的是
//     `PipelineView` / `BatchQueryAdapter` / `ResultCatalogAdapter` 三个真适配器，
//     而不是用例自己摆的假数据。
//
// 缺这一条时，"三个页面各自的用例都绿、但接到一起就空表"这种情况没有任何用例能红
// （最常见的原因是适配器把字段映射错，或页面在 `refresh()` 里读了别的来源）。
//
// ## 环境
//
// 需要 `io.dxd` / `engine.m2c` 插件与真 `.dxd` 样本。缺一项 → SKIP（rc=2）。

// **顺序有讲究**：`pipeline_host.h` 间接 include 的 `MonitorSession.h` 里有一个
// `void emit(...)` 成员，而 Qt 的 `qglobal.h` 把 `emit` 定义成**空宏**。
// 先让 application 头解析完，再引入 Qt——否则 `void emit(` 变成 `void (`，
// 报的是一串看不懂的"缺 )"（第一次编译就踩了）。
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
#include "adapters/dvres_store.h"
#include "adapters/engine_facade.h"
#include "adapters/file_query.h"
#include "adapters/op_catalog.h"
#include "adapters/reader.h"

// ---- 以下会引入 Qt（`QString` / `QWidget`），必须排在 application 头之后 ----
#include "BatchView.h"
#include "Pages.h"
#include "PipelineView.h"
#include "ResultView.h"
#include "ResultsPage.h"
#include "ShellContext.h"
#include "adapters/batch_query.h"
#include "adapters/result_catalog.h"
#include "plugin_paths.h"
#include "pipeline_view.h"

#include "ElaApplication.h"
#include "ElaPushButton.h"

#include <QApplication>
#include <QComboBox>
#include <QString>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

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

std::string read_file(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return {};
    }
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::string find_plugin(const char *dir, const char *target)
{
    // 路径由 CMake 注入完整产物名（见 `plugin_paths.h`）：MSVC 上是
    // `plugins/<插件>/Release/dva_xxx.dll`，麒麟上是 `plugins/<插件>/dva_xxx.so`。
    // 原先拼 "Release/" + ".dll" 在麒麟上永远找不到（2026-11-07 实测）。
    return dva_test::find_plugin(dir, target);
}

std::string find_sample(std::string *note = nullptr)
{
    // 共用实现见 `tests/plugin_paths.h`：它会跳过 git-lfs 指针文件——那种文件
    // **存在但不是样本**，插件会报"文件损坏"（2026-11-07 CI 实测）。
    return dva_test::find_sample(note);
}

/// 等条件成立，同时**让 Qt 事件循环转起来**：页面上的 500 ms 定时器、
/// 按钮的 `clicked` 信号都靠它。只 sleep 不 processEvents 会让"页面没刷新"
/// 看起来像"数据没到"。
template <typename Pred>
bool wait_ui(Pred pred, int timeout_ms)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::processEvents();
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    QCoreApplication::processEvents();
    return pred();
}

ElaPushButton *monitor_button(QWidget *page)
{
    for (ElaPushButton *b : page->findChildren<ElaPushButton *>()) {
        if (b->text().contains(QStringLiteral("监控"))) {
            return b;
        }
    }
    return nullptr;
}

} // namespace

int main(int argc, char **argv)
{
    using namespace dva;
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    std::string sample_note;
    const std::string sample = find_sample(&sample_note);
    const std::string io_plugin = find_plugin("io.dxd", "dva_io_dxd");
    const std::string engine_plugin = find_plugin("engine.m2c", "dva_engine_m2c");
    if (sample.empty() || io_plugin.empty() || engine_plugin.empty()) {
        if (!sample_note.empty()) {
            std::printf("  样本原因：%s\n", sample_note.c_str());
        }
        std::printf("p9.gui_ingest: SKIP — 缺样本或插件\n");
        return 2;
    }

    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
    QApplication qapp(argc, argv);
    eApp->init();

    // ---------------------------------------------------------------- 插件 + 目录
    bridge::plugin_host host;
    if (!host.load(io_plugin).ok) {
        std::printf("p9.gui_ingest: SKIP — io.dxd 加载失败\n");
        return 2;
    }
    {
        const bridge::manifest_result m =
                bridge::load_manifest("plugins/engine.m2c/engine.m2c.manifest.json");
        if (!m.ok) {
            std::printf("p9.gui_ingest: SKIP — engine manifest：%s\n", m.message.c_str());
            return 2;
        }
        bridge::manifest decl = m.value;
        decl.library_path = engine_plugin;
        if (!host.load(decl).ok) {
            std::printf("p9.gui_ingest: SKIP — engine.m2c 加载失败\n");
            return 2;
        }
    }

    app::OpCatalogAdapter catalog;
    std::string err;
    const std::string catalog_text = read_file("ops/catalog.json");
    if (catalog_text.empty() || !catalog.load(catalog_text, &err)) {
        std::printf("p9.gui_ingest: FAIL — 目录加载失败：%s\n", err.c_str());
        return 1;
    }
    app::EngineFacadeAdapter facade(host, catalog);
    catalog.set_engine_available(
            [&facade](const std::string &id) { return facade.available(id, nullptr); });
    application::TestItemsCatalog test_items =
            application::load_test_items_ini("config/TestItems.ini");
    if (!test_items.ok || test_items.policies.empty()) {
        std::printf("p9.gui_ingest: FAIL — TestItems.ini 不可用\n");
        return 1;
    }

    // 目录要先建：结果库（`.dvres`）与归档根都落在这里。
    const fs::path root = fs::temp_directory_path() / "dva_p9_gui_ingest";
    std::error_code ec;
    fs::remove_all(root, ec);
    const fs::path src = root / "share";
    const fs::path arch = root / "archive";
    const fs::path results = root / "results";
    fs::create_directories(src, ec);
    fs::create_directories(arch, ec);
    fs::create_directories(results, ec);

    // ---------------------------------------------------------------- 服务栈
    application::ResourceLedger ledger(1ULL << 31);
    application::SteadyClock clock;
    // **落盘**结果库（不是内存版）：结果页的索引只认 `.dvres` 文件，
    // 用内存版的话"结果页 0 行"会被误读成"索引坏了"。
    app::DvresResultStore disk_store(application::path_to_utf8(results));
    application::IResultStore *store = &disk_store;
    application::NullDiagnosticsSink diag;
    application::EventBus bus(diag, clock);
    application::TaskManager tasks(ledger, clock, *store, &bus);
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
    runner_deps.store = store;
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
    bus.register_subscriber(&pump);
    bus.start();

    // ---------------------------------------------------------------- 流水线
    application::NativeDirectoryProbe probe;
    application::SeenSet seen;
    application::FileAdmissionJournal journal(application::path_to_utf8(root / "journal"));
    journal.open();
    application::InMemoryLedgerSink ledger_sink;
    app::FileQueryAdapter files;
    application::ArchiveConfig acfg;
    acfg.root = application::path_to_utf8(arch);
    application::ArchiveService archive(acfg, ledger_sink);
    std::string why;
    auto reader_factory = app::PluginReaderFactory::from_host(host, &why);
    if (reader_factory == nullptr) {
        std::printf("p9.gui_ingest: FAIL — 读取工厂不可用：%s\n", why.c_str());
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
    cfg.stable_source_id = "p9-gui";
    cfg.scan_period_ms = 100;
    cfg.stability_quiet_ms = 200;
    cfg.queue_capacity = 8;
    cfg.analysis_max_points = 50000;
    cfg.engine_id = app::kEngineIdM2c;

    app::PipelineHost pipeline(deps, cfg);
    batches.set_on_terminal([&pipeline](const application::BatchOutcome &outcome) {
        pipeline.on_batch_terminal(outcome.id);
    });

    // ---------------------------------------------------------------- 页面（真适配器）
    app::PipelineView pipeline_view(&pipeline);
    app::BatchQueryAdapter batch_query(&batches);
    app::ResultCatalogAdapter result_catalog(application::path_to_utf8(results));

    ui::shell::ShellContext ctx;
    ctx.set_catalog(&catalog);
    ctx.set_engine(&facade);
    ctx.set_service_state(ui::shell::ServiceState::kReady);
    ctx.set_pipeline(&pipeline_view);
    ctx.set_batches(&batch_query);
    ctx.set_results(&result_catalog);

    // 项目下拉（设计 D-1：项目先于 Start）：从**真实目录**取可用项目注入，
    // 页面构造后再在下拉里选中第一项——与真实用户操作一致。没有这一步，
    // `on_toggle_monitor()` 会按 §9 拒绝启动（"请先选择试验项目"）。
    {
        std::vector<ui::shell::ShellContext::TestItemEntry> entries;
        for (const application::FeaturePolicy &policy : test_items.policies) {
            if (policy.state != application::TestItemState::kUsable || policy.label_zh.empty()
                || policy.test_item_id.empty()) {
                continue;
            }
            ui::shell::ShellContext::TestItemEntry e;
            e.index = static_cast<int>(policy.test_item_index);
            e.id = QString::fromStdString(policy.test_item_id);
            e.name = QString::fromStdString(policy.label_zh);
            entries.push_back(std::move(e));
        }
        ctx.set_test_items(std::move(entries));
    }

    ui::shell::SourceDataPage source_page(ctx);
    ui::shell::OnlineAnalysisPage online_page(ctx);
    ui::shell::ResultsPage results_page(ctx);
    if (QComboBox *combo = source_page.findChild<QComboBox *>()) {
        combo->setCurrentIndex(1); // 0 是"请选择…"占位
    }

    // ---------------------------------------------------------------- ① 点"启动监控"
    ElaPushButton *button = monitor_button(&source_page);
    check(button != nullptr, "源数据页有监控按钮");
    check(button != nullptr && button->isEnabled(), "流水线已装配 → 按钮可点");
    if (button != nullptr) {
        button->click();
    }
    QCoreApplication::processEvents();
    check(ctx.pipeline()->status().running, "点击后监控在跑（IPipeline::status().running）");
    check(button != nullptr && button->text().contains(QStringLiteral("暂停监控")),
          "按钮翻成\"暂停监控\"", button != nullptr ? button->text().toStdString() : "(没有按钮)");

    // ---------------------------------------------------------------- ② 投放真文件
    const auto t0 = std::chrono::steady_clock::now();
    const fs::path target = src / fs::path(sample).filename();
    fs::copy_file(fs::path(sample), target, fs::copy_options::overwrite_existing, ec);
    check(!ec, "文件已投放到监控目录", ec.message());

    const bool parsed = wait_ui([&]() { return pipeline.snapshot().parsed >= 1; }, 180000);
    check(parsed, "文件被解析（源数据页表格该出现一行）");
    const auto t_parsed = std::chrono::steady_clock::now();

    // 等的是**终态**，不是"批次已建立"：`stats().total` 在批次创建那一刻就 +1，
    // 那时 60 项才刚提交了 2 项（`M_batch = 16` 的在途上限都还没填满）。
    // 用 total 判断会读到半成品——第一次跑就是这样（succeeded=2）。
    const bool batch_done = wait_ui(
            [&]() {
                const ui::shell::BatchStats s = batch_query.stats();
                return s.total >= 1 && s.live == 0;
            },
            300000);
    const auto t_done = std::chrono::steady_clock::now();
    check(batch_done, "批次已建立并收敛");

    // ---------------------------------------------------------------- ③ 三个页面
    source_page.refresh();
    const auto page = ctx.pipeline()->files(application::FileFilter{},
                                            application::FileSortKey::kDiscoveredAtDesc, "", 50);
    check(page.rows.size() == 1, "源数据页数据源：1 行", std::to_string(page.rows.size()));
    check(!page.rows.empty()
                  && page.rows.front().parse_state == application::FileParseState::kParsed,
          "源数据页：这一行是\"已解析\"");
    check(!page.rows.empty()
                  && page.rows.front().archive_state == application::FileArchiveState::kArchived,
          "源数据页：这一行是\"已归档\"（副本在归档目录里）");

    online_page.refresh();
    check(online_page.batch_row_count() == 1, "在线页：1 个批次",
          std::to_string(online_page.batch_row_count()));
    check(online_page.stat_features_text() == QStringLiteral("60"),
          "在线页：成功特征项 = 60（3 通道 × 20 特征）",
          online_page.stat_features_text().toStdString());
    const QString detail = online_page.failure_detail_of(0);
    check(detail == QStringLiteral("这一批没有失败项。"), "在线页：失败明细说没有失败项",
          detail.toStdString());

    results_page.rebuild_and_refresh();
    check(results_page.row_count() == 60, "结果页：索引里 60 条（3 通道 × 20 特征，全部落盘）",
          std::to_string(results_page.row_count()));
    check(results_page.stat_count_text() == QStringLiteral("60"), "结果页：统计卡 = 60",
          results_page.stat_count_text().toStdString());
    // 结果页 10 列布局（设计 §7.5）：0 结果 1 项目 2 方法 …。监控链路没接
    // SQLite 上下文存储（本用例用内存结果库），项目列如实显示 `—`；
    // 方法名在列 2，来自 `.dvres` 内容。
    check(results_page.cell_text(0, 1) == QStringLiteral("—"),
          "结果页：无项目归属显示 —（监控链路未接上下文库，不假造归属）",
          results_page.cell_text(0, 1).toStdString());
    check(results_page.cell_text(0, 2) == QStringLiteral("feature.analysis"),
          "结果页：第一行的方法名来自 `.dvres` 内容", results_page.cell_text(0, 2).toStdString());

    // ---------------------------------------------------------------- ④ 收尾
    const auto ms = [](auto a, auto b) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count();
    };
    std::printf("\n  [用户路径] 投放→解析 %lld ms，解析→批次终态 %lld ms，合计 %lld ms\n",
                static_cast<long long>(ms(t0, t_parsed)),
                static_cast<long long>(ms(t_parsed, t_done)),
                static_cast<long long>(ms(t0, t_done)));

    pipeline.shutdown();
    bus.stop();
    bus.unregister_subscriber(pump.id());
    scheduler.stop();
    fs::remove_all(root, ec);

    if (g_failures == 0) {
        std::printf("\nP9_GUI_INGEST_PASSED\n");
        return 0;
    }
    std::printf("\nP9_GUI_INGEST_FAILED: %d\n", g_failures);
    return 1;
}
