// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 单任务端到端（P5-S2-08，对应 §11.1.3 E1/E2、REC-03/04/05、F-05）
//
// ## 它证明的是什么
//
// 一条**真实** `.dxd` 从插件读出来，经过
//   读取 → 准入/解析（M3）→ 提交校验（M5）→ 执行（M10）→ 组装（M11）→ 落盘
// 最后从磁盘读回来，字段逐个相等。前面每个切片都有自己的单测，但那些单测
// 全部用假数据；"假数据都对"与"真数据能走通"是两件事——旧系统的
// `rc=10` 吞掉转速通道就是后者：每一层单独看都没错。
//
// ## REC-03 / REC-04 / REC-05 各自翻的是哪个案
//
// **REC-03**：采样率必须**精确** `25600.0`。旧系统用 `Convert.ToInt32(1/mean(Δt))`
// （`FormRTA.cs:501-503`）会得到 25599 这类偏差值，而偏差 1 Hz 会让阶次分析
// 整体错位。这里既查 SDK 报的文件采样率，也查**走完整条链之后**结果里的轴。
//
// **REC-04**：四个通道名逐字符相等。旧系统 `UcChannel.RefreshData` 做了一次
// GBK→UTF8 的二次转换，症状是名字里出现 `?` 或 `U+FFFD`。所以断言不只是
// "等于期望值"，还要显式查这两个痕迹——因为**将来**有人改坏了，第一种断言
// 会红，但看不出是编码问题。
//
// **REC-05**：转速通道（index 4，异步，1567 点）必须存在且内容指纹一致。
// 旧实现在 `rc=10` 时 `continue`，整条转速通道被静默丢弃，于是所有阶次分析
// 都算不出来而没有任何报错。这条断言就是那个缺陷的回归门。
//
// DVA_MUTATION：
//   * 把 reader 的 `file_sample_rate` 改成 `1/mean(Δt)` 取整 → REC-03 变红；
//   * 把通道名改成 `QString::fromLocal8Bit` 之类的二次转换 → REC-04 变红；
//   * 让 `open()` 跳过 `ch_type == 1` 的通道 → REC-05 变红（通道不存在）。

#include "adapters/dvres_store.h"
#include "adapters/reader.h"

#include "dva/application/AnalysisService.h"
#include "dva/application/ExecutionBackend.h"
#include "dva/application/InMemoryIdSource.h"
#include "dva/application/IngestionService.h"
#include "dva/application/ResultAssembler.h"
#include "dva/application/RunRepository.h"
#include "dva/application/Scheduler.h"
#include "dva/application/TaskManager.h"
#include "dva/application/ports/DirectoryProbe.h"
#include "dva/application/ports/EngineFacade.h"
#include "dva/application/ports/OpCatalog.h"
#include "dva/application/ports/ReaderFactory.h"
#include "dva/application/ports/ResultStore.h"
#include "dva/bridge/PluginHost.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "evidence.h"

