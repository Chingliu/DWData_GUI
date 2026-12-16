// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 端到端重启恢复（P7-A2.5-5 / T-STORE-038，也是 A2.5-3 的验收锚点）
//
// ## 为什么是**两个可执行文件**（同一份源码，两个编译定义）
//
// "重启后还在"这句话，只有换一个进程才算验过。同一进程里 `query()` 读回来只能
// 证明"连接/缓存还能用"，证明不了"数据落了盘"。所以：
//
//   * `p7.restart_write`：真 `.dxd` → 解析 → 跑 `spectrum.bode` → 落库 → 退出；
//   * `p7.restart_read` ：**新进程**打开同一个结果目录 → 查库 → 载荷逐值比对。
//
// 为什么不是"一个可执行文件、两个 ctest 名字"：证据目录名、ctest 名、`DVA_TEST_ID`
// 必须是同一个字符串（`evidence.h` 的头注释，P5-S1-09 的纪律）。一个 exe 只有一个
// 编译期 `DVA_TEST_ID`，所以拆成两个 target，用 `DVA_PHASE_WRITE` 选入口。
//
// ## 判据里为什么必须有 `SELECT COUNT(*) FROM results` 前后差 1
//
// 设计 §11 A2.5 的原话：**不接受"commit 返回 true"当证据**。`ON CONFLICT DO NOTHING`
// 在撞主键时也返回成功，而库里一行没多——旧系统 L10 就是"界面说保存成功、重启后没有"。
// 数行数是唯一能把它照出来的判据。
//
// ## 第二条容易漏的：`results.run_id` 必须非空
//
// `SqliteResultStore::commit` 在库里没有这条 run 时**把 run_id 写成 NULL**
// （不伪造 run 行，见其 564 行）。于是"结果存下了、但没有来源文件"看起来完全正常：
// 行数对、载荷对、页面能显示。这条断言把"运行历史没接线"钉在这里。
//
// ## 环境
//
// 需要 `io.dxd` / `engine.m2c` 插件、`ops/catalog.json` 与 `../data/my_data_zhongjian.dxd`。
// 缺任何一项记 `skipped=1` 并返回 **77**（ctest 的 `SKIP_RETURN_CODE`；not_run 不是 pass）。
//
// ## DVA_MUTATION
//
//   * 把 `repo.set_on_added(...)` 删掉 → "runs 表 1 行" 与 "results.run_id 指向刚登记的那条 run" 同时红；
//   * 把 `boot->ids()` 换回 `InMemoryIdSource`（第二段进程重新从 0 开始）→
//     `commit` 撞主键、`ON CONFLICT DO NOTHING` 返回成功 → "重启后 results 仍是 1 行" 红（行数没多）；
//   * 把 `store::recover()` 从 bootstrap 删掉 → 与本用例无关（`p7.store_bootstrap` 覆盖），
//     这里不重复钉。

#include "adapters/engine_facade.h"
#include "adapters/op_catalog.h"
#include "adapters/reader.h"
#include "adapters/sqlite_result_query.h"
#include "store_bootstrap.h"

#include "dva/application/AnalysisService.h"
#include "dva/application/ExecutionBackend.h"
#include "dva/application/IngestionService.h"
#include "dva/application/Resource.h"
#include "dva/application/ResultAssembler.h"
#include "dva/application/RunRepository.h"
#include "dva/application/Scheduler.h"
#include "dva/application/TaskManager.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DirectoryProbe.h"

#include "dva/bridge/PluginHost.h"
#include "dva/domain/AnalysisTask.h"
#include "dva/store/Schema.h"

#include "evidence.h"
#include "plugin_paths.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

dva::test::Evidence evidence(DVA_TEST_ID);

int g_failures = 0;
int g_assertions = 0;

void check(bool ok, const char *what, const std::string &detail = std::string())
{
    evidence.add_assertions(1);
    ++g_assertions;
    if (ok) {
        std::printf("  [ok]   %s\n", what);
        return;
    }
    ++g_failures;
    std::printf("  [FAIL] %s%s%s\n", what, detail.empty() ? "" : " — ", detail.c_str());
}

/// `Scheduler` 的构造要一个 runner，但本用例**不启动派发线程**（执行由这里显式驱动，
/// 与 `tests/p9/vertical_slice.cpp` 同一条缝）。
class NoopRunner final : public dva::application::ITaskRunner
{
public:
    dva::application::RunnerOutcome run(const dva::application::ExecutionTask &) override
    {
        return dva::application::RunnerOutcome{};
    }
};

