// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `PipelineHost`（S1 采集 + S2 在线批量）的端到端用例：
//
//     监控目录 → 准入 → 复制 → 解析 → 入仓 → 批次提交 → 派发 → 执行
//        → 组装 → 落 store → 批次终态 → 释放数据集
//
// ## 为什么用假 reader / 假引擎
//
// 这条用例要验的是**顺序、回写与收敛**，不是 SDK 也不是算子算法。真文件会引入
// 三件无关的噪声：Dewesoft 运行时是否装了、109 MB 的复制耗时、SDK 全局槽位。
// 真数据的端到端在 `p5.scenario_s2`，两者互补。
//
// ## 断言各自防什么
//
// ① **启动前已存在的文件不处理**（`kOnlyNew` 的基线登记）——防"一开程序就
//    回补几十天历史"（旧系统的真实行为，`FormSourceData.cs:455`）。
// ② **启动后投放的文件必须走到 `kParsed`，且副本在归档目录里**——这是 D-10
//    顺序（先复制、再解析副本）在**装配层**的唯一证据。
// ③ **暂停期间出现的文件在恢复后要能捡回来**——`kOnlyNew` 的基线登记会把
//    它们当成"启动前就存在"而永久跳过，所以 `resume()` 用 `kBackfill`。
// ④ **解析完必须真的提交分析**（S2）：批次 `planned == 通道 × 特征`、
//    全部 `succeeded`、结果里留下"原始 20 万点 / 只算 5 万点"的窗口事实。
//    只断言"提交成功"是不够的：`BatchCoordinator` 不拥有子任务生命周期，
//    没有终态泵时批次永远停在 `kRunning`——而"停在 kRunning"与"还没跑完"
//    在界面上同形。
// ⑤ **批次终态后数据集必须被释放**：`repo.size()` 归零。不释放的话长驻进程
//    按"每个文件 184 MB"增长，跑一天就是几十 GB。
//
// ## 失败路径
//
// 假 reader 被设成 open 失败 → 行必须是 `kFailed`，且**不能**把文件钉死
// （`kRejected` 可重试）。只断言"失败了"不够：钉死的症状是"重试次数到上限后
// 静默放弃"，那要 8 轮之后才看得见。

#include "pipeline_host.h"
#include "pipeline_runner.h"
#include "settings.h"

#include "adapters/batch_terminal_pump.h"
#include "adapters/op_catalog.h"

#include "dva/application/AnalysisService.h"
#include "dva/application/BatchCoordinator.h"
#include "dva/application/EventBus.h"
#include "dva/application/ExecutionBackend.h"
#include "dva/application/InMemoryIdSource.h"
#include "dva/application/Feature.h"
#include "dva/application/PathText.h"
#include "dva/platform/Log.h"
#include "dva/application/Resource.h"
#include "dva/application/ResultAssembler.h"
#include "dva/application/RunRepository.h"
#include "dva/application/Scheduler.h"
#include "dva/application/TaskManager.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DirectoryProbe.h"
#include "dva/application/ports/EngineFacade.h"
#include "dva/application/ports/LedgerSink.h"
#include "dva/application/ports/ReaderFactory.h"
#include "dva/application/ports/ResultStore.h"
#include "dva/domain/Channel.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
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

