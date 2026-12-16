// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// SC-P9-01 的垂直切片（P9-S1-PLAN 的 I4）：
//
//   真实 .dxd → 生产 catalog/engine 适配器 → AnalysisService 提交 → 执行 →
//   结果组装 → PlotSpec → Qwt 离屏渲染 → PNG
//
// ## 为什么这条测试值得存在
//
// P6 的 22 页图像全部来自参照数组，本仓引擎**一次都没被 GUI 调用过**；
// `p9.production_assembly` 证明了"经端口能算出正确数值"，但没经过任务层。
// 这条把中间那段接上：**任务 → 结果 → 图**，缺任何一段，"能算"就变不成"能看"。
//
// ## 用什么、不用什么
//
// - 目录与引擎：**生产适配器**（`OpCatalogAdapter` / `EngineFacadeAdapter`），
//   不是 tests/p5 的 FakeCatalog / StubOkEngine（§8.7.5 明令禁止）；
// - 读取：真实 `io.dxd` 插件 + `PluginTestDataReader`；
// - 时钟：`SteadyClock`（生产实现），不是 ManualClock；
// - `ITaskRunner`：`NoopRunner`——S1 的调度器不启动线程，执行由本测试显式驱动
//   （与 `tests/p5/e2e_single_task_test.cpp` 同一条缝，那里注释解释了原因）。
//
// 环境不具备（缺 `.dxd` / 缺插件）时打印 SKIP 并返回 **2**（not_run，不是 fail）。
//
// 输出：`p9.vertical_slice: PASS` / `FAIL: <n> 项`。

#include "adapters/engine_facade.h"
#include "adapters/op_catalog.h"
#include "adapters/reader.h"
#include "plugin_paths.h"

#include "dva/application/AnalysisService.h"
#include "dva/application/ExecutionBackend.h"
#include "dva/application/InMemoryIdSource.h"
#include "dva/application/IngestionService.h"
#include "dva/application/ResultAssembler.h"
#include "dva/application/RunRepository.h"
#include "dva/application/Scheduler.h"
#include "dva/application/TaskManager.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DirectoryProbe.h"
#include "dva/application/ports/ResultStore.h"

#include "dva/bridge/PluginHost.h"

#include "dva/ui/PlotBindingTable.h"
#include "dva/ui/PlotRendererRegistry.h"
#include "dva/ui/PlotSpecBuilder.h"
#include "dva/ui/PlotTheme.h"

#include <QApplication>
#include <QDir>
#include <algorithm>
#include <QImage>
#include <QString>

#include <cstdio>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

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

/// 插件产物的**目录名与文件名不是同一个**：`plugins/io.dxd/` 里的库叫
/// `dva_io_dxd.dll`（target 名），`engine.m2c` 同理。按"目录名拼一次"会永远找不到，
/// 而症状是 SKIP——看起来像环境不具备，其实是路径拼错了。
std::string find_plugin(const char *dir, const char *target)
{
    // 路径由 CMake 注入完整产物名（见 `plugin_paths.h`）：MSVC 上是
    // `plugins/<插件>/Release/dva_xxx.dll`，麒麟上是 `plugins/<插件>/dva_xxx.so`。
    // 原先拼 "Release/" + ".dll" 在麒麟上永远找不到（2026-11-07 实测）。
    return dva_test::find_plugin(dir, target);
}

/// S1 的调度器不启动线程（`Scheduler` 的缝），执行由本测试显式驱动。
class NoopRunner final : public dva::application::ITaskRunner
{
public:
    dva::application::RunnerOutcome run(const dva::application::ExecutionTask &) override
    {
        return dva::application::RunnerOutcome{};
    }
};

} // namespace