namespace {

using namespace dva::application;
using dva::application::reader_lifecycle_counters;
using dva::application::ReaderLifecycleCounters;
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

constexpr int kSkip = 77;

// ---------------------------------------------------------------- fnv1a64
//
// 与 `tests/dxd/io_dxd_consistency.cpp` 及 `tools/gen_dxd_golden.py` 的
// `struct.pack("<d")` 逐字节一致：按 **double 的位模式**、小端、逐字节累加。
// 按位而不是按值：`-0.0` 与 `0.0` 数值相等但位模式不同（§8.1）。

struct fnv64
{
    std::uint64_t h = 0xCBF29CE484222325ULL;
    void add(double v)
    {
        std::uint64_t bits = 0;
        std::memcpy(&bits, &v, sizeof(bits));
        for (int i = 0; i < 8; ++i) {
            h ^= (bits >> (8 * i)) & 0xFFULL;
            h *= 0x100000001B3ULL;
        }
    }
};

/// `U+FFFD`（替换字符）的 UTF-8 编码。它的出现等于"某一步解码失败了"。
bool has_replacement_char(const std::string &s)
{
    return s.find("\xEF\xBF\xBD") != std::string::npos;
}

/// 旧系统的双重编码痕迹：UTF-8 字节被当成 Latin-1 再编码一次，
/// 典型产物是 `ä¸\xAD`（"中" 的 UTF-8 三字节被逐字节转成了 Latin-1 字符）。
bool has_mojibake_trace(const std::string &s)
{
    return s.find("\xC3\xA4") != std::string::npos // ä
            || s.find("\xC3\xA5") != std::string::npos;
}

// ---------------------------------------------------------------- 目录探测
//
// 直接用真实实现（`NativeDirectoryProbe`）：M3 的 T2/T3 是"读之前 stat、
// 读之后 stat"，用假的 stat 会把"文件真的没变"这件事变成自证。
// 这也顺带证明了 T2/T3 的包围在真实文件系统上成立。

/// M5 只需要"算子已注册 + 有后端 + 一个上限"。真实目录在 `ops/catalog.json`，
/// 由 P4 的 `IOpCatalog` 适配器读；S2-08 不重复接那套（那是 S4 的活），
/// 这里给一个**明确标注为假**的目录，并让上限足够大以覆盖 4096 点。
class FixedCatalog final : public IOpCatalog
{
public:
    std::optional<CatalogEntry> find(const std::string &op_id) const override
    {
        if (op_id != "fft.spectrum") {
            return std::nullopt;
        }
        CatalogEntry e;
        e.spec.op_id = op_id;
        e.spec.output_count = 1;
        e.caps.max_samples = 1u << 20;
        e.caps.source = "catalog";
        e.algorithm_version = "1.0.0";
        return e;
    }
    bool has_backend(const std::string &op_id) const override { return op_id == "fft.spectrum"; }
    bool loaded() const override { return true; }
};

class NoopRunner final : public ITaskRunner
{
public:
    RunnerOutcome run(const ExecutionTask &) override { return RunnerOutcome{}; }
};

} // namespace

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 4) {
        std::printf("用法：%s <io.dxd 插件路径> <样本.dxd 路径> <输出目录>\n", argv[0]);
        evidence.add_skipped(1); // 跳过必须记账：skipped>0 → not_run，不得写成 pass
        return 2;
    }
    const std::string plugin_path = argv[1];
    const std::string sample_path = argv[2];
    const std::string out_dir = argv[3];

    const ReaderLifecycleCounters &counters = reader_lifecycle_counters();
    const std::uint64_t opened0 = counters.opened.load();
    const std::uint64_t closed0 = counters.closed.load();

    dva::bridge::plugin_host host;
    const dva::bridge::load_result lr = host.load(plugin_path);
    if (!lr.ok) {
        std::printf("[SKIP] 无法加载 io.dxd 插件：%s\n", lr.error.c_str());
        evidence.add_skipped(1); // 跳过必须记账：skipped>0 → not_run，不得写成 pass
        return kSkip;
    }
    std::string why;
    auto factory = dva::app::PluginReaderFactory::from_host(host, &why);
    if (factory == nullptr) {
        std::printf("[FAIL] 找不到 io.dxd：%s\n", why.c_str());
        return 1;
    }

    // ================= A. 真实数据的事实（REC-03/04/05） =================
    //
    // 先做一段**纯读**：打开 → 枚举 → 断言元数据 → 关。这一段不碰账本、
    // 不碰任务，所以它红了就能立刻确定问题在数据面，而不是后面的编排。
    {
        auto reader = factory->create(sample_path);
        check(reader != nullptr, "A：create 返回 reader");
        if (reader == nullptr) {
            return 1;
        }
        // 文件级采样率只有适配器自己有（域端口 `ReaderProbe` 不带它——那是
        // P3 的端口，P5 不改）。跨层 `dynamic_cast` 在测试里是允许的，
        // 因为被测的正是"这一层把 SDK 的值原样交出去"这件事。
        auto *plugin_reader = dynamic_cast<dva::app::PluginTestDataReader *>(reader.get());

        domain::SourceRef src;
        src.path = sample_path;
        std::string perr;
        const domain::ReaderProbe probe = reader->probe(src, &perr);
        if (!probe.can_open) {
            std::printf("[SKIP] SDK 不可用：%s\n", probe.reason.c_str());
            evidence.add_skipped(1); // 跳过必须记账：skipped>0 → not_run，不得写成 pass
            return kSkip;
        }
        check(probe.format == "dxd", "A：格式是 dxd");
        check(probe.sdk_version == "5.0.8", "A：SDK 版本 5.0.8（与 golden 一致）");
        // `probe()` 必须把格式**缓存**进成员，否则 `format()` 访问器恒为空串
        // ——一个永远为空的诊断字段看起来像"探测不到"，而不是"没实现"。
        if (plugin_reader != nullptr) {
            check(plugin_reader->format() == "dxd",
                  "A：适配器缓存的 format() 与 probe 一致（不是空串）");
        }

        // `io.probe` 只回 format / sdk_version / reason 三样，**不带文件级
        // 采样率与通道数**——那两项来自 `io.open` 的 `file[0]` 与 `file[3]`。
        // 所以下面两条断言必须在 `open()` **之后**才成立（open 之前字段是 0，
        // 断言写成 25600 会红，而红的原因不是数据不对，是问得太早）。
        check(plugin_reader != nullptr, "A：拿得到适配器（用于读文件级事实）");

        domain::OpenOptions opt;
        const domain::OpenResult opened = reader->open(src, opt);
        check(opened.ok, "A：open 成功");
        check(opened.run.channels.size() == 4, "A：枚举到 4 条通道");

        // ---- REC-03 ①：文件采样率**精确** 25600.0 ----
        if (plugin_reader != nullptr) {
            check(plugin_reader->file_sample_rate() == 25600.0,
                  "REC-03①：文件采样率精确 == 25600.0");
            check(plugin_reader->native_channel_count() == 4,
                  "A：原生 4 通道（含不支持的类型；索引 3 不存在）");
        }

        // ---- REC-03 ①（续）：通道轴上的 fs 也必须精确 ----
        bool all_fs_exact = !opened.run.channels.empty();
        for (const domain::Channel &ch : opened.run.channels) {
            if (ch.kind == domain::ChannelKind::sync) {
                if (ch.axis.kind != domain::AxisSpec::Kind::uniform_time
                    || ch.axis.uniform.sample_rate_hz != 25600.0) {
                    all_fs_exact = false;
                }
            }
        }
        check(all_fs_exact, "REC-03①：每个同步通道的轴 fs 都精确 == 25600.0（不是 25599）");

        // ---- REC-04：四个通道名逐字符相等 + 单位 + 无编码痕迹 ----
        const char *expect_names[4] = { "中减输入水平", "中减输入垂直", "中减输入轴向",
                                        "输入转速" };
        const char *expect_units[4] = { "g", "g", "g", "rpm" };
        check(opened.run.channels.size() == 4, "REC-04：四个通道都在");
        for (std::size_t i = 0; i < opened.run.channels.size() && i < 4; ++i) {
            const domain::Channel &ch = opened.run.channels[i];
            char buf[256];
            std::snprintf(buf, sizeof(buf), "REC-04：通道 %zu 名称逐字符 == %s", i,
                          expect_names[i]);
            check(ch.name == expect_names[i], buf);
            std::snprintf(buf, sizeof(buf), "REC-04：通道 %zu 单位 == %s", i, expect_units[i]);
            check(ch.unit == expect_units[i], buf);
            std::snprintf(buf, sizeof(buf), "REC-04：通道 %zu 名称无 U+FFFD", i);
            check(!has_replacement_char(ch.name), buf);
            std::snprintf(buf, sizeof(buf), "REC-04：通道 %zu 名称无 '?'（GBK 转换失败痕迹）", i);
            check(ch.name.find('?') == std::string::npos, buf);
            std::snprintf(buf, sizeof(buf), "REC-04：通道 %zu 名称无二次编码痕迹", i);
            check(!has_mojibake_trace(ch.name), buf);
        }

        // ---- REC-05：转速通道存在、1567 点、指纹一致 ----
        const domain::Channel *rpm = nullptr;
        for (const domain::Channel &ch : opened.run.channels) {
            if (ch.name == "输入转速") {
                rpm = &ch;
            }
        }
        check(rpm != nullptr, "REC-05：转速通道存在（旧系统 rc=10 时被静默丢弃）");
        if (rpm != nullptr) {
            check(rpm->sample_count == 1567, "REC-05：转速通道 1567 点");
            check(rpm->kind == domain::ChannelKind::async,
                  "REC-05：转速是异步通道（ch_type == 1）");
            // ★ `Channel::id` 是**稠密**的枚举下标（0..3），不是 SDK 的原生索引
            //   （0/1/2/**4**，没有 3）。设计里说"R-01 channel 4"指的是原生索引；
            //   两者混用会让 `read_samples` 读到错的通道——这里按枚举下标读，
            //   并把映射关系写进断言文案，避免下一个人再猜一次。
            check(rpm->id == 3, "REC-05：转速的枚举下标是 3（对应 SDK 原生索引 4）");
        }

        // 逐点读通道 0 与转速通道，比指纹。
        {
            std::vector<double> buf(4096, 0.0);
            std::vector<double> tsbuf(4096, 0.0);
            domain::SampleBuffer sb;
            sb.data = buf.data();
            sb.capacity = buf.size();
            // 同步通道：前 4096 点
            const domain::ReadResult r1 = reader->read_samples(0, 0, 4096, &sb);
            check(r1.ok && !r1.partial, "REC-05 前置：读到通道 0 的 4096 点");
            check(sb.count == 4096, "REC-05 前置：4096 点");
            fnv64 h;
            for (std::size_t i = 0; i < sb.count; ++i) {
                h.add(buf[i]);
            }
            // golden 里通道 0 的 fnv 是全量的，全量比对在 `dxd.io_dxd_consistency`
            // （`data` 层）已做；这里只断言"读到了真数据"。
            check(h.h != 0xCBF29CE484222325ULL, "REC-05 前置：通道 0 读到非空数据");

            domain::SampleBuffer rb;
            rb.data = buf.data();
            rb.capacity = buf.size();
            rb.ts_s = tsbuf.data();
            rb.ts_capacity = tsbuf.size();
            const ChannelId rpm_id = (rpm != nullptr) ? rpm->id : 3;
            const domain::ReadResult r2 = reader->read_samples(rpm_id, 0, 1567, &rb);
            check(r2.ok && !r2.partial, "REC-05：读到转速通道 1567 点");
            check(rb.count == 1567, "REC-05：转速 1567 点");
            check(rb.ts_count == 1567, "REC-05：异步通道同时给出 1567 个时间戳");
            fnv64 hr;
            for (std::size_t i = 0; i < rb.count; ++i) {
                hr.add(buf[i]);
            }
            // golden: 0xebda9ff783fbea6c
            check(hr.h == 0xebda9ff783fbea6cULL,
                  "REC-05：转速通道全量指纹 == 0xebda9ff783fbea6c（与 golden 一致）");
        }

        reader->close();
        // F-05：这一段的打开/关闭必须配平。
        check(counters.opened.load() - opened0 == 1, "F-05：A 段只打开 1 次");
    }

    // ================= B. 单任务贯通：解析 → 提交 → 执行 → 组装 → 落盘 =================
    {
        // 预算：通道 0/1/2 各 7,680,000 点 × 8 B ≈ 184 MB，转速 12 KB。
        // 留一倍余量，避免"预算不足"掩盖真正的问题。
        ResourceLedger ledger(1ULL << 31);
        ManualClock clock;
        InMemoryResultStore mem_store;
        NoopRunner runner;
        TaskManager tasks(ledger, clock, mem_store);
        Scheduler scheduler(tasks, clock, runner, nullptr);
        FixedCatalog catalog;
        InMemoryRunRepository repo;
        AnalysisService analysis(repo, catalog, tasks, scheduler, ledger, clock, nullptr, nullptr);

        // ---- M3：解析真实文件 ----
        NativeDirectoryProbe probe;
        dva::application::InMemoryIdSource ids;
        IngestionService ingestion(*factory, probe, ledger, clock, ids);

        // 身份必须来自**真实 stat**：M3 的 T3 会重新 stat 并与此处的冻结值比对，
        // 编造一个 mtime 会让每个用例都以 `changed_since_admission` 失败——
        // 而那个失败看起来像"文件真的变了"，其实是测试自己造的数据不对。
        FileStat real_stat;
        std::string stat_err;
        if (!probe.stat_file(sample_path, &real_stat, &stat_err)) {
            std::printf("[FAIL] 无法 stat 样本文件：%s\n", stat_err.c_str());
            return 1;
        }
        FileIdentity identity;
        identity.key.canonical_path = sample_path;
        identity.key.stable_source_id = "run:e2e";
        identity.key.size = real_stat.size;
        identity.key.mtime_unix_ns = real_stat.mtime_unix_ns;
        identity.frozen_at_unix_ns = real_stat.mtime_unix_ns;

        IngestOutcome ing = ingestion.ingest(identity);
        check(ing.ok, "B：M3 解析成功");
        if (!ing.ok) {
            std::printf("       M3 失败：%s / %s\n", to_string(ing.failure.code),
                        ing.failure.message_zh.c_str());
            return 1;
        }
        check(ing.run.usable_channel_count() == 4, "B：4 个通道可用");
        check(ing.run.invalid_channel_count() == 0, "B：没有无效通道");
        check(ing.run.run.channels.size() == 4, "B：TestRun 里 4 条通道元数据");
        check(ing.run.samples.count(0) == 1 && ing.run.samples.at(0).size() == 7680000,
              "B：通道 0 有 7,680,000 点");
        check(ing.run.samples.count(3) == 1 && ing.run.samples.at(3).size() == 1567,
              "B：转速通道 1567 点也进来了（旧系统在这里丢）");
        // REC-03 穿过 M3 之后仍然精确
        check(ing.run.run.channels[0].axis.uniform.sample_rate_hz == 25600.0,
              "REC-03①：穿过 M3 之后 fs 仍精确 25600.0");

        const TestRunId run_id = repo.add(std::move(ing.run));
        check(run_id != 0, "B：数据集入库");

        // ---- M5：提交一个 4096 点的分析 ----
        AnalysisRequest req;
        InputRef in;
        in.run = run_id;
        in.channel = 0;
        in.start = 0;
        in.count = 4096;
        req.inputs.push_back(in);
        req.operator_id = "fft.spectrum";
        req.options.input_policy = InputPolicy::kRejectIfExceeds;

        const SubmitOutcome sub = analysis.submit(req, TaskClass::kInteractive);
        check(sub.ok, "B：M5 提交成功");
        if (!sub.ok) {
            std::printf("       M5 失败：%s / %s\n", sub.error.code.c_str(),
                        sub.error.message_zh.c_str());
            return 1;
        }
        check(sub.task.ranges.size() == 1 && sub.task.ranges[0].analysed_count == 4096,
              "B：区间解析为 4096 点");

        // ---- 把样本绑进 ExecutionTask ----
        //
        // 这一步在完整架构里归 M8（任务记录 → 执行视图）。S2 还没有 M8，
        // 所以在这里显式做，并**保持 analysed_count 与喂入点数一致**——
        // 一旦不一致，M11 的第 ⑧ 项会立刻以 `input_range_mismatch` 拒绝。
        const ParsedRun *parsed = repo.find_parsed(run_id);
        check(parsed != nullptr, "B：能取回解析结果");
        if (parsed == nullptr) {
            return 1;
        }
        const std::vector<double> &ch0 = parsed->samples.at(0);
        const InputRange &r0 = sub.task.ranges[0];

        ExecutionTask exec_task;
        exec_task.tid = sub.task.tid;
        exec_task.op_id = sub.task.spec.op_id;
        exec_task.engine_id = "engine.m2c";
        exec_task.expected_output_count = sub.task.spec.output_count;
        exec_task.inputs.push_back(std::vector<double>(
                ch0.begin() + static_cast<std::ptrdiff_t>(r0.start),
                ch0.begin() + static_cast<std::ptrdiff_t>(r0.start + r0.analysed_count)));
        check(exec_task.inputs[0].size() == r0.analysed_count,
              "B：绑定的样本数与 analysed_count 相等");

        // ---- 推进到 Running ----
        //
        // 真实架构里这一步是 worker 干的（`Scheduler::execute` 拿到执行权后调
        // `tasks_.start`），本测试的调度器**没有启动**，所以显式做。
        // 漏掉这一步的后果不是"少一条断言"：`Queued --kExecutionSucceeded-->`
        // 不是 14 条合法转换之一，commit 会被判 `commit_illegal_transition`，
        // 结果是"算完了但发不出去"——下面 `B：未启动的任务发不出结果` 就是在
        // 正面验证这道闸门确实存在。
        check(tasks.start(sub.task.tid), "B：worker 把任务推进到 Running");
        check(tasks.state_of(sub.task.tid) == TaskState::kRunning, "B：任务状态是 Running");

        // ---- M10 + M11 + stage + commit ----
        StubOkEngine engine;
        ExecutionBackend backend(engine, &clock, nullptr, nullptr);
        dva::app::DvresResultStore disk_store(out_dir);
        ResultAssembler assembler(backend, tasks, clock, ids, nullptr);

        ValidationContext ctx;
        ctx.tid = sub.task.tid;
        ctx.test_run_id = run_id;
        ctx.channel_id = 0;
        ctx.input_source = "run:e2e/ch:0";
        ctx.ranges = sub.task.ranges;
        ctx.op_id = sub.task.spec.op_id;
        ctx.op_version = "1.0.0";
        ctx.engine_id = "engine.m2c";
        ctx.engine_version = "0.1.0";
        ctx.expected_output_count = sub.task.spec.output_count;
        ctx.plan_elements = { r0.analysed_count };
        ctx.output_units = { "g" };
        // REC-03 的最后一段：轴从通道元数据带进结果
        ctx.output_axes = { parsed->run.channels[0].axis };
        ctx.engine_declared_quality = QualityLevel::kExact;

        const AssembleOutcome asm_out =
                assembler.run(exec_task, sub.task.spec, ctx, { r0.analysed_count });
        check(asm_out.ok, "B：M10→M11→stage→commit 四段走通");
        if (!asm_out.ok) {
            // 四段失败的症状完全不同，只报一个 `ok == false` 等于让人重跑一遍
            // 去猜。这里按 `reached` 把当段的原因打出来。
            std::printf("       停在 %s：reason=%s", to_string(asm_out.reached),
                        asm_out.reason.c_str());
            if (asm_out.reached == AssembleStage::kExec) {
                std::printf(" exec=%s/%s", asm_out.exec_failure.code.c_str(),
                            asm_out.exec_failure.message.c_str());
            } else if (asm_out.reached == AssembleStage::kValidate) {
                std::printf(" invalid=%s/%s", asm_out.invalid.reason.c_str(),
                            asm_out.invalid.detail.c_str());
            } else if (asm_out.reached == AssembleStage::kStage) {
                std::printf(" stage=%s", asm_out.stage_error.c_str());
            }
            std::printf("\n");
        }
        check(asm_out.terminal == TaskState::kSucceeded, "B：终态 Succeeded");
        check(asm_out.result_id != 0, "B：有 ResultId");
        check(tasks.state_of(sub.task.tid) == TaskState::kSucceeded, "B：任务状态同步");

        AnalysisResult produced;
        check(mem_store.query(asm_out.result_id, &produced), "B：内存 store 可查");
        check(produced.outputs.size() == 1 && produced.outputs[0].data.size() == 4096,
              "B：输出 4096 点");
        check(produced.quality == QualityLevel::kExact, "B：质量 kExact（无降级事实）");
        check(produced.input_ranges[0].analysed_count == 4096,
              "B：结果里的 analysed_count 是 4096（不是 50000 之类的截断值）");
        // ---- REC-03 穿过 M10/M11 之后仍然精确 ----
        check(produced.outputs[0].axis.kind == domain::AxisSpec::Kind::uniform_time
                      && produced.outputs[0].axis.uniform.sample_rate_hz == 25600.0,
              "REC-03①：结果输出的轴 fs 仍精确 == 25600.0");
        check(produced.outputs[0].unit == "g", "REC-04：结果单位仍是 g");

        // ---- E2：落盘 + 读回 ----
        std::string perr;
        check(disk_store.commit(produced, &perr), "E2①：结果落盘成功");
        AnalysisResult back;
        check(disk_store.query(asm_out.result_id, &back), "E2③：从磁盘读回");
        check(back.persistence == PersistenceState::kCommitted, "E2④：persistence == committed");
        check(back.result_id == produced.result_id && back.task_id == produced.task_id,
              "E2③：身份字段一致");
        check(back.outputs.size() == 1 && back.outputs[0].data.size() == 4096, "E2③：载荷点数一致");
        check(back.outputs[0].axis.uniform.sample_rate_hz == 25600.0,
              "REC-03①：**落盘再读回**之后 fs 仍精确 25600.0");
        check(back.input_ranges.size() == 1
                      && back.input_ranges[0].analysed_count
                              == produced.input_ranges[0].analysed_count,
              "E2③：区间 analysed_count 一致");
        bool same_payload = back.outputs.size() == produced.outputs.size();
        if (same_payload) {
            for (std::size_t i = 0; i < produced.outputs[0].data.size(); ++i) {
                if (back.outputs[0].data[i] != produced.outputs[0].data[i]) {
                    same_payload = false;
                    break;
                }
            }
        }
        check(same_payload, "E2③：载荷逐点**位级**相等（不是近似）");

        // ---- 反例：没启动的任务，算完了也不许发布 ----
        //
        // 这一条是上面对 `tasks.start()` 的**守卫**：如果哪天有人图省事让
        // `ResultAssembler::run` 自己补一次 `start()`，这条会立刻变红——
        // 因为那时 `ok` 会变 true。同时它也钉住"commit 失败 ⇒ 没有可发布结果"。
        const std::size_t staged_before = mem_store.size();
        AnalysisRequest req2 = req;
        const SubmitOutcome sub2 = analysis.submit(req2, TaskClass::kInteractive);
        check(sub2.ok, "B：第二个任务提交成功");
        if (sub2.ok) {
            ExecutionTask exec2;
            exec2.tid = sub2.task.tid;
            exec2.op_id = sub2.task.spec.op_id;
            exec2.engine_id = "engine.m2c";
            exec2.expected_output_count = sub2.task.spec.output_count;
            const InputRange &r2 = sub2.task.ranges[0];
            exec2.inputs.push_back(std::vector<double>(
                    ch0.begin() + static_cast<std::ptrdiff_t>(r2.start),
                    ch0.begin() + static_cast<std::ptrdiff_t>(r2.start + r2.analysed_count)));

            ValidationContext ctx2 = ctx;
            ctx2.tid = sub2.task.tid;
            ctx2.ranges = sub2.task.ranges;
            ctx2.plan_elements = { r2.analysed_count };

            const AssembleOutcome refused =
                    assembler.run(exec2, sub2.task.spec, ctx2, { r2.analysed_count });
            check(!refused.ok, "B：未启动的任务发不出结果");
            check(refused.reason == "commit_illegal_transition",
                  "B：拒绝原因是 commit_illegal_transition（不是含糊的 commit_rejected）");
            check(refused.result_id == 0, "B：被拒时没有 ResultId");
            check(mem_store.size() == staged_before, "B：被拒后 store 里没有多出结果");
            check(tasks.state_of(sub2.task.tid) == TaskState::kQueued,
                  "B：任务仍是 Queued（既没被悄悄改成 Succeeded，也没被误判 Failed）");
        }
    }

    // ================= F-05：整轮结束，打开/关闭必须配平 =================
    {
        const std::uint64_t opened = counters.opened.load() - opened0;
        const std::uint64_t closed = counters.closed.load() - closed0;
        check(opened == closed, "F-05：整轮 Δopened == Δclosed（没有泄漏 reader）");
        check(counters.close_without_open.load() == 0, "F-05：没有「关闭未打开」的调用");
        std::printf("[INFO] opened=%llu closed=%llu\n", static_cast<unsigned long long>(opened),
                    static_cast<unsigned long long>(closed));
    }

    evidence.set_failures(failures);
    if (failures != 0) {
        std::printf("\n%d 条断言失败\n", failures);
        return 1;
    }
    std::printf("\n全部通过\n");
    return 0;
}