std::string read_file(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return {};
    }
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

/// 插件产物路径由 CMake 注入完整文件名（见 `tests/plugin_paths.h`）。
///
/// 原先按 `build-p9/ | build/ | build-ui/` × `Release/ | Debug/` 拼 `.dll`，
/// 那既绑定了构建树名，也绑定了多配置生成器的目录形状；麒麟上一条都命中不了，
/// 于是两条重启用例一起 SKIP。
std::string find_plugin(const char *dir, const char *target)
{
    return dva_test::find_plugin(dir, target);
}

std::string find_sample(std::string *note = nullptr)
{
    // 与 p9 同一份实现（`tests/plugin_paths.h`）：候选表、LFS 指针识别都在那里。
    // 指针文件存在但**不是样本**——2026-11-07 CI 上因此从 SKIP 变成 FAIL。
    return dva_test::find_sample(note);
}

/// 单值查询。`sql` 必须恰好返回一行一列。
std::int64_t scalar(dva::store::Database &db, const std::string &sql, bool *ok = nullptr)
{
    dva::store::StoreError err;
    auto stmt = db.prepare(sql, &err);
    if (!stmt) {
        if (ok != nullptr) {
            *ok = false;
        }
        return -1;
    }
    const bool row = stmt->step(&err);
    if (ok != nullptr) {
        *ok = row && err.ok();
    }
    return row ? stmt->column_int64(0) : -1;
}

/// 期望文件：`DVAEXP01` + 输出数 + `result_id` + 每路 `(点数, 原始 double…)`。
///
/// **存原始字节而不是文本**：文本要定格式（`%.17g` 是最短往返，但 `-0.0` 与 `0.0`
/// 会打印成同一个 `0`），而这条判据要的是"逐值相等"，不是"看起来相等"。
bool write_expect(const std::string &path, const std::vector<dva::application::OutputDesc> &outs,
                  std::int64_t result_id)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return false;
    }
    out.write("DVAEXP01", 8);
    const std::int64_t n_out = static_cast<std::int64_t>(outs.size());
    out.write(reinterpret_cast<const char *>(&n_out), sizeof(n_out));
    out.write(reinterpret_cast<const char *>(&result_id), sizeof(result_id));
    for (const dva::application::OutputDesc &o : outs) {
        const std::uint64_t n = o.data.size();
        out.write(reinterpret_cast<const char *>(&n), sizeof(n));
        if (n > 0) {
            out.write(reinterpret_cast<const char *>(o.data.data()),
                      static_cast<std::streamsize>(n * sizeof(double)));
        }
    }
    return out.good();
}

struct Expect
{
    bool ok = false;
    std::int64_t result_id = 0;
    std::vector<std::vector<double>> outputs;
};

Expect read_expect(const std::string &path)
{
    Expect e;
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return e;
    }
    char magic[8] = { 0 };
    in.read(magic, 8);
    if (std::strncmp(magic, "DVAEXP01", 8) != 0) {
        return e;
    }
    std::int64_t n_out = 0;
    in.read(reinterpret_cast<char *>(&n_out), sizeof(n_out));
    in.read(reinterpret_cast<char *>(&e.result_id), sizeof(e.result_id));
    if (n_out < 0 || n_out > 64) {
        return e;
    }
    for (std::int64_t i = 0; i < n_out; ++i) {
        std::uint64_t n = 0;
        in.read(reinterpret_cast<char *>(&n), sizeof(n));
        if (n > (1ULL << 26)) {
            return e;
        }
        std::vector<double> v(n);
        if (n > 0) {
            in.read(reinterpret_cast<char *>(v.data()),
                    static_cast<std::streamsize>(n * sizeof(double)));
        }
        e.outputs.push_back(std::move(v));
    }
    e.ok = in.good() || in.eof();
    return e;
}