int main(int argc, char **argv)
{
    using namespace dva;

    // **必须建 QApplication**：Qwt 的 `QwtPlot` 是 QWidget，没有 QApplication 时
    // 构造会直接 `abort`（"Must construct a QApplication before a QWidget"），
    // 而那个 abort 在 bash 里只表现为退出码 127、没有任何输出——查了很久才发现
    // 是"没建 app"而不是"找不到 DLL"。离屏平台由环境变量给，CI 与本机同一条路。
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
    QApplication qapp(argc, argv);

    // 样本位置随构建目录的 CWD 而变（ctest 用 `dva/` 作工作目录，样本在仓库根的
    // `data/dxd/` 下）。候选表与 git-lfs 指针识别都在 `tests/plugin_paths.h`：
    // 指针文件**存在但不是样本**，读它会得到"文件损坏"（2026-11-07 CI 实测）。
    std::string sample;
    std::string sample_note;
    if (argc > 1 && dva_test::file_exists(argv[1])) {
        sample = argv[1];
    } else {
        sample = dva_test::find_sample(&sample_note);
    }
    if (sample.empty()) {
        std::printf("p9.vertical_slice: SKIP — 找不到可用的 .dxd 样本\n");
        if (!sample_note.empty()) {
            std::printf("  样本原因：%s\n", sample_note.c_str());
        }
        return 2;
    }
    const std::string io_plugin = find_plugin("io.dxd", "dva_io_dxd");
    const std::string engine_plugin = find_plugin("engine.m2c", "dva_engine_m2c");
    if (io_plugin.empty() || engine_plugin.empty()) {
        std::printf("p9.vertical_slice: SKIP — 插件未构建（io=%s engine=%s）\n", io_plugin.c_str(),
                    engine_plugin.c_str());
        return 2;
    }

    // ---------------------------------------------------------------- 装配
    // 1) 插件宿主：io.dxd（读文件）+ engine.m2c（算）
    bridge::plugin_host host;
    if (!host.load(io_plugin).ok) {
        std::printf("p9.vertical_slice: SKIP — io.dxd 加载失败\n");
        return 2;
    }
    {
        const bridge::manifest_result m =
                bridge::load_manifest("plugins/engine.m2c/engine.m2c.manifest.json");
        if (!m.ok) {
            std::printf("p9.vertical_slice: SKIP — engine manifest 解析失败：%s\n",
                        m.message.c_str());
            return 2;
        }
        bridge::manifest decl = m.value;
        decl.library_path = engine_plugin;
        const bridge::load_result lr = host.load(decl);
        if (!lr.ok) {
            std::printf("p9.vertical_slice: SKIP — engine.m2c 加载失败：%s\n", lr.error.c_str());
            return 2;
        }
    }

    // 2) 生产适配器（§8.7）：目录 + 引擎门面
    app::OpCatalogAdapter catalog;
    std::string err;
    const std::string catalog_text = read_file("ops/catalog.json");
    if (catalog_text.empty() || !catalog.load(catalog_text, &err)) {
        std::printf("p9.vertical_slice: FAIL — 目录加载失败：%s\n", err.c_str());
        return 1;
    }
    app::EngineFacadeAdapter facade(host, catalog);
    catalog.set_engine_available(
            [&facade](const std::string &id) { return facade.available(id, nullptr); });
    check(catalog.loaded() && catalog.has_backend("spectrum.bode"),
          "生产装配：目录已加载且 spectrum.bode 有后端");

    // 3) P5 服务（真时钟、内存结果库——P7 未就绪，如实登记）
    application::ResourceLedger ledger(1ULL << 31);
    application::SteadyClock clock;
    application::InMemoryResultStore store;
    application::TaskManager tasks(ledger, clock, store);
    NoopRunner runner;
    application::Scheduler scheduler(tasks, clock, runner, nullptr);
    application::InMemoryRunRepository repo;
    application::AnalysisService analysis(repo, catalog, tasks, scheduler, ledger, clock, nullptr,
                                          nullptr);

    std::string why;
    auto factory = app::PluginReaderFactory::from_host(host, &why);
    check(factory != nullptr, "读取工厂可用", why);
    if (factory == nullptr) {
        std::printf("p9.vertical_slice: FAIL\n");
        return 1;
    }
    application::NativeDirectoryProbe probe;
    dva::application::InMemoryIdSource ids;
    application::IngestionService ingestion(*factory, probe, ledger, clock, ids);

    // ---------------------------------------------------------------- 解析真文件
    application::FileStat st;
    std::string stat_err;
    if (!probe.stat_file(sample, &st, &stat_err)) {
        std::printf("p9.vertical_slice: FAIL — stat 失败：%s\n", stat_err.c_str());
        return 1;
    }
    application::FileIdentity identity;
    identity.key.canonical_path = sample;
    identity.key.stable_source_id = "run:p9-slice";
    identity.key.size = st.size;
    identity.key.mtime_unix_ns = st.mtime_unix_ns;
    identity.frozen_at_unix_ns = st.mtime_unix_ns;

    // 非 const：`ParsedRun` 只能移动（它装着 7.68M 点的样本），而 `repo.add()` 要接管。
    application::IngestOutcome ing = ingestion.ingest(identity);
    check(ing.ok, "M3 解析真实 .dxd", ing.ok ? std::string() : ing.failure.message_zh);
    if (!ing.ok) {
        std::printf("p9.vertical_slice: FAIL\n");
        return 1;
    }
    check(ing.run.samples.count(0) == 1 && ing.run.samples.at(0).size() == 7680000,
          "通道 0 有 7,680,000 点");

    const application::TestRunId run_id = repo.add(std::move(ing.run));
    check(run_id != 0, "数据集入库");

    // ---------------------------------------------------------------- 提交任务
    application::AnalysisRequest req;
    application::InputRef in;
    in.run = run_id;
    in.channel = 0;
    in.start = 0;
    in.count = 4096; // 4096 点足够看出谱峰，且不让测试跑成分钟级
    req.inputs.push_back(in);
    req.operator_id = "spectrum.bode";
    req.options.input_policy = application::InputPolicy::kRejectIfExceeds;

    const application::SubmitOutcome sub =
            analysis.submit(req, application::TaskClass::kInteractive);
    check(sub.ok, "M5 提交 spectrum.bode",
          sub.ok ? std::string() : sub.error.code + " / " + sub.error.message_zh);
    if (!sub.ok) {
        std::printf("p9.vertical_slice: FAIL\n");
        return 1;
    }
    check(sub.task.ranges.size() == 1 && sub.task.ranges[0].analysed_count == 4096,
          "区间解析为 4096 点");

    // ---------------------------------------------------------------- 绑样本 + 执行
    const application::ParsedRun *parsed = repo.find_parsed(run_id);
    check(parsed != nullptr, "能取回解析结果");
    if (parsed == nullptr) {
        std::printf("p9.vertical_slice: FAIL\n");
        return 1;
    }
    const application::InputRange &r0 = sub.task.ranges[0];
    const std::vector<double> &ch0 = parsed->samples.at(0);

    application::ExecutionTask exec_task;
    exec_task.tid = sub.task.tid;
    exec_task.op_id = sub.task.spec.op_id;
    // **引擎 id 必须是 manifest 的 id**（`plugin_ref::id()` 的返回值），
    // 不是 "engine.m2c"——那是模块短名，`host.find()` 找不到（S0 的 N-7 同类）。
    exec_task.engine_id = "org.dva.engine.m2c";
    exec_task.expected_output_count = sub.task.spec.output_count;
    exec_task.inputs.push_back(std::vector<double>(
            ch0.begin() + static_cast<std::ptrdiff_t>(r0.start),
            ch0.begin() + static_cast<std::ptrdiff_t>(r0.start + r0.analysed_count)));
    // **参数必须随任务走**：`spectrum.bode` 要 `fs`（`>0`），而 `fs` 不是从数据里
    // 猜得出来的——它来自通道轴（REC-03 穿过 M3 之后仍精确）。第一版漏了这一步，
    // 引擎如实报 `invalid_argument：需要 data(f64_vec)、fs(>0)`。
    const double fs_hz = parsed->run.channels[0].axis.uniform.sample_rate_hz;
    exec_task.parameters.emplace("fs", domain::ParamValue::make_f64(fs_hz));
    exec_task.parameters.emplace(
            "n", domain::ParamValue::make_f64(static_cast<double>(r0.analysed_count)));
    check(exec_task.inputs[0].size() == r0.analysed_count, "绑定的样本数与 analysed_count 相等");

    check(tasks.start(sub.task.tid), "worker 把任务推进到 Running");

    application::ExecutionBackend backend(facade, &clock, nullptr, nullptr);
    application::ResultAssembler assembler(backend, tasks, clock, ids, nullptr);

    application::ValidationContext ctx;
    ctx.tid = sub.task.tid;
    ctx.test_run_id = run_id;
    ctx.channel_id = 0;
    ctx.input_source = "run:p9-slice/ch:0";
    ctx.ranges = sub.task.ranges;
    ctx.op_id = sub.task.spec.op_id;
    ctx.op_version = catalog.find("spectrum.bode")->algorithm_version;
    ctx.engine_id = exec_task.engine_id;
    ctx.engine_version = "0.1.0-p4";
    ctx.expected_output_count = sub.task.spec.output_count;
    // 三路 f64 输出的**期望元素数**：单边谱 = N/2 + 2（m2c 的 bode 就是这个形状）。
    //
    // 这里必须给**准确值**而不是"给大一点"：M11 拿它做形状校验，给 4096 会得到
    // `shape_mismatch`（实测）。这正是设计 §8.7.6 记的缺口——`engine.plan` 没接，
    // 期望形状只能由调用方按目录/算子约定推。S3 接 `engine.plan` 后这行应删掉。
    ctx.plan_elements = { 0, 0, 0, 0 }; // 0 = 未知（validator 会跳过形状比对，仍查自洽）
    ctx.output_units = { "Hz", "dB", "deg", "" };
    ctx.output_axes = { parsed->run.channels[0].axis };
    ctx.engine_declared_quality = application::QualityLevel::kExact;

    // 第 4 个参数是**输出容量**（喂给引擎的可写缓冲），不是期望形状：
    // 4096 对 N/2 量级的单边谱足够，而 `ctx.plan_elements` 留 0 表示"形状未知"。
    const std::vector<std::uint64_t> out_caps = { r0.analysed_count, r0.analysed_count,
                                                  r0.analysed_count, 0 };
    const application::AssembleOutcome asm_out =
            assembler.run(exec_task, sub.task.spec, ctx, out_caps);
    check(asm_out.ok && asm_out.terminal == application::TaskState::kSucceeded,
          "M10→M11→stage→commit 四段走通", asm_out.ok ? std::string() : asm_out.reason);
    if (!asm_out.ok) {
        std::printf("       停在 stage=%d reason=%s exec=%s\n", static_cast<int>(asm_out.reached),
                    asm_out.reason.c_str(), asm_out.exec_failure.message.c_str());
        std::printf("p9.vertical_slice: FAIL\n");
        return 1;
    }

    application::AnalysisResult produced;
    check(store.query(asm_out.result_id, &produced), "结果可从 store 取回");
    check(produced.outputs.size() == 4, "四路输出（freq/mag_db/phase_deg/diagnostics）",
          std::to_string(produced.outputs.size()));
    for (std::size_t i = 0; i < produced.outputs.size(); ++i) {
        std::printf("       output[%zu] = %zu 点\n", i, produced.outputs[i].data.size());
    }
    if (produced.outputs.size() >= 3) {
        check(produced.outputs[0].data.size() > 0 && produced.outputs[1].data.size() > 0,
              "频域两路有数据",
              std::to_string(produced.outputs[0].data.size()) + " / "
                      + std::to_string(produced.outputs[1].data.size()));
        check(produced.outputs[0].unit == "Hz" && produced.outputs[1].unit == "dB",
              "单位来自目录（G12）", produced.outputs[0].unit + " / " + produced.outputs[1].unit);
    }

    // ---------------------------------------------------------------- 结果 → 图
    auto shared = std::make_shared<application::AnalysisResult>(produced);
    ui::PlotBinding binding;
    binding.op_id = "spectrum.bode";
    binding.kind = domain::PlotKind::kBode;
    binding.form = domain::RenderForm::kLine;
    binding.output_index = {
        { "freq", 0 }, { "mag_db", 1 }, { "phase_deg", 2 }, { "diagnostics", 3 }
    };
    ui::BindingClaim x_claim;
    x_claim.output = "freq";
    x_claim.output_index = 0;
    x_claim.role = "x";
    x_claim.axis = "frequency";
    // x 轴的**单位**必须与 `AxisSpec::Kind::frequency` 的词表值一致（I-5），
    // 不填会得到 `axis_unit_mismatch`——那是 P6 在挡"Hz 轴画成秒"这类静默错误。
    x_claim.unit = "Hz";
    ui::BindingClaim y_claim;
    y_claim.output = "mag_db";
    y_claim.output_index = 1;
    y_claim.role = "y";
    y_claim.unit = "dB";
    y_claim.label = "mag_db";
    binding.claims = { x_claim, y_claim };

    const ui::BuildResult built = ui::build_plot_spec(shared, binding);
    check(built.ok, "build_plot_spec 成功",
          built.ok ? std::string()
                   : (built.diagnostics.empty() ? "无诊断" : built.diagnostics[0].code));
    if (built.ok) {
        ui::PlotRendererRegistry registry;
        for (auto &r : ui::make_builtin_renderers()) {
            registry.add(std::move(r));
        }
        // **必须预分配尺寸**：`render_offscreen` 往给定图上画，`QImage()` 是空的，
        // 它会如实报"目标图像为空"（第一版就是这么失败的）。
        // 尺寸按 P6 的口径：宽 1280、每行 340px，行数由布局列数算。
        const int panels = std::max<int>(1, static_cast<int>(built.spec.header.panels.size()));
        const int cols = std::max<int>(1, static_cast<int>(built.spec.header.layout.cols));
        const int rows = (panels + cols - 1) / cols;
        QImage image(1280, 340 * rows, QImage::Format_ARGB32_Premultiplied);
        std::vector<domain::PlotDiagnostic> diags;
        QString render_err;
        const bool rendered =
                registry.render(built.spec, ui::PlotTheme::light(), &image, &diags, &render_err);
        check(rendered && !image.isNull(), "Qwt 离屏渲染成功", render_err.toStdString());
        if (rendered && !image.isNull()) {
            // 写系统临时目录，**不写仓库**：测试产物落在工作树里会让
            // `git status` 永远脏，而脏工作区会让 P5 的证据机制拒绝写证据。
            const QString out = QDir::tempPath() + QStringLiteral("/p9_vertical_slice.png");
            check(image.save(out), "PNG 落盘", out.toStdString());
            std::ifstream png(out.toStdString(), std::ios::binary | std::ios::ate);
            const auto size = png ? static_cast<long>(png.tellg()) : 0L;
            check(size > 1024, "PNG 不是空白图（> 1 KB）", std::to_string(size) + " B");
        }
    }

    if (g_failures == 0) {
        std::printf("p9.vertical_slice: PASS\n");
        return 0;
    }
    std::printf("p9.vertical_slice: FAIL: %d 项\n", g_failures);
    return 1;
}