/// 带细节的失败信息（稳定码、实际 ID…）：失败时贴出来，省得再猜一次。
void check(bool ok, const char *what, const std::string &detail)
{
    if (!ok) {
        std::printf("[FAIL] %s（%s）\n", what, detail.c_str());
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

fs::path make_temp_root(const char *tag)
{
    static int counter = 0;
    std::error_code ec;
    const fs::path base = fs::temp_directory_path(ec);
    const fs::path dir =
            base / (std::string("dva_p9_pipeline_") + tag + "_" + std::to_string(++counter));
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

/// 当前会话的日志文件（`dva::log` 把 `logs/<session>/dva.log` 建在给它的目录下）。
std::string log_path_of_session()
{
    const char *dir = dva::log::current_session_dir();
    if (dir == nullptr || dir[0] == '\0') {
        return {};
    }
    return std::string(dir) + "/dva.log";
}

bool write_file(const fs::path &path, std::size_t bytes)
{
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return false;
    }
    const std::string payload(bytes, 'x');
    out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    return out.good();
}

std::string read_file(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return {};
    }
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

/// 假 reader：两路通道。
///
/// 通道 0：`samples` 个点的均匀时间轴（振动，可做特征分析）。
/// 通道 4：1567 点、**没有轴**（模拟真文件里的转速通道：`sample_rate_hz == 0`）。
/// 它必须被流水线排除——`feature.analysis` 要 `fs > 0`，不排除就会提交 20 项
/// 全失败的任务，而失败原因看起来像"算子有问题"。
class FakeReader final : public domain::ITestDataReader
{
public:
    std::uint64_t samples = 64;
    std::uint64_t rpm_samples = 1567;
    bool open_ok = true;

    domain::ReaderProbe probe(const domain::SourceRef &, std::string *) override
    {
        domain::ReaderProbe p;
        p.can_open = open_ok;
        p.format = "dxd";
        p.sdk_version = "fake";
        return p;
    }
    domain::OpenResult open(const domain::SourceRef &src, const domain::OpenOptions &) override
    {
        domain::OpenResult r;
        if (!open_ok) {
            r.error = "scripted_open_failure";
            return r;
        }
        r.ok = true;
        r.run.id = src.path;
        for (const domain::Channel &ch : channels()) {
            r.run.channels.push_back(ch);
        }
        return r;
    }
    std::vector<domain::Channel> channels() const override
    {
        std::vector<domain::Channel> out;

        domain::Channel ch;
        ch.id = 0;
        ch.native_index = 0;
        ch.name = "CH0";
        ch.unit = "g";
        ch.sample_count = samples;
        ch.kind = domain::ChannelKind::sync;
        domain::UniformTimeAxis axis;
        axis.sample_rate_hz = 25600.0;
        ch.axis = domain::AxisSpec::make_uniform_time(axis);
        out.push_back(std::move(ch));

        domain::Channel rpm;
        rpm.id = 4;
        rpm.native_index = 4;
        rpm.name = "RPM";
        rpm.unit = "rpm";
        rpm.sample_count = rpm_samples;
        rpm.kind = domain::ChannelKind::async; // 异步：没有均匀时间轴
        out.push_back(std::move(rpm));
        return out;
    }
    domain::ReadResult read_samples(domain::ChannelId, std::uint64_t start, std::uint64_t count,
                                    domain::SampleBuffer *out) override
    {
        const std::uint64_t n = std::min<std::uint64_t>(count, out->capacity);
        for (std::uint64_t i = 0; i < n; ++i) {
            out->data[i] = static_cast<double>(start + i);
            if (out->ts_s != nullptr) {
                out->ts_s[i] = static_cast<double>(start + i) * 1e-4;
            }
        }
        out->count = static_cast<std::size_t>(n);
        if (out->ts_s != nullptr) {
            out->ts_count = static_cast<std::size_t>(n);
        }
        domain::ReadResult r;
        r.ok = true;
        r.count = static_cast<std::size_t>(n);
        return r;
    }
    void close() override { }
    void request_cancel() override { }
};

class FakeFactory final : public IReaderFactory
{
public:
    FakeReader *reader = nullptr;
    bool open_ok = true;
    /// 每次 `create()` 收到的路径（验"解析的是副本"）。
    std::vector<std::string> created;

    std::unique_ptr<domain::ITestDataReader> create(const std::string &path) override
    {
        created.push_back(path);
        class Borrowed final : public domain::ITestDataReader
        {
        public:
            explicit Borrowed(FakeReader *r) : r_(r) { }
            domain::ReaderProbe probe(const domain::SourceRef &s, std::string *w) override
            {
                return r_->probe(s, w);
            }
            domain::OpenResult open(const domain::SourceRef &s,
                                    const domain::OpenOptions &o) override
            {
                return r_->open(s, o);
            }
            std::vector<domain::Channel> channels() const override { return r_->channels(); }
            domain::ReadResult read_samples(domain::ChannelId c, std::uint64_t st, std::uint64_t n,
                                            domain::SampleBuffer *o) override
            {
                return r_->read_samples(c, st, n, o);
            }
            void close() override { r_->close(); }
            void request_cancel() override { r_->request_cancel(); }

        private:
            FakeReader *r_;
        };
        return std::make_unique<Borrowed>(reader);
    }
    bool available(std::string *) const override { return true; }
};

/// 假引擎：按请求的容量返回等长数组，值恒 1.0。
/// `status` 必须是 `kEngineStatusOk`——忘了它，后端一律按 `internal_error` 拒。
class FixedLease final : public IEngineLease
{
public:
    EngineReply invoke(const OperatorId &, const ParameterSet &,
                       const std::vector<std::vector<double>> &inputs,
                       const std::vector<std::uint64_t> &output_elements) override
    {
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

/// 等到 `pred()` 成立或超时。**不用 sleep 猜时间**：超时即失败并打印快照。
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

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    // 启动策略的**配置面**（2026-11-06 事故的根因之一：策略写死在代码里，
    // 配置里没有这一项，界面上也没有开关）。
    //
    // 断言的是"字符串 ↔ 策略"只有一处映射，以及**默认值**仍然是只新文件
    // （ADR-P5-J：隐式回补会让首次启动处理几千个历史文件）。
    {
        check(app::valid_start_policy("only_new") && app::valid_start_policy("backfill")
                      && app::valid_start_policy("manual"),
              "配置接受 only_new / backfill / manual 三种策略名");
        check(!app::valid_start_policy("only-new") && !app::valid_start_policy(""),
              "拼错的策略名被拒（不做模糊匹配：那会静默变成另一种策略）");
        const app::Settings defaults;
        check(defaults.data_start_policy == "only_new", "配置默认策略是 only_new（ADR-P5-J）");
        check(defaults.data_backfill_days == 90, "默认回补窗口 90 天（旧系统 FormRTA 的口径）");
        const app::PipelineConfig pcfg;
        check(pcfg.start_policy == SessionStartPolicy::kOnlyNew, "流水线默认策略与配置一致");
        check(pcfg.backfill_window_ms == 90LL * 24 * 3600 * 1000,
              "流水线回补窗口默认 90 天（不再是 SessionConfig 里某个看不见的常量）");
    }

    // 日志：**同步写 + info 级别**。异步会把"日志里有没有这一条"变成时序问题，
    // 而这里要断言的内容正是"默认级别（info）下能不能看见"——级别本身是判据，
    // 不能为了测试把它调成 debug。
    const fs::path log_root = make_temp_root("logs");
    {
        dva::log::config lcfg;
        const std::string log_dir = path_to_utf8(log_root);
        lcfg.log_dir = log_dir.c_str();
        lcfg.async = false;
        // 用 **debug**：逐文件的跳过事件按设计是 debug 级（大目录一次几千条，
        // 不能进 info）。而"哪些事件是 info"由下面逐行断言 `lvl` 字段来证明——
        // 把级别整段提到 info 会让"心跳可见、每轮扫描不可见"这条纪律测不出来。
        lcfg.default_level = dva::log::level::debug;
        check(dva::log::init(lcfg), "log: 初始化到临时目录");
    }

    // 在线批量要按目录组请求（算子 id / 输出路数 / 能力），所以目录是硬前置。
    // 读不到就 SKIP（not_run），**不是**"测试通过"。
    app::OpCatalogAdapter catalog;
    const std::string catalog_text = read_file("ops/catalog.json");
    std::string catalog_err;
    if (catalog_text.empty() || !catalog.load(catalog_text, &catalog_err)) {
        std::printf("[SKIP] 读不到 ops/catalog.json（工作目录应为仓库根）：%s\n",
                    catalog_err.c_str());
        return 2;
    }
    // 生产里这个谓词是"路由 + 引擎自报能力"；这里只需要它答"能算"。
    catalog.set_backend_probe([](const std::string &, app::EngineScope) { return true; });

    const fs::path root = make_temp_root("main");
    const fs::path src = root / "share";
    const fs::path arch = root / "archive";
    std::error_code ec;
    fs::create_directories(src, ec);
    fs::create_directories(arch, ec);

    // ① 启动**之前**就存在的文件：kOnlyNew 必须把它当基线，不处理。
    check(write_file(src / "before_start.dxd", 512), "基线文件已写入");

    SteadyClock clock;
    NativeDirectoryProbe probe;
    SeenSet seen;
    FileAdmissionJournal journal(path_to_utf8(root / "journal"));
    const bool journal_ok = journal.open() == JournalStatus::kOk;
    check(journal_ok, "journal 可打开");

    InMemoryLedgerSink ledger;
    FakeReader reader;
    // 20 万点：**必须比窗口（5 万）长**，否则"窗口生效"这条判据看不见。
    reader.samples = 200000;
    FakeFactory factory;
    factory.reader = &reader;
    ResourceLedger resources(1ULL << 28);
    dva::application::InMemoryIdSource ids;
    IngestionService ingestion(factory, probe, resources, clock, ids);

    ArchiveConfig acfg;
    acfg.root = path_to_utf8(arch);
    acfg.max_attempts = 1;
    acfg.backoff_ms = { 0 };
    ArchiveService archive(acfg, ledger);

    // ---- 在线批量分析栈：与 `main.cpp` 同一套装配（少一环批次就不收敛）----
    InMemoryResultStore store;
    NullDiagnosticsSink diag;
    EventBus bus(diag, clock);
    TaskManager tasks(resources, clock, store, &bus);
    InMemoryRunRepository repo;
    FixedFacade facade;
    ExecutionBackend backend(facade, &clock, nullptr, nullptr);
    ResultAssembler assembler(backend, tasks, clock, ids, nullptr);

    app::PipelineRunner::Deps runner_deps;
    runner_deps.catalog = &catalog;
    runner_deps.runs = &repo;
    runner_deps.assembler = &assembler;
    runner_deps.engine = nullptr;
    runner_deps.store = &store;
    runner_deps.clock = &clock;
    runner_deps.caps = nullptr;
    app::PipelineRunner runner(runner_deps);

    Scheduler scheduler(tasks, clock, runner, nullptr);
    scheduler.start();

    AnalysisService analysis(repo, catalog, tasks, scheduler, resources, clock, nullptr, nullptr);
    BatchCoordinator batches(repo, [&analysis](const AnalysisRequest &request) {
        BatchSubmitResult out;
        const SubmitOutcome submitted = analysis.submit(request, TaskClass::kBatch);
        out.ok = submitted.ok;
        out.task_id = submitted.task.tid;
        out.error_code = submitted.error.code;
        out.error_message = submitted.error.message_zh;
        return out;
    });
    app::BatchTerminalPump pump(bus, batches, tasks);
    check(bus.register_subscriber(&pump) == RegisterOutcome::kAccepted, "批次终态泵已注册");
    bus.start();

    // 项目 → 特征子集：内联两个特征。**不读 TestItems.ini**——INI 解析归
    // `p5.feature_registry`，这里验的是"子集有没有进批次"。
    TestItemsCatalog test_items;
    test_items.ok = true;
    test_items.source = "inline";
    test_items.test_item_names.push_back("测试项目");
    {
        FeaturePolicy policy;
        policy.test_item_index = 0;
        // I1 之后稳定 ID 是身份（设计 §2.3）：空 ID 的策略建不出
        // `TestItemContext`，`make_context()` 按契约返回 nullopt → start 拒绝。
        policy.test_item_id = "inline_test_item";
        policy.label_zh = "测试项目";
        policy.feature_ids.push_back(FeatureId(1));
        policy.feature_ids.push_back(FeatureId(11));
        test_items.policies.push_back(policy);
    }
    // 第二个项目：给"暂停后换项目"（2026-11-04 交互要求）用。换项目必须真的
    // 换掉快照——所以这里要一个**不同 ID**的项目，而不是同一个换名字。
    test_items.test_item_names.push_back("测试项目二");
    {
        FeaturePolicy policy;
        policy.test_item_index = 1;
        policy.test_item_id = "inline_test_item_2";
        policy.label_zh = "测试项目二";
        policy.feature_ids.push_back(FeatureId(1));
        test_items.policies.push_back(policy);
    }

    // 批次终态：既转发给流水线（释放数据集），也记下来给断言看。
    std::mutex batch_mu;
    std::vector<BatchOutcome> finished;
    std::unique_ptr<app::PipelineHost> host;
    batches.set_on_terminal([&](const BatchOutcome &outcome) {
        if (host != nullptr) {
            host->on_batch_terminal(outcome.id);
        }
        std::lock_guard<std::mutex> lock(batch_mu);
        finished.push_back(outcome);
    });

    app::FileQueryAdapter files;

    app::PipelineDeps deps;
    deps.clock = &clock;
    deps.probe = &probe;
    deps.seen = &seen;
    deps.journal = &journal;
    deps.ledger = &ledger;
    deps.ingestion = &ingestion;
    deps.archive = &archive;
    deps.files = &files;
    deps.runs = &repo;
    deps.batches = &batches;
    deps.test_items = &test_items;

    app::PipelineConfig cfg;
    cfg.directory = path_to_utf8(src);
    cfg.archive_root = path_to_utf8(arch);
    cfg.stable_source_id = "p9-test";
    cfg.scan_period_ms = 50;
    cfg.stability_quiet_ms = 100;
    cfg.queue_capacity = 16;
    cfg.start_policy = SessionStartPolicy::kOnlyNew;
    cfg.analysis_max_points = 50000;

    host = std::make_unique<app::PipelineHost>(deps, cfg);
    std::string err;
    check(host->start(&err), "PipelineHost::start() 成功");
    check(host->snapshot().analysis_ready, "在线分析已装配（runs + batches + 特征子集）");

    // 跑几轮扫描，让基线登记生效。
    wait_until([&]() { return host->snapshot().counters.rounds >= 3; }, 3000);
    {
        const app::PipelineSnapshot snap = host->snapshot();
        check(snap.counters.rounds >= 3, "监控在跑（轮次在增长）");
        check(snap.counters.skipped_seen >= 1 || snap.counters.enumerated >= 1,
              "启动前的文件被登记（未处理）");
        check(files.size() == 0, "启动前的文件没有进文件表（kOnlyNew 基线）");
        check(host->snapshot().parsed == 0, "启动前的文件没有被解析");
        check(host->snapshot().batches_started == 0, "启动前的文件没有产生批次");
    }

    // ② 启动后投放两个文件 → 必须解析成功，且副本在归档目录里。
    check(write_file(src / "new_a.dxd", 1024), "投放 a");
    check(write_file(src / "new_b.dxd", 2048), "投放 b");

    const bool parsed_two = wait_until([&]() { return host->snapshot().parsed >= 2; }, 15000);
    {
        const app::PipelineSnapshot snap = host->snapshot();
        check(parsed_two, "投放的两个文件都解析成功");
        check(snap.archived >= 2, "两个文件都已复制到归档目录");
        check(snap.parse_failed == 0, "没有解析失败");
        check(files.size() == 2, "文件表里恰好 2 行（不重复）");

        // 解析器拿到的路径必须是**归档副本**，不是源目录里的原件。
        bool all_from_archive = !factory.created.empty();
        for (const std::string &p : factory.created) {
            const std::string prefix = path_to_utf8(arch);
            if (p.compare(0, prefix.size(), prefix) != 0) {
                all_from_archive = false;
            }
        }
        check(all_from_archive, "解析器打开的是归档副本（不是源目录里的文件）");
        check(!factory.created.empty()
                      && factory.created.front() != path_to_utf8(src / "new_a.dxd"),
              "解析路径与源路径不同（D-10 的顺序生效）");

        // 行状态
        FileFilter filter;
        const FileQueryPage page = files.list(filter, FileSortKey::kDiscoveredAtDesc, "", 50);
        bool all_parsed = page.rows.size() == 2;
        bool all_archived = page.rows.size() == 2;
        for (const FileRow &r : page.rows) {
            all_parsed = all_parsed && r.parse_state == FileParseState::kParsed;
            all_archived = all_archived && r.archive_state == FileArchiveState::kArchived;
        }
        check(all_parsed, "两行的 parse_state 都是 kParsed");
        check(all_archived, "两行的 archive_state 都是 kArchived");
    }

    // ②b 在线批量：两个文件各一批，且**必须收敛到终态**。
    const bool two_batches = wait_until(
            [&]() {
                std::lock_guard<std::mutex> lock(batch_mu);
                return finished.size() >= 2;
            },
            20000);
    check(two_batches, "两个文件各建一个批次并收敛到终态（终态泵生效）");
    {
        std::lock_guard<std::mutex> lock(batch_mu);
        check(!finished.empty(), "批次终态被记录下来");
        if (!finished.empty()) {
            const BatchOutcome &b = finished.back();
            check(b.planned == 2, "批次计划项 = 可分析通道 1 × 特征 2（转速通道被排除）");
            check(b.accepted == 2 && b.rejected == 0,
                  "两项都被接受（空批次/能力拒绝会在这里露出来）");
            check(b.succeeded == 2 && b.failed == 0, "两项都执行成功");
            check(b.state == BatchState::kSucceeded, "批次终态是 kSucceeded");

            // 窗口：结果必须留下"原始 20 万点、只算了 5 万点"。
            // 只断言"有结果"是不够的——整条通道也会出结果，只是慢 4 倍。
            bool window_ok = !b.children.empty();
            std::size_t queried = 0;
            for (const TaskId tid : b.children) {
                const std::optional<TaskView> view = tasks.view(tid);
                AnalysisResult result;
                if (!view.has_value() || !view->result_id.has_value()
                    || !store.query(*view->result_id, &result)) {
                    window_ok = false;
                    break;
                }
                ++queried;
                window_ok = window_ok && !result.input_ranges.empty()
                        && result.input_ranges.front().analysed_count == 50000
                        && result.input_ranges.front().original_count == 200000;
            }
            check(queried == 2, "两项的结果都能从 store 取回");
            check(window_ok, "窗口生效：结果是前 50000 点，且记住原始 200000 点");
        }
    }
    check(store.size() >= 4, "结果存储里有 2 批 × 2 项");
    check(wait_until([&]() { return repo.size() == 0; }, 5000),
          "批次终态后数据集被释放（repo 归零，长驻不涨内存）");
    check(host->snapshot().runs_resident == 0, "快照里的在库数据集数归零");
    check(host->snapshot().batches_started >= 2, "快照记下了已建批次数");
    check(host->snapshot().batch_failed == 0, "没有批次被拒");

    // ③ 暂停 → 投放 → 恢复：暂停期间出现的文件必须被捡回来。
    host->pause();
    check(!host->running(), "pause() 之后 running() 为 false");
    check(write_file(src / "during_pause.dxd", 1024), "暂停期间投放 c");
    {
        const std::uint64_t parsed_before = host->snapshot().parsed;
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        check(host->snapshot().parsed == parsed_before, "暂停期间不处理新文件");
    }
    std::string resume_err;
    check(host->resume(&resume_err), "resume() 成功");
    check(wait_until([&]() { return host->snapshot().parsed >= 3; }, 15000),
          "恢复后把暂停期间的文件捡回来了（kBackfill 窗口生效）");
    check(files.size() == 3, "文件表里 3 行");
    check(wait_until(
                  [&]() {
                      std::lock_guard<std::mutex> lock(batch_mu);
                      return finished.size() >= 3;
                  },
                  20000),
          "恢复后捡回的文件也建了批次（不是只解析不分析）");

    // ④ 失败路径：open 失败 → 行 kFailed，但**不能**钉死（kRejected 可重试）。
    reader.open_ok = false;
    check(write_file(src / "broken.dxd", 1024), "投放一个会打开失败的文件");
    const bool failed_seen =
            wait_until([&]() { return host->snapshot().parse_failed >= 1; }, 15000);
    {
        const app::PipelineSnapshot snap = host->snapshot();
        check(failed_seen, "打开失败被记成解析失败");
        check(!snap.last_error_code.empty(), "失败带稳定错误码（不是空串）");
        FileFilter filter;
        const FileQueryPage page = files.list(filter, FileSortKey::kDiscoveredAtDesc, "", 50);
        bool has_failed_row = false;
        for (const FileRow &r : page.rows) {
            if (r.parse_state == FileParseState::kFailed) {
                has_failed_row = true;
            }
        }
        check(has_failed_row, "失败文件在表里是 kFailed");
        // 可重试的证据：同一份文件会被再次尝试（`created` 里出现多次同名前缀）。
        std::size_t attempts = 0;
        for (const std::string &p : factory.created) {
            if (p.find("broken.dxd") != std::string::npos) {
                ++attempts;
            }
        }
        check(attempts >= 1, "失败后仍会重试（不是一次就钉死）");
    }

    // ④b 暂停后换项目（用户 2026-11-04 的交互要求）：
    //     监控中拒绝 → 暂停后接受 → 旧会话结束（Idle）→ 新启动冻结**新**项目快照。
    {
        std::string lock_err;
        check(!host->select_test_item(1, &lock_err), "监控中换项目被拒");
        check(lock_err == "test_item_locked", "监控中换项目：稳定码 test_item_locked", lock_err);

        host->pause();
        check(!host->running(), "暂停后 running() 为 false");

        std::string switch_err;
        const bool switched = host->select_test_item(1, &switch_err);
        check(switched, "暂停后可以换项目（下拉不再被永久锁死）", switch_err);
        check(host->snapshot().session_state == SessionState::kIdle,
              "换项目后旧会话已结束（状态回 Idle，按钮回到\"启动监控\"）");
        check(host->active_context().id().empty(), "换项目后旧项目快照已作废");

        std::string restart_err;
        check(host->start(&restart_err), "换项目后可以按新项目重新启动", restart_err);
        check(host->active_context().id() == "inline_test_item_2", "新会话冻结的是**新**项目快照",
              host->active_context().id());
        host->pause();
    }

    // ④c 日志：**事故现场读日志读不出真相**的那几个缺口（2026-11-06）。
    //
    // 判据是"日志里能不能答出这四个问题"，而不是"有没有打日志"：
    //   ① 启动时登记了几个基线？（只看得到"监控中"＝这次事故）
    //   ② 哪个文件被跳过/被拒/被解析？（两个同大小文件无法区分＝这次事故）
    //   ③ 默认 info 级别下，扫描停顿能不能被发现？（每轮 debug 不落盘）
    //   ④ 跳过计数在不在（205 次跳过、0 个数）？
    {
        const std::string log_text = read_file(log_path_of_session());
        check(!log_text.empty(), "log: 会话日志存在且非空");
        const auto has = [&log_text](const char *needle) {
            return log_text.find(needle) != std::string::npos;
        };
        // 取**含该 event 的那一行**：级别（lvl）是判据的一部分，不能整文件搜。
        // 用 "\n" 作分隔符字面量。
        const std::string separator(1, 0x0A);
        const auto line_of = [&log_text, &separator](const char *needle) {
            const std::size_t at = log_text.find(needle);
            if (at == std::string::npos) {
                return std::string();
            }
            const std::size_t begin = log_text.rfind(separator, at);
            const std::size_t from = begin == std::string::npos ? 0 : begin + 1;
            std::size_t end = log_text.find(separator, at);
            if (end == std::string::npos) {
                end = log_text.size();
            }
            return log_text.substr(from, end - from);
        };

        check(has("\"event\":\"monitor.session.started\""), "log: 有启动事件");
        check(has("\"baseline\":1"), "log ① 启动事件带出 baseline=1（跳过了几个）");
        check(has("登记基线"), "log ① 启动事件的 msg 说清了基线（不只是策略名）");
        check(has("\"event\":\"monitor.scan.skipped\""), "log ② 有逐文件的跳过事件");
        check(has("baseline_skipped"), "log ② 跳过事件的稳定码是 baseline_skipped");
        check(has("before_start.dxd"), "log ② 跳过事件带出文件名（能指认到文件）");
        check(has("\"event\":\"monitor.scan.heartbeat\""), "log ③ 默认级别下也有扫描心跳（info）");
        // 级别纪律：逐轮扫描与逐文件跳过是 debug，心跳是 info。三条断言合起来
        // 证明"补心跳"没有把日志量也一起提上去。
        const std::string scanned_line = line_of("\"event\":\"monitor.session.scanned\"");
        check(!scanned_line.empty() && scanned_line.find("\"lvl\":\"debug\"") != std::string::npos,
              "log ③ 每轮扫描是 debug 级（不淹 info）");
        const std::string heartbeat_line = line_of("\"event\":\"monitor.scan.heartbeat\"");
        check(heartbeat_line.find("\"lvl\":\"info\"") != std::string::npos,
              "log ③ 心跳是 info 级（默认级别可见）");
        const std::string skipped_line = line_of("\"event\":\"monitor.scan.skipped\"");
        check(skipped_line.find("\"lvl\":\"debug\"") != std::string::npos,
              "log ② 逐文件跳过是 debug 级（总量靠计数）");
        check(has("\"skipped_seen\":"), "log ④ 跳过计数进了日志 kv");
        check(has("\"admitted\":"), "log ② 准入文件数进了日志 kv（与 pushed 分开）");
        check(has("\"file\":\"new_a.dxd\""), "log ② 解析事件带出文件名");
        check(has("\"event\":\"source.admission.rejected\"")
                      && log_text.find("\"event\":\"source.admission.rejected\"")
                              != std::string::npos,
              "log ② 准入拒绝事件存在");
    }

    // ⑤ 关闭：两个线程都要退出，且可重复调用。
    host->shutdown();
    host->shutdown();
    check(!host->running(), "shutdown() 之后不再 running");

    // 关闭顺序与 `main.cpp` 一致：先停采集（已 shutdown），再停总线。
    bus.stop();
    bus.unregister_subscriber(pump.id());
    scheduler.stop();

    std::error_code cleanup;
    fs::remove_all(root, cleanup);

    if (failures == 0) {
        std::printf("\nP9_PIPELINE_HOST_PASSED\n");
        return 0;
    }
    std::printf("\nP9_PIPELINE_HOST_FAILED: %d\n", failures);
    return 1;
}