/// 插件 + 目录。缺环境返回 false（调用方记 skipped 并返回 77）。
bool load_environment(dva::bridge::plugin_host &host, dva::app::OpCatalogAdapter &catalog,
                      std::string *sample)
{
    const std::string io_plugin = find_plugin("io.dxd", "dva_io_dxd");
    const std::string engine_plugin = find_plugin("engine.m2c", "dva_engine_m2c");
    std::string sample_note;
    *sample = find_sample(&sample_note);
    if (sample->empty() || io_plugin.empty() || engine_plugin.empty()) {
        std::printf("SKIP: 缺样本或插件（sample='%s' io='%s' engine='%s'）\n", sample->c_str(),
                    io_plugin.c_str(), engine_plugin.c_str());
        if (!sample_note.empty()) {
            std::printf("      样本原因：%s\n", sample_note.c_str());
        }
        return false;
    }
    if (!host.load(io_plugin).ok) {
        std::printf("SKIP: io.dxd 加载失败\n");
        return false;
    }
    const dva::bridge::manifest_result m =
            dva::bridge::load_manifest("plugins/engine.m2c/engine.m2c.manifest.json");
    if (!m.ok) {
        std::printf("SKIP: engine manifest 解析失败：%s\n", m.message.c_str());
        return false;
    }
    dva::bridge::manifest decl = m.value;
    decl.library_path = engine_plugin;
    if (!host.load(decl).ok) {
        std::printf("SKIP: engine.m2c 加载失败\n");
        return false;
    }
    std::string err;
    const std::string text = read_file("ops/catalog.json");
    if (text.empty() || !catalog.load(text, &err)) {
        std::printf("SKIP: 目录加载失败：%s\n", err.c_str());
        return false;
    }
    return true;
}

/// 引擎插件在、样本也在，但**没有分析能力**（CI 用 `-DDVA_M2C_ROOT=`，
/// `engine.m2c` 的分析算子一律返回 UNSUPPORTED）。
///
/// 抽成一个函数是因为**两段都要判**：write 段若无此判据会红在
/// `[FAIL] 执行 → 组装 → 落库 — unsupported`；read 段若无则会红在
/// "读不到第一段写出的期望文件"（write 根本没写）。同一件环境缺失给出两种结论，
/// 排错的人要同时看两条用例才能拼出真相。
///
/// **不在这里复刻判据**：这里判不了。
///
/// 试过两条路，都不成立（2026-11-07 CI 实测）：
///
///   * `facade.available()` / `catalog.has_backend()`：没链接 m2c 时
///     `engine.m2c` 插件照样加载成功、状态 `ready`，目录里的 `impl` 照样
///     映射到它，两个谓词都返回真——真正返回 UNSUPPORTED 的是**执行期**。
///     结果：write 段跳过，read 段照旧 FAIL。
///   * 在这里新建一套 host/catalog 再真跑一次：能判，但要为第二段重建整个
///     插件宿主，代价与"直接读 write 段留下的结论"不成比例，而且**判据又有了
///     第二份实现**——两份迟早分叉。
///
/// 现在改为**由 write 段留标记**（`<expect>.skipped`）：write 段是全流程里唯一
/// 真跑过分析的地方，它的结论就是唯一事实源；read 段读标记即可。标记文件与
/// 期望文件同一目录、同一前缀，不会与别的用例串。
std::string skip_marker_path(const std::string &expect_path)
{
    return expect_path + ".skipped";
}

// ------------------------------------------------------------------ write 段

// 位级判据（T0）：比较 IEEE-754 位模式，不是数值相等——NaN 载荷与 -0.0 都要算
// "不一致"。x86-64/ARM64 上 double 无填充位，memcmp 安全。
// 只有 read 相位引用它（write 相位的可执行里它就是 unused，见 phase_write 同款注释）。
[[maybe_unused]] bool same_bits(double a, double b)
{
    // NOLINTNEXTLINE(bugprone-suspicious-memory-comparison)：诊断锚在 memcmp 调用行
    return std::memcmp(&a, &b, sizeof(double)) == 0;
}

