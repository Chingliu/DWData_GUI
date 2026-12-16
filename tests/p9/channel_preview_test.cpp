// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 通道曲线预览（T-UI-021）的行为链用例：
//
//     解析完成（当场）→ generation 前进 → 快照内容 = 最新文件
//
// ## 为什么不碰 Qt 也能测
//
// 捕获函数 `capture_channel_preview` 只依赖 `ui::sample`（纯函数），宿主与存储
// 是纯 std。本用例跑**真流水线**（假 reader），不建任何 widget——`PipelineView`
// 的翻译层只做 std→QString，也照测（QString 不需要 QApplication）。
//
// ## 断言各自防什么（设计 §6.1 的 T1–T9 挑了能在装配层证的那些）
//
// T1 解析完成 → generation 前进、快照内容正确（含 0 样本通道的占位条目）；
// T2 包络保真：注入的尖峰值（+1234.5 / −876.5）必须原样出现在显示序列里
//    ——min/max 桶的 B-1 保证"值逐位相等"，丢了就是降采样实现坏了；
// T3 显示序列有界且 x/y 等长、x 严格递增（画折线不自交的前提）；
// T4 uniform_time 轴换算：x[0]==t0、x[last]≈t0+(n−1)/fs（画"时间S"轴的依据）；
// T5 最新者胜：A 解析完再解析 B → 快照是 B（generation 单调）；
// T6/T7 释放免疫 + 分析未装配：两个条件下 `ParsedRun` 都已随 `IngestOutcome`
//    析构（本用例 runs/batches 全空），快照仍完整——这正是"捕获而非轮询取"
//    的决胜证据；
// T8 解析失败 → generation 不变（失败事实由文件表呈现，曲线保持上一个）；
// T9 非等间隔通道按点号显示且带说明（不静默）。

#include "channel_preview.h"
#include "pipeline_host.h"
#include "pipeline_view.h"

#include "dva/application/InMemoryIdSource.h"
#include "dva/application/IngestionService.h"
#include "dva/application/PathText.h"
#include "dva/application/Resource.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DirectoryProbe.h"
#include "dva/application/ports/LedgerSink.h"
#include "dva/application/ports/ReaderFactory.h"
#include "dva/domain/Axis.h"
#include "dva/domain/Channel.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace dva;
using namespace dva::application;