// 该文件编译两遍（write / read 两个可执行，靠 DVA_PHASE_READ 区分相位）：
// 本相位的函数在另一个可执行里就是 "defined but not used"——平台条件代码同理。
[[maybe_unused]] int phase_write(const std::string &result_dir, const std::string &expect_path)
{
    std::printf("== p7.restart_write（第一段：真 .dxd → 落库 → 退出）\n");

    dva::bridge::plugin_host host;
    dva::app::OpCatalogAdapter catalog;
    std::string sample;
    if (!load_environment(host, catalog, &sample)) {
        evidence.add_skipped(1);
        evidence.set_failures(0);
        evidence.finish();
        return 77;
    }
    dva::app::EngineFacadeAdapter facade(host, catalog);
    catalog.set_engine_available(
            [&facade](const std::string &id) { return facade.available(id, nullptr); });

    // **引擎没链接 m2c 时必须 SKIP，不能 FAIL**。
    //
    // CI（`product-gates.yml`）刻意传 `-DDVA_M2C_ROOT=`，于是 `engine.m2c` 的分析
    // 算子一律返回 UNSUPPORTED——那是设计好的降级，不是缺陷。但在 2026-11-07 之前
    // 这条用例会在更早的地方（找不到插件/样本）就 SKIP 掉，所以没人发现它其实
    // 只判了"能不能跑到组装"：一旦 dxd 链路通了，这里就报
    // `[FAIL] 执行 → 组装 → 落库 — unsupported`。
    //
    // 与 `load_environment` 同一个口径：缺能力 → 77（SKIP）+ 记账，不写 Passed。
    //
    // 这里**不能**用 `facade.available()` / `catalog.has_backend()` 判：
    // 没链接 m2c 时插件照样 ready、目录里照样有 spectrum.bode 的 impl，
    // 真正返回 UNSUPPORTED 的是执行期。所以判据取执行结果（见下面 `asm_out`）。
    // 一旦判定缺能力，**同时写出标记文件**给 read 段（见 `skip_marker_path`）。

    // 每次都从空目录开始：这样"库不存在 → 建库 + 迁移"这条判据才真的被执行。
    // 顺带删掉上一轮可能留下的 skip 标记：否则本轮明明能跑通，read 段却会
    // 读到上一轮的旧标记而跳过——"绿得不明不白"和"红得不明不白"一样糟。
    std::error_code ec;
    fs::remove_all(fs::u8path(result_dir), ec);
    std::remove(skip_marker_path(expect_path).c_str());

    dva::app::StoreBootstrapReport report;
    std::unique_ptr<dva::app::StoreBootstrap> boot =
            dva::app::StoreBootstrap::open(result_dir, &report);
    check(boot != nullptr, "结果库打开", report.code + " / " + report.detail);
    if (boot == nullptr) {
        evidence.set_failures(g_failures);
        evidence.finish();
        return 1;
    }
    check(report.created, "首次启动：库不存在 → 新建");
    check(report.to_version == dva::store::results_schema_version(), "迁移到最新版本",
          std::to_string(report.to_version));
    check(report.recovery_ok, "启动恢复无错误", report.recovery_detail);
    check(fs::exists(fs::u8path(report.db_path)), "库文件在结果目录下");
    // D-1/DEV-037：结果目录里不许出现系统库（两库不混）。
    check(!fs::exists(fs::u8path(result_dir) / "config" / "dva.db"),
          "结果目录里没有系统库（两库不混）");

    dva::application::ResourceLedger ledger(1ULL << 31);
    dva::application::SteadyClock clock;

    // 存储与 id 源**都**来自同一个 bootstrap：这是 A2.5-3 的顺序纪律
    // （先换 store 再换 id 源会让第二次启动撞主键）。
    dva::application::IResultStore &store = boot->results();
    dva::application::TaskManager tasks(ledger, clock, store);
    dva::application::InMemoryRunRepository repo;

    // 运行历史接线：与 `main.cpp` 完全同一条路（入仓钩子 → `record()`）。
    dva::app::SqliteRunHistory *history = &boot->runs();
    repo.set_on_added([history, &repo](dva::application::TestRunId id) {
        const dva::application::ParsedRun *parsed = repo.find_parsed(id);
        if (parsed == nullptr) {
            return;
        }
        std::string err;
        if (!history->record(*parsed, &err)) {
            std::printf("  [FAIL] 运行历史登记失败：%s\n", err.c_str());
            ++g_failures;
        }
    });

    std::string why;
    auto factory = dva::app::PluginReaderFactory::from_host(host, &why);
    check(factory != nullptr, "读取工厂可用", why);
    if (factory == nullptr) {
        evidence.set_failures(g_failures);
        evidence.finish();
        return 1;
    }
    dva::application::NativeDirectoryProbe probe;
    dva::application::IngestionService ingestion(*factory, probe, ledger, clock, boot->ids());

    dva::application::FileStat st;
    std::string stat_err;
    if (!probe.stat_file(sample, &st, &stat_err)) {
        std::printf("  [FAIL] stat 真文件：%s\n", stat_err.c_str());
        ++g_failures;
        evidence.set_failures(g_failures);
        evidence.finish();
        return 1;
    }
    dva::application::FileIdentity identity;
    identity.key.canonical_path = sample;
    identity.key.stable_source_id = "run:p7-restart";
    identity.key.size = st.size;
    identity.key.mtime_unix_ns = st.mtime_unix_ns;
    identity.frozen_at_unix_ns = st.mtime_unix_ns;

    dva::application::IngestOutcome ing = ingestion.ingest(identity);
    check(ing.ok, "解析真实 .dxd", ing.ok ? std::string() : ing.failure.message_zh);
    if (!ing.ok) {
        evidence.set_failures(g_failures);
        evidence.finish();
        return 1;
    }
    const dva::application::TestRunId run_id = ing.run.run_id;
    check(run_id != 0, "run_id 来自库上的序列（不是 0）");

    const dva::application::TestRunId added = repo.add(std::move(ing.run));
    check(added == run_id, "数据集入仓", std::to_string(added));

    // 入仓钩子应该在**这次 add 里**已经登记完；这里直接数行，不看返回值。
    check(scalar(boot->db(), "SELECT COUNT(*) FROM runs") == 1, "runs 表 1 行");
    check(scalar(boot->db(), "SELECT COUNT(*) FROM files") == 1, "files 表 1 行（源文件台账）");
    const std::int64_t channels = scalar(boot->db(), "SELECT COUNT(*) FROM channels");
    check(channels == 4, "channels 表 4 行（真文件 4 路）", std::to_string(channels));

    const dva::application::ParsedRun *parsed = repo.find_parsed(run_id);
    check(parsed != nullptr, "能取回解析结果");
    if (parsed == nullptr) {
        evidence.set_failures(g_failures);
        evidence.finish();
        return 1;
    }

    NoopRunner runner;
    dva::application::Scheduler scheduler(tasks, clock, runner, nullptr);
    dva::application::AnalysisService analysis(repo, catalog, tasks, scheduler, ledger, clock,
                                               nullptr, nullptr);

    // 提交**之前**的行数：这条与下面的 `== 1` 合起来才是"前后差 1"。
    // 只看"提交后是 1"会漏掉"本来就有 1 行"的情形（第二次启动时正是如此）。
    check(scalar(boot->db(), "SELECT COUNT(*) FROM results") == 0, "提交前 results 0 行");

    dva::application::AnalysisRequest req;
    dva::application::InputRef in;
    in.run = run_id;
    in.channel = 0;
    in.start = 0;
    in.count = 4096;
    req.inputs.push_back(in);
    req.operator_id = "spectrum.bode";
    req.options.input_policy = dva::application::InputPolicy::kRejectIfExceeds;

    const dva::application::SubmitOutcome sub =
            analysis.submit(req, dva::application::TaskClass::kInteractive);
    check(sub.ok, "提交 spectrum.bode",
          sub.ok ? std::string() : sub.error.code + " / " + sub.error.message_zh);
    if (!sub.ok) {
        evidence.set_failures(g_failures);
        evidence.finish();
        return 1;
    }
    check(tasks.start(sub.task.tid), "任务推进到 Running");

    const dva::application::InputRange &r0 = sub.task.ranges[0];
    const std::vector<double> &ch0 = parsed->samples.at(0);
    dva::application::ExecutionTask exec_task;
    exec_task.tid = sub.task.tid;
    exec_task.op_id = sub.task.spec.op_id;
    exec_task.engine_id = "org.dva.engine.m2c";
    exec_task.expected_output_count = sub.task.spec.output_count;
    exec_task.inputs.push_back(std::vector<double>(
            ch0.begin() + static_cast<std::ptrdiff_t>(r0.start),
            ch0.begin() + static_cast<std::ptrdiff_t>(r0.start + r0.analysed_count)));
    const double fs_hz = parsed->run.channels[0].axis.uniform.sample_rate_hz;
    exec_task.parameters.emplace("fs", dva::domain::ParamValue::make_f64(fs_hz));
    exec_task.parameters.emplace(
            "n", dva::domain::ParamValue::make_f64(static_cast<double>(r0.analysed_count)));

    dva::application::ExecutionBackend backend(facade, &clock, nullptr, nullptr);
    dva::application::ResultAssembler assembler(backend, tasks, clock, boot->ids(), nullptr);

    dva::application::ValidationContext ctx;
    ctx.tid = sub.task.tid;
    ctx.test_run_id = run_id;
    ctx.channel_id = 0;
    ctx.input_source = "run:p7-restart/ch:0";
    ctx.ranges = sub.task.ranges;
    ctx.op_id = sub.task.spec.op_id;
    ctx.op_version = catalog.find("spectrum.bode")->algorithm_version;
    ctx.engine_id = exec_task.engine_id;
    ctx.engine_version = "0.1.0-p4";
    ctx.expected_output_count = sub.task.spec.output_count;
    ctx.plan_elements = { 0, 0, 0, 0 };
    ctx.output_units = { "Hz", "dB", "deg", "" };
    ctx.output_axes = { parsed->run.channels[0].axis };
    ctx.engine_declared_quality = dva::application::QualityLevel::kExact;

    const std::vector<std::uint64_t> caps = { r0.analysed_count, r0.analysed_count,
                                              r0.analysed_count, 0 };
    const dva::application::AssembleOutcome asm_out =
            assembler.run(exec_task, sub.task.spec, ctx, caps);
    // 引擎**没编进分析能力**时这里是 `unsupported`（CI 的 `-DDVA_M2C_ROOT=`）。
    // 那是环境缺能力，不是产品缺陷——与缺插件/缺样本同一档，记 77 而不是红。
    // 判据用 reason **精确匹配** `unsupported`：其他失败（超时、输出数不符）
    // 仍要红，不能被这条吞掉。
    if (!asm_out.ok && asm_out.reason == "unsupported") {
        std::printf("SKIP: engine.m2c 的分析算子不可用（%s）——多半是没链接 m2c\n",
                    asm_out.reason.c_str());
        // 留标记给 read 段：它必须给出同样的结论，否则"同一件环境缺失"
        // 在两条用例里变成 SKIP + FAIL 两种红（2026-11-07 CI 实测）。
        std::ofstream mark(skip_marker_path(expect_path));
        mark << "engine has no analysis backend\n";
        mark.close();
        evidence.add_skipped(1);
        evidence.set_failures(0);
        evidence.finish();
        return 77;
    }
    check(asm_out.ok && asm_out.terminal == dva::application::TaskState::kSucceeded,
          "执行 → 组装 → 落库", asm_out.reason);
    if (!asm_out.ok) {
        evidence.set_failures(g_failures);
        evidence.finish();
        return 1;
    }

    // ---- 这一段的全部意义：库里真的多了一行 ----
    check(scalar(boot->db(), "SELECT COUNT(*) FROM results") == 1,
          "results 表 1 行（不是「commit 返回 true」）");
    check(scalar(boot->db(), "SELECT COUNT(*) FROM result_outputs") == 4, "result_outputs 表 4 行");

    // run_id 必须非空：为空说明运行历史没接线，结果是"无来源文件"的孤儿行。
    bool ok = false;
    const std::int64_t stored_run = scalar(boot->db(), "SELECT run_id FROM results", &ok);
    check(ok && stored_run == static_cast<std::int64_t>(run_id),
          "results.run_id 指向刚登记的那条 run", std::to_string(stored_run));

    // 载荷落盘：`payloads/<result_id>/<output_id>.dvpy`（**递归数**——顶层只有
    // 一个以 result_id 命名的目录，非递归会数成 0）。
    const fs::path payload_dir = fs::u8path(result_dir) / "payloads";
    std::size_t payload_files = 0;
    if (fs::is_directory(payload_dir, ec)) {
        for (const auto &entry : fs::recursive_directory_iterator(payload_dir, ec)) {
            if (entry.is_regular_file()) {
                ++payload_files;
            }
        }
    }
    check(payload_files == 3, "载荷落到 payloads/<result_id>/（3 个 .dvpy：3 路非空输出）",
          std::to_string(payload_files) + " 个文件");

    dva::application::AnalysisResult readback;
    check(store.query(asm_out.result_id, &readback), "同进程内 query 读回");
    check(readback.outputs.size() == 4, "读回 4 路输出", std::to_string(readback.outputs.size()));
    check(write_expect(expect_path, readback.outputs, static_cast<std::int64_t>(asm_out.result_id)),
          "写出期望文件（供第二段逐值比对）");

    // ---- 第二次打开同一个库：id 必须从库里接着走 ----
    //
    // 这条专钉旧系统 L10：进程内计数器第二次启动从 0 起，`result_id` 撞已有主键，
    // 而 `commit` 是 `ON CONFLICT DO NOTHING` → **返回成功、库里 0 行、UI 说保存成功**。
    // 换回 `InMemoryIdSource` 时这两条会红（返回 1 而不是上一条之后）。
    {
        dva::app::StoreBootstrapReport again;
        std::unique_ptr<dva::app::StoreBootstrap> boot2 =
                dva::app::StoreBootstrap::open(result_dir, &again);
        check(boot2 != nullptr && !again.created, "第二次打开：库已存在（不是新建）");
        if (boot2 != nullptr) {
            const dva::application::ResultId next_result = boot2->ids().next_result();
            check(next_result > asm_out.result_id,
                  "第二次打开后 next_result 仍在上一条之后（id 跨进程持久）",
                  std::to_string(next_result) + " vs " + std::to_string(asm_out.result_id));
            const dva::application::TestRunId next_run = boot2->ids().next_run();
            check(next_run > run_id, "第二次打开后 next_run 仍在已登记的 run 之后",
                  std::to_string(next_run) + " vs " + std::to_string(run_id));
        }
    }

    evidence.set_failures(g_failures);
    evidence.finish();
    if (g_failures != 0) {
        std::printf("p7.restart_write: FAIL: %d / %d 条\n", g_failures, g_assertions);
        return 1;
    }
    std::printf("p7.restart_write: PASS（%d 条断言；result_id=%s，run_id=%s）\n", g_assertions,
                std::to_string(asm_out.result_id).c_str(), std::to_string(run_id).c_str());
    return 0;
}

// ------------------------------------------------------------------- read 段

[[maybe_unused]] int phase_read(const std::string &result_dir, const std::string &expect_path)
{
    std::printf("== p7.restart_read（第二段：新进程打开同一目录）\n");

    // 第一段的**跳过判据**必须在这里原样复刻：缺样本/插件时 write 段返回 77
    // （Skipped），期望文件根本不会存在——read 若把这当失败，CI 的无头环境就把
    // "环境缺"和"真回归"混成同一种红。环境齐备而期望文件不在，才是 write 真坏了。
    //
    // **两条判据都要复刻，不能只复刻一条**：2026-11-07 给 write 段加了"引擎没有
    // 分析能力 → SKIP"（CI 用 `-DDVA_M2C_ROOT=`），但漏了这一段的对应判据，于是
    // write 跳过、read 报"读不到期望文件"——明明是同一次环境缺失，两条用例给出
    // 两种结论。判据增删时，两段必须一起改。
    {
        dva::bridge::plugin_host probe;
        dva::app::OpCatalogAdapter probe_catalog;
        std::string sample;
        if (!load_environment(probe, probe_catalog, &sample)) {
            evidence.add_skipped(1);
            evidence.set_failures(0);
            evidence.finish();
            return 77;
        }
    }
    // write 段判"引擎缺能力"时留下的标记。读它而不是自己再判一遍——判据只能有
    // 一份实现，否则两段迟早对同一件环境给两种结论（这正是 2026-11-07 的形态）。
    if (std::ifstream(skip_marker_path(expect_path)).good()) {
        std::printf("SKIP: 第一段已判定引擎无分析能力（多半是没链接 m2c）\n");
        evidence.add_skipped(1);
        evidence.set_failures(0);
        evidence.finish();
        return 77;
    }

    const Expect expect = read_expect(expect_path);
    check(expect.ok, "读到第一段写出的期望文件", expect_path);
    if (!expect.ok) {
        std::printf("p7.restart_read: 先跑 p7.restart_write（本用例是跨进程的第二段）\n");
        evidence.set_failures(g_failures);
        evidence.finish();
        return 1;
    }

    dva::app::StoreBootstrapReport report;
    std::unique_ptr<dva::app::StoreBootstrap> boot =
            dva::app::StoreBootstrap::open(result_dir, &report);
    check(boot != nullptr, "新进程打开结果库", report.code + " / " + report.detail);
    if (boot == nullptr) {
        evidence.set_failures(g_failures);
        evidence.finish();
        return 1;
    }
    check(!report.created, "库是已存在的（不是新建的空库）");
    check(report.from_version == dva::store::results_schema_version()
                  && report.to_version == dva::store::results_schema_version(),
          "版本已是最新（没有重复迁移）");
    check(report.recovery_ok, "启动恢复无错误", report.recovery_detail);

    // 数行数，**不是**"能打开就算"。
    check(scalar(boot->db(), "SELECT COUNT(*) FROM results") == 1, "重启后 results 仍是 1 行");
    check(scalar(boot->db(), "SELECT COUNT(*) FROM runs") == 1, "重启后 runs 仍是 1 行");

    // 结果页的数据源：`SqliteResultQuery`（`SqliteResultCatalog` 只是它的字段映射）。
    dva::app::SqliteResultQuery query(boot->db());
    const dva::application::ResultQueryPage page =
            query.list(dva::application::ResultFilter{}, "", 50);
    check(page.error.kind == dva::application::FileQueryError::Kind::kNone, "结果页查询无错误",
          page.error.code + " / " + page.error.detail);
    check(page.rows.size() == 1, "结果页看到 1 条", std::to_string(page.rows.size()));
    if (page.rows.size() == 1) {
        const dva::application::ResultRow &row = page.rows.front();
        check(row.id == static_cast<dva::application::ResultId>(expect.result_id),
              "行 id 与第一段一致");
        check(row.op_id == "spectrum.bode", "行 op_id 正确", row.op_id);
        check(row.run_id != 0, "行仍带着 run（来源文件没丢）", std::to_string(row.run_id));
        check(!row.payload_missing, "行没被标成「载荷缺失」");
    }

    // 载荷逐值相等：`query()` 要重新从 `payloads/` 里读 `.dvpy`。
    dva::application::AnalysisResult r;
    check(boot->results().query(static_cast<dva::application::ResultId>(expect.result_id), &r),
          "载荷从盘上读回");
    check(r.outputs.size() == expect.outputs.size(), "输出路数一致",
          std::to_string(r.outputs.size()) + " vs " + std::to_string(expect.outputs.size()));

    std::size_t compared = 0;
    bool identical = r.outputs.size() == expect.outputs.size();
    for (std::size_t i = 0; identical && i < r.outputs.size(); ++i) {
        if (r.outputs[i].data.size() != expect.outputs[i].size()) {
            identical = false;
            std::printf("       output[%zu] 点数不一致：%zu vs %zu\n", i, r.outputs[i].data.size(),
                        expect.outputs[i].size());
            break;
        }
        for (std::size_t k = 0; k < r.outputs[i].data.size(); ++k) {
            if (!same_bits(r.outputs[i].data[k], expect.outputs[i][k])) {
                identical = false;
                std::printf("       output[%zu][%zu] 不一致：%.17g vs %.17g\n", i, k,
                            r.outputs[i].data[k], expect.outputs[i][k]);
                break;
            }
        }
        compared += r.outputs[i].data.size();
    }
    check(identical, "载荷逐值相等（按 double 原始字节比对）", std::to_string(compared) + " 个值");

    // 运行元数据也能在新进程里查到（`runs` 是 `ParsedRun` 的墓碑）。
    const auto meta = boot->runs().find_meta(static_cast<dva::application::TestRunId>(1));
    check(meta.has_value(), "find_meta 在新进程里能查到");
    if (meta.has_value()) {
        check(meta->channel_count == 4, "元数据里通道数 4", std::to_string(meta->channel_count));
        check(!meta->source_path.empty(), "元数据带着源文件路径", meta->source_path);
    }

    evidence.set_failures(g_failures);
    evidence.finish();
    if (g_failures != 0) {
        std::printf("p7.restart_read: FAIL: %d / %d 条\n", g_failures, g_assertions);
        return 1;
    }
    std::printf("p7.restart_read: PASS（%d 条断言）\n", g_assertions);
    return 0;
}

} // namespace

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 3) {
        std::printf("用法：%s <结果目录> <期望文件>\n", argv[0]);
        return 1;
    }
#if defined(DVA_PHASE_READ)
    return phase_read(argv[1], argv[2]);
#else
    return phase_write(argv[1], argv[2]);
#endif
}