namespace {

int failures = 0;

void check(bool ok, const char *what, const std::string &detail = std::string())
{
    if (!ok) {
        std::printf("[FAIL] %s%s%s\n", what, detail.empty() ? "" : " —— ", detail.c_str());
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

bool near(double actual, double expected, double eps)
{
    return std::fabs(actual - expected) <= eps;
}

fs::path make_temp_root(const char *tag)
{
    static int counter = 0;
    std::error_code ec;
    const fs::path base = fs::temp_directory_path(ec);
    const fs::path dir =
            base / (std::string("dva_p9_preview_") + tag + "_" + std::to_string(++counter));
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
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

/// 假 reader 的可编程配置（每次 `create()` 共享同一份状态）。
struct FakeConfig
{
    bool open_ok = true;
    std::uint64_t ch0_samples = 3000; // uniform：fs=1000，t0=0.5
    std::uint64_t rpm_samples = 700; // timestamped 轴（非等间隔，按点号显示）
    bool with_empty_channel = true; // sample_count == 0（合法的无效通道）
};

/// 三路通道：
///   0  "CH0"  uniform(fs=1000, t0=0.5)：正弦 + 两个已知尖峰（T2 的包络锚点）
///   4  "RPM"  timestamped：线性斜坡
///   7  "GAP"  sample_count == 0：不进 samples（设计 §3.1 的"无样本"占位）
class FakeReader final : public domain::ITestDataReader
{
public:
    explicit FakeReader(FakeConfig *c) : c_(c) { }

    domain::ReaderProbe probe(const domain::SourceRef &, std::string *) override
    {
        domain::ReaderProbe p;
        p.can_open = c_->open_ok;
        p.format = "dxd";
        p.sdk_version = "fake";
        return p;
    }
    domain::OpenResult open(const domain::SourceRef &src, const domain::OpenOptions &) override
    {
        domain::OpenResult r;
        if (!c_->open_ok) {
            r.error = "scripted_open_failure";
            return r;
        }
        r.ok = true;
        r.run.id = src.path;
        r.run.channels = channels();
        return r;
    }
    std::vector<domain::Channel> channels() const override
    {
        std::vector<domain::Channel> out;
        domain::Channel ch0;
        ch0.id = 0;
        ch0.name = "CH0";
        ch0.unit = "g";
        ch0.sample_count = c_->ch0_samples;
        domain::UniformTimeAxis axis;
        axis.sample_rate_hz = 1000.0;
        axis.t0_s = 0.5;
        ch0.axis = domain::AxisSpec::make_uniform_time(axis);
        out.push_back(std::move(ch0));

        domain::Channel rpm;
        rpm.id = 4;
        rpm.name = "RPM";
        rpm.unit = "rpm";
        rpm.sample_count = c_->rpm_samples;
        rpm.kind = domain::ChannelKind::async;
        domain::TimestampedAxis stamped;
        stamped.source = domain::TimestampedAxis::Source::native;
        stamped.t0_s = 0.0;
        stamped.t_last_s = static_cast<double>(c_->rpm_samples);
        rpm.axis = domain::AxisSpec::make_timestamped(stamped);
        out.push_back(std::move(rpm));

        if (c_->with_empty_channel) {
            domain::Channel gap;
            gap.id = 7;
            gap.name = "GAP";
            gap.sample_count = 0;
            out.push_back(std::move(gap));
        }
        return out;
    }
    domain::ReadResult read_samples(domain::ChannelId ch, std::uint64_t start, std::uint64_t count,
                                    domain::SampleBuffer *out) override
    {
        const std::uint64_t n = std::min<std::uint64_t>(count, out->capacity);
        for (std::uint64_t i = 0; i < n; ++i) {
            const std::uint64_t idx = start + i;
            double v = 0.0;
            if (ch == 0) {
                v = 0.5 * std::sin(static_cast<double>(idx) / 50.0);
                if (idx == 700) {
                    v = 1234.5; // 全局最大（T2）
                }
                if (idx == 1700) {
                    v = -876.5; // 全局最小（T2）
                }
            } else if (ch == 4) {
                v = 1500.0 - static_cast<double>(idx) * 0.1;
            }
            out->data[static_cast<std::size_t>(i)] = v;
        }
        out->count = static_cast<std::size_t>(n);
        domain::ReadResult r;
        r.ok = true;
        r.count = static_cast<std::size_t>(n);
        return r;
    }
    void close() override { }
    void request_cancel() override { }

private:
    FakeConfig *c_;
};

class FakeFactory final : public IReaderFactory
{
public:
    FakeConfig cfg;
    std::unique_ptr<domain::ITestDataReader> create(const std::string &) override
    {
        return std::unique_ptr<domain::ITestDataReader>(new FakeReader(&cfg));
    }
    bool available(std::string *) const override { return true; }
};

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

    const fs::path root = make_temp_root("main");
    const fs::path src = root / "share";
    const fs::path arch = root / "archive";
    std::error_code ec;
    fs::create_directories(src, ec);
    fs::create_directories(arch, ec);

    SteadyClock clock;
    NativeDirectoryProbe probe;
    SeenSet seen;
    FileAdmissionJournal journal(path_to_utf8(root / "journal"));
    check(journal.open() == JournalStatus::kOk, "journal 可打开");
    InMemoryLedgerSink ledger;

    FakeFactory factory;
    ResourceLedger resources(1ULL << 28);
    InMemoryIdSource ids;
    IngestionService ingestion(factory, probe, resources, clock, ids);

    ArchiveConfig acfg;
    acfg.root = path_to_utf8(arch);
    acfg.max_attempts = 1;
    acfg.backoff_ms = { 0 };
    ArchiveService archive(acfg, ledger);

    app::FileQueryAdapter files;

    // T7 的形态：runs / batches / 特征子集**全部不装配**（只解析不分析）。
    // 这是最严的条件——ParsedRun 连仓库都不进，随 IngestOutcome 析构。
    app::PipelineDeps deps;
    deps.clock = &clock;
    deps.probe = &probe;
    deps.seen = &seen;
    deps.journal = &journal;
    deps.ledger = &ledger;
    deps.ingestion = &ingestion;
    deps.archive = &archive;
    deps.files = &files;

    app::PipelineConfig cfg;
    cfg.directory = path_to_utf8(src);
    cfg.archive_root = path_to_utf8(arch);
    cfg.stable_source_id = "p9-preview";
    cfg.scan_period_ms = 50;
    cfg.stability_quiet_ms = 100;
    cfg.queue_capacity = 16;
    cfg.start_policy = SessionStartPolicy::kOnlyNew;

    app::PipelineHost host(deps, cfg);
    host.set_preview_capture(&app::capture_channel_preview);
    std::string err;
    check(host.start(&err), "PipelineHost::start() 成功");

    // 先让 `kOnlyNew` 的基线登记生效（与 pipeline_host_test 同一口径）：投放撞进
    // 第一次枚举会被当"启动前已存在"永久跳过——单独跑时靠时序运气通过、全量
    // 套件里必挂的那类竞态，用例自己先把窗口等过去。
    check(wait_until([&]() { return host.snapshot().counters.rounds >= 3; }, 3000),
          "监控在跑（基线登记已生效）");

    // ---- 初始：generation == 0（本会话尚无解析完成文件）----
    {
        const app::PipelineSnapshot snap = host.snapshot();
        const app::ChannelPreviewData preview = host.channel_preview();
        check(snap.curves_generation == 0, "初始 generation == 0");
        check(preview.generation == 0, "初始快照为空");
    }

    // ---- T1：投放 a.dxd → 解析完成 → generation 前进，快照内容正确 ----
    check(write_file(src / "a.dxd", 1024), "投放 a.dxd");
    check(wait_until([&]() { return host.snapshot().parsed >= 1; }, 15000), "a.dxd 解析完成");
    {
        const app::ChannelPreviewData preview = host.channel_preview();
        check(preview.generation == 1, "generation 前进到 1", std::to_string(preview.generation));
        check(preview.display_name == "a.dxd", "display_name 与文件表同源", preview.display_name);
        check(preview.channels.size() == 3, "三个通道各占一个条目（含 0 样本占位）",
              std::to_string(preview.channels.size()));
        if (preview.channels.size() == 3) {
            const app::ChannelPreviewChannel &ch0 = preview.channels[0];
            check(ch0.name == "CH0", "CH0 名称来自 io.run 元数据", ch0.name);
            check(!ch0.x.empty() && ch0.x.size() == ch0.y.size(), "CH0 x/y 等长且非空");
            check(ch0.x.size() <= 2 * app::kPreviewPoints + 2, "显示序列有界（≤ 2×预算 + 2）",
                  std::to_string(ch0.x.size()));
            check(std::is_sorted(ch0.x.begin(), ch0.x.end())
                          && std::adjacent_find(ch0.x.begin(), ch0.x.end()) == ch0.x.end(),
                  "CH0 x 严格递增");
            const bool has_max = std::find(ch0.y.begin(), ch0.y.end(), 1234.5) != ch0.y.end();
            const bool has_min = std::find(ch0.y.begin(), ch0.y.end(), -876.5) != ch0.y.end();
            check(has_max, "包络保真：全局最大值 1234.5 原样在显示序列里");
            check(has_min, "包络保真：全局最小值 -876.5 原样在显示序列里");

            // T4：uniform_time 轴换算（fs=1000、t0=0.5）
            check(near(ch0.x.front(), 0.5, 1e-9), "x[0] == t0 (0.5)",
                  std::to_string(ch0.x.front()));
            const double last_expected = 0.5 + static_cast<double>(ch0.sample_count - 1) / 1000.0;
            check(near(ch0.x.back(), last_expected, 1e-6), "x[last] == t0+(n-1)/fs",
                  std::to_string(ch0.x.back()));

            // T9：非等间隔通道按点号显示并说明
            const app::ChannelPreviewChannel &rpm = preview.channels[1];
            check(rpm.name == "RPM", "RPM 条目在位");
            check(!rpm.axis_note.empty(), "RPM（timestamped）带轴说明（不静默）", rpm.axis_note);
            check(rpm.x.empty() || near(rpm.x.front(), 0.0, 1e-9),
                  "RPM x 从点号 0 开始（timestamped 通道无时间戳数组）");

            // 0 样本通道：空序列 + 说明（不静默丢）
            const app::ChannelPreviewChannel &gap = preview.channels[2];
            check(gap.x.empty() && gap.y.empty(), "0 样本通道的显示序列为空");
            check(!gap.axis_note.empty(), "0 样本通道带说明（无样本/无效原因）", gap.axis_note);
        }
    }

    // ---- T6/T7：ParsedRun 已析构（handle() 返回、无仓库），快照仍是完整值 ----
    {
        const app::ChannelPreviewData again = host.channel_preview();
        check(again.generation == 1 && again.channels.size() == 3,
              "快照是值拷贝：解析函数返回后（ParsedRun 已析构）再取仍完整");
    }

    // ---- T5：投放 b.dxd → 快照切到 b（最新者胜）----
    check(write_file(src / "b.dxd", 2048), "投放 b.dxd");
    check(wait_until([&]() { return host.snapshot().parsed >= 2; }, 15000), "b.dxd 解析完成");
    {
        const app::ChannelPreviewData preview = host.channel_preview();
        check(preview.generation == 2, "generation 单调前进到 2",
              std::to_string(preview.generation));
        check(preview.display_name == "b.dxd", "快照切到最新解析完成的文件", preview.display_name);
    }

    // ---- T8：解析失败 → generation 不变（曲线保持上一个成功文件）----
    factory.cfg.open_ok = false;
    check(write_file(src / "broken.dxd", 1024), "投放一个会打开失败的文件");
    check(wait_until([&]() { return host.snapshot().parse_failed >= 1; }, 15000),
          "打开失败被记成解析失败");
    check(host.snapshot().curves_generation == 2, "解析失败不推进 generation",
          std::to_string(host.snapshot().curves_generation));

    // ---- 翻译层：PipelineView（std → QString），页面消费的就是它 ----
    {
        app::PipelineView view(&host);
        const ui::shell::PipelineStatus st = view.status();
        check(st.curves_generation == 2, "status() 透出 curves_generation",
              std::to_string(st.curves_generation));
        const ui::ChannelCurveSnapshot snap = view.channel_curves();
        check(snap.generation == 2, "channel_curves() 透传 generation");
        check(snap.channels.size() == 3, "翻译后通道数一致");
        check(!snap.channels.empty() && snap.channels[0].name == QStringLiteral("CH0"),
              "翻译后通道名正确（QString）");
        check(!snap.channels.empty() && snap.channels[0].unit == QStringLiteral("g"),
              "翻译后单位正确");
    }

    host.shutdown();
    std::error_code cleanup;
    fs::remove_all(root, cleanup);

    if (failures == 0) {
        std::printf("\nP9_CHANNEL_PREVIEW_PASSED\n");
        return 0;
    }
    std::printf("\nP9_CHANNEL_PREVIEW_FAILED: %d\n", failures);
    return 1;
}
