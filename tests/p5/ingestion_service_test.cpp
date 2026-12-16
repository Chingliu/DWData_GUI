// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 解析服务（P5-S2-03，对应 §10.3、F-52、F-53、F-33、F-31）
//
// ## 三条判据为什么值得单独写一个文件
//
// **F-52（partial 不得当成功）**：这是旧系统"静默截断"在 P5 里的最后一处残留。
// 断言方式必须是"该通道**不出现在** samples 里"——只断言 `valid == false` 不够，
// 因为实现完全可能既标了 invalid 又把半截数据塞进 samples，下游照样会用。
//
// **F-53（空通道/全无效必须明确失败）**：断言的是"没有产出 `ParsedRun`"。
// 一个"成功但 0 通道"的 ParsedRun 会让 M2 把它标成 kEnqueued，于是这个文件
// 再也不会被重新准入——一次误判变成永久丢文件。
//
// **F-33（T2/T3 夹逼）**：T2 的断言必须是"**一个字节都没读**"（reader.open
// 调用次数为 0），而不是"最终失败了"——后者在"先读再发现变了"的实现上也是绿的，
// 而那正是我们要禁止的形态（白占一个 SDK 槽位、白读 176 MiB）。
//
// ## 为什么用假 reader 而不是真实 .dxd
//
// 这三条判据都是**分支**判据，需要精确控制 partial / 失败 / 中途变化。
// 真实 `.dxd` 给不了 partial（SDK 要么读完要么报错），而"造一个 partial"
// 正是这些用例存在的理由。真实数据的端到端在 S2-08（`p5.e2e_single`）。
//
// DVA_MUTATION：
//   * 把 `read.partial` 分支的 `continue` 删掉（退化成 v2.2 的 `usable++`）→ F-52 三格变红；
//   * 把 `usable == 0` 那条 `return fail(...)` 删掉 → F-53 变红；
//   * 把 T2 的比对删掉 → F-33 的"T2 不读一个字节"变红；
//   * 把 T3 的复核删掉 → F-33 的"T3 作废"变红；
//   * 把 `ledger_.commit` 前的 `resident` 直接丢弃（不 move 进 run）→
//     "解析成功后额度仍在"变红。

#include "dva/application/IngestionService.h"
#include "dva/application/InMemoryIdSource.h"
#include "dva/application/Identity.h"
#include "dva/application/Resource.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DirectoryProbe.h"
#include "dva/application/ports/ReaderFactory.h"

#include <algorithm>
// `std::fabs` 在 GCC 9.3 上必须显式包含：MSVC 的 <algorithm>/<limits> 会间接带进
// <cmath>，所以 Windows 单平台看不到这个缺失。目标平台是麒麟，按标准写。
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <memory>
#include <string>
#include <vector>

#include "evidence.h"

namespace {

using namespace dva::application;
namespace domain = dva::domain;

int failures = 0;

// id 源（P7-A2.5-1 起由外部注入）。这些用例判的是**解析分支**，不判号段，
// 所以共用一条进程内序列：号单调、不撞，但跨进程会归零——那正是
// `InMemoryIdSource` 的适用范围（结果本来就不跨重启）。
InMemoryIdSource g_ids;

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

// ---------------------------------------------------------------- 假文件系统

class FakeProbe final : public IDirectoryProbe
{
public:
    FileStat st;
    /// 第几次 `stat_file` 调用之后开始返回"已变化"（0 = 从不）。
    int change_after_stat_calls = 0;
    int stat_calls = 0;

    bool exists(const std::string &, std::string *) override { return true; }
    std::vector<std::string> list(const std::string &, std::string *) override { return {}; }
    bool stat_file(const std::string &, FileStat *out, std::string *) override
    {
        ++stat_calls;
        *out = st;
        if (change_after_stat_calls > 0 && stat_calls > change_after_stat_calls) {
            out->mtime_unix_ns += 1000; // 文件被改写
        }
        return true;
    }
    bool try_open_read(const std::string &, std::string *) override { return true; }
};

// ---------------------------------------------------------------- 假 reader

/// 单通道的读取剧本。
struct ReadScript
{
    bool ok = true;
    bool partial = false;
    bool cancelled = false;
    std::uint64_t return_count = 0; // 0 = 按请求量
    std::string error;
};

class FakeReader final : public domain::ITestDataReader
{
public:
    /// 通道定义：{sample_count, 是否异步}
    std::vector<std::pair<std::uint64_t, bool>> channel_specs;
    bool probe_ok = true;
    std::string probe_reason;
    bool open_ok = true;
    std::string open_error;
    std::map<domain::ChannelId, ReadScript> scripts; // 缺省 = 读满

    // 观测
    mutable int open_calls = 0;
    mutable int close_calls = 0;
    mutable int read_calls = 0;

    domain::ReaderProbe probe(const domain::SourceRef &, std::string *reason) override
    {
        domain::ReaderProbe p;
        p.can_open = probe_ok;
        p.format = "dxd";
        p.sdk_version = "test";
        p.reason = probe_reason;
        if (reason != nullptr) {
            *reason = probe_reason;
        }
        return p;
    }
    domain::OpenResult open(const domain::SourceRef &src, const domain::OpenOptions &) override
    {
        ++open_calls;
        domain::OpenResult r;
        if (!open_ok) {
            r.error = open_error;
            return r;
        }
        r.ok = true;
        r.run.id = src.path;
        for (std::size_t i = 0; i < channel_specs.size(); ++i) {
            domain::Channel ch;
            ch.id = static_cast<domain::ChannelId>(i);
            ch.native_index = i;
            ch.name = "通道" + std::to_string(i);
            ch.unit = "g";
            ch.sample_count = channel_specs[i].first;
            ch.kind = channel_specs[i].second ? domain::ChannelKind::async
                                              : domain::ChannelKind::sync;
            r.run.channels.push_back(std::move(ch));
        }
        return r;
    }
    std::vector<domain::Channel> channels() const override
    {
        std::vector<domain::Channel> out;
        for (std::size_t i = 0; i < channel_specs.size(); ++i) {
            domain::Channel ch;
            ch.id = static_cast<domain::ChannelId>(i);
            ch.name = "通道" + std::to_string(i);
            ch.unit = "g";
            ch.sample_count = channel_specs[i].first;
            ch.kind = channel_specs[i].second ? domain::ChannelKind::async
                                              : domain::ChannelKind::sync;
            out.push_back(std::move(ch));
        }
        return out;
    }
    domain::ReadResult read_samples(domain::ChannelId ch, std::uint64_t start, std::uint64_t count,
                                    domain::SampleBuffer *out) override
    {
        ++read_calls;
        domain::ReadResult r;
        ReadScript sc;
        const auto it = scripts.find(ch);
        if (it != scripts.end()) {
            sc = it->second;
        }
        if (sc.cancelled) {
            r.cancelled = true;
            return r;
        }
        if (!sc.ok) {
            r.error = sc.error.empty() ? "scripted_failure" : sc.error;
            return r;
        }
        std::uint64_t n = sc.return_count == 0 ? count : sc.return_count;
        n = std::min<std::uint64_t>(n, std::min<std::uint64_t>(count, out->capacity));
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
        r.ok = true;
        r.count = static_cast<std::size_t>(n);
        r.partial = sc.partial || n < count;
        return r;
    }
    void close() override { ++close_calls; }
    void request_cancel() override { }
};

class FakeFactory final : public IReaderFactory
{
public:
    FakeReader *reader = nullptr; // 不拥有：由测试持有，便于读观测值
    bool available_ok = true;
    /// 最近一次 `create()` 收到的路径（`ingest(identity, parse_path)` 的观测点）。
    std::string last_create_path;

    std::unique_ptr<domain::ITestDataReader> create(const std::string &path) override
    {
        // 记录工厂看到的路径：`ingest(identity, parse_path)` 这条重载的全部意义
        // 就是"身份里的路径 ≠ 实际读的路径"，不记下来就没法断言它真的生效了。
        last_create_path = path;

        // 返回一个**不拥有**的包装：测试要读 open_calls/close_calls，
        // 所以真实对象在测试栈上，这里给出它的非拥有视图。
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
    bool available(std::string *reason) const override
    {
        if (!available_ok && reason != nullptr) {
            *reason = "假工厂不可用";
        }
        return available_ok;
    }
};

FileIdentity make_identity(const std::string &path, std::uint64_t size, std::int64_t mtime)
{
    FileIdentity id;
    id.key = make_discovery_key("vol", path, size, mtime);
    id.frozen_at_unix_ns = 1;
    id.identity_version = 2;
    return id;
}

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    const std::string path = "/d/ingest.dxd";
    const std::uint64_t kSize = 4096;
    const std::int64_t kMtime = 123456789;

    // ---- F-52：partial 不得当成功 ----
    {
        ManualClock clock;
        FakeProbe probe;
        probe.st = FileStat{ true, kSize, kMtime, 0 };
        ResourceLedger ledger(1ULL << 30);
        FakeReader reader;
        reader.channel_specs = { { 1000, false }, { 2000, false } };
        // ch0 只返回 600 点并标 partial
        reader.scripts[0] = ReadScript{ true, true, false, 600, "" };
        FakeFactory factory;
        factory.reader = &reader;

        IngestionService svc(factory, probe, ledger, clock, g_ids);
        const IngestOutcome out = svc.ingest(make_identity(path, kSize, kMtime));

        check(out.ok, "F-52：另一通道正常 → 整体成功（单通道失败不废整文件）");
        check(out.run.samples.count(0) == 0, "F-52：partial 通道**不出现在** samples 里");
        check(out.run.samples.count(1) == 1, "F-52：正常通道在 samples 里");
        check(out.run.stats.at(0).valid == false, "F-52：partial 通道被标无效");
        check(out.run.stats.at(0).invalid_reason.find("read_partial:600/1000") != std::string::npos,
              "F-52：原因点名了实际/请求点数（不是笼统一句失败）");
        check(out.run.stats.at(0).consistent(), "F-52：无效通道必有原因（consistent）");
        bool has_truncated = false;
        for (const auto &d : out.run.diagnostics) {
            if (d.code == "channel_partial" && d.truncated) {
                has_truncated = true;
            }
        }
        check(has_truncated, "F-52：诊断里有 truncated 标志（标志位，不是文案）");
        check(reader.close_calls == 1, "F-05：reader 被关闭一次");
        check(out.run.usable_channel_count() == 1, "F-52：可用通道数 1");
        check(out.run.invalid_channel_count() == 1, "F-52：无效通道数 1");
    }

    // ---- F-52 极端：唯一的通道 partial → 整体失败（不产出"看起来完整"的结果）----
    {
        ManualClock clock;
        FakeProbe probe;
        probe.st = FileStat{ true, kSize, kMtime, 0 };
        ResourceLedger ledger(1ULL << 30);
        FakeReader reader;
        reader.channel_specs = { { 1000, false } };
        reader.scripts[0] = ReadScript{ true, true, false, 999, "" };
        FakeFactory factory;
        factory.reader = &reader;

        IngestionService svc(factory, probe, ledger, clock, g_ids);
        const IngestOutcome out = svc.ingest(make_identity(path, kSize, kMtime));
        check(!out.ok, "F-52：唯一通道 partial → 失败");
        check(out.failure.code == IngestErrorCode::kNoUsableChannel,
              "F-52：错误码是 no_usable_channel");
        check(out.run.samples.empty(), "F-52：失败时没有产出任何样本");
        check(!out.failure.retryable(), "F-52：no_usable_channel 不可重试");
    }

    // ---- F-53：无通道 / 全无效都必须明确失败 ----
    {
        ManualClock clock;
        FakeProbe probe;
        probe.st = FileStat{ true, kSize, kMtime, 0 };
        ResourceLedger ledger(1ULL << 30);
        FakeReader reader; // channels 为空
        FakeFactory factory;
        factory.reader = &reader;
        IngestionService svc(factory, probe, ledger, clock, g_ids);
        const IngestOutcome out = svc.ingest(make_identity(path, kSize, kMtime));
        check(!out.ok, "F-53：无通道 → 失败");
        check(out.failure.code == IngestErrorCode::kNoChannel, "F-53：错误码是 no_channel");
        check(reader.close_calls == 1, "F-53：失败路径也关闭了 reader");
    }

    {
        ManualClock clock;
        FakeProbe probe;
        probe.st = FileStat{ true, kSize, kMtime, 0 };
        ResourceLedger ledger(1ULL << 30);
        FakeReader reader;
        reader.channel_specs = { { 1000, false }, { 0, false } }; // ch1 点数为 0 → 无效
        reader.scripts[0] = ReadScript{ false, false, false, 0, "sdk_boom" };
        FakeFactory factory;
        factory.reader = &reader;
        IngestionService svc(factory, probe, ledger, clock, g_ids);
        const IngestOutcome out = svc.ingest(make_identity(path, kSize, kMtime));
        check(!out.ok, "F-53：全部通道无效 → 失败");
        check(out.failure.code == IngestErrorCode::kNoUsableChannel,
              "F-53：错误码是 no_usable_channel（不是 internal）");
        check(out.run.samples.empty(), "F-53：不产出空 ParsedRun");
    }

    // ---- 打开失败 / 格式不支持 ----
    {
        ManualClock clock;
        FakeProbe probe;
        probe.st = FileStat{ true, kSize, kMtime, 0 };
        ResourceLedger ledger(1ULL << 30);
        FakeReader reader;
        reader.probe_ok = false;
        reader.probe_reason = "不是 .dxd 数据集";
        FakeFactory factory;
        factory.reader = &reader;
        IngestionService svc(factory, probe, ledger, clock, g_ids);
        const IngestOutcome out = svc.ingest(make_identity(path, kSize, kMtime));
        check(!out.ok && out.failure.code == IngestErrorCode::kUnsupportedFormat,
              "格式不支持 → unsupported_format");
        check(out.failure.message_zh.find("不是 .dxd") != std::string::npos,
              "格式不支持 → 原因原样上屏");
        check(reader.open_calls == 0, "格式不支持 → 根本不去 open");
    }

    {
        ManualClock clock;
        FakeProbe probe;
        probe.st = FileStat{ true, kSize, kMtime, 0 };
        ResourceLedger ledger(1ULL << 30);
        FakeReader reader;
        reader.channel_specs = { { 10, false } };
        reader.open_ok = false;
        reader.open_error = "SDK 打不开";
        FakeFactory factory;
        factory.reader = &reader;
        IngestionService svc(factory, probe, ledger, clock, g_ids);
        const IngestOutcome out = svc.ingest(make_identity(path, kSize, kMtime));
        check(!out.ok && out.failure.code == IngestErrorCode::kOpenFailed,
              "打开失败 → open_failed");
        check(reader.close_calls == 1, "打开失败 → reader 仍然被关闭");
    }

    // ---- F-33：T2 一个字节都不读 ----
    {
        ManualClock clock;
        FakeProbe probe;
        probe.st = FileStat{ true, kSize, kMtime, 0 };
        ResourceLedger ledger(1ULL << 30);
        FakeReader reader;
        reader.channel_specs = { { 1000, false } };
        FakeFactory factory;
        factory.reader = &reader;
        IngestionService svc(factory, probe, ledger, clock, g_ids);

        // 冻结身份里的 size 与磁盘上的不一致（准入后被追加了内容）
        const IngestOutcome out = svc.ingest(make_identity(path, kSize - 1, kMtime));
        check(!out.ok, "F-33：T2 检测到变化 → 失败");
        check(out.failure.code == IngestErrorCode::kChangedSinceAdmission,
              "F-33：错误码是 changed_since_admission");
        check(out.failure.retryable(), "F-33：changed_since_admission 可重试");
        check(reader.open_calls == 0, "F-33：T2 失败时**一个字节都没读**（open 调用 0 次）");
        check(reader.read_calls == 0, "F-33：T2 失败时 read 调用 0 次");
        check(ledger.snapshot().used_total == 0, "F-33：T2 失败不占额度");
    }

    // ---- F-33：T3 读取期间变化 → 结果作废 ----
    {
        ManualClock clock;
        FakeProbe probe;
        probe.st = FileStat{ true, kSize, kMtime, 0 };
        probe.change_after_stat_calls = 1; // 第二次 stat（T3）时报告已变化
        ResourceLedger ledger(1ULL << 30);
        FakeReader reader;
        reader.channel_specs = { { 1000, false } };
        FakeFactory factory;
        factory.reader = &reader;
        IngestionService svc(factory, probe, ledger, clock, g_ids);
        const IngestOutcome out = svc.ingest(make_identity(path, kSize, kMtime));
        check(!out.ok, "F-33：T3 检测到变化 → 失败");
        check(out.failure.code == IngestErrorCode::kChangedDuringRead,
              "F-33：错误码是 changed_during_read");
        check(out.run.samples.empty(), "F-33：T3 失败时本次结果作废（不产出样本）");
        check(reader.read_calls == 1, "F-33：T3 是**读完之后**才判的（read 已发生）");
        check(ledger.snapshot().used_total == 0, "F-31：T3 失败后额度已归还");
        check(ledger.snapshot().reserved_total == 0, "F-31：T3 失败后预留归零");
    }

    // ---- 取消 ----
    {
        ManualClock clock;
        FakeProbe probe;
        probe.st = FileStat{ true, kSize, kMtime, 0 };
        ResourceLedger ledger(1ULL << 30);
        FakeReader reader;
        reader.channel_specs = { { 1000, false } };
        reader.scripts[0] = ReadScript{ false, false, true, 0, "" };
        FakeFactory factory;
        factory.reader = &reader;
        IngestionService svc(factory, probe, ledger, clock, g_ids);
        const IngestOutcome out = svc.ingest(make_identity(path, kSize, kMtime));
        check(!out.ok && out.failure.code == IngestErrorCode::kCancelled, "取消 → cancelled");
        check(!out.failure.retryable(), "取消不可重试（不是「再试一次就好」）");
        check(ledger.snapshot().used_total == 0 && ledger.snapshot().reserved_total == 0,
              "F-31：取消后额度全部归还");
    }

    // ---- 预算不足：不降级为部分通道 ----
    {
        ManualClock clock;
        FakeProbe probe;
        probe.st = FileStat{ true, kSize, kMtime, 0 };
        ResourceLedger ledger(64); // 只够 8 个 double
        FakeReader reader;
        reader.channel_specs = { { 1000, false } };
        FakeFactory factory;
        factory.reader = &reader;
        IngestionService svc(factory, probe, ledger, clock, g_ids);
        const IngestOutcome out = svc.ingest(make_identity(path, kSize, kMtime));
        check(!out.ok && out.failure.code == IngestErrorCode::kResourceExhausted,
              "预算不足 → resource_exhausted");
        check(out.failure.retryable(), "预算不足可重试（释放后就能跑）");
        check(out.run.samples.empty(), "预算不足 → **不**降级为只读部分通道");
        check(reader.read_calls == 0, "预算不足 → 一个通道都没读");
    }

    // ---- 成功路径：额度真的被占用，且随 ParsedRun 析构归还 ----
    {
        ManualClock clock;
        FakeProbe probe;
        probe.st = FileStat{ true, kSize, kMtime, 0 };
        ResourceLedger ledger(1ULL << 30);
        FakeReader reader;
        reader.channel_specs = { { 1000, false }, { 500, true } };
        FakeFactory factory;
        factory.reader = &reader;
        IngestionService svc(factory, probe, ledger, clock, g_ids);

        {
            const IngestOutcome out = svc.ingest(make_identity(path, kSize, kMtime));
            check(out.ok, "成功路径：ok");
            check(out.run.samples.size() == 2, "成功路径：两个通道都有样本");
            // 同步 1000*8 + 异步 500*8*2 = 8000 + 8000 = 16000
            check(out.run.peak_bytes == 16000, "成功路径：peak_bytes = 16000（含时间戳）");
            const LedgerSnapshot snap = ledger.snapshot();
            check(snap.used_total > 0, "F-31：解析成功后额度确实被占用（不是 0）");
            check(snap.used[static_cast<std::size_t>(ResourceClass::kParseResident)] == 16000,
                  "F-31：kParseResident 实占 16000");
            check(out.run.stats.at(1).sample_count == 500, "统计：异步通道 500 点");
            check(out.run.run.channels.size() == 2, "TestRun 里 2 个通道");
        }
        // ParsedRun 已析构 → 票归还
        check(ledger.snapshot().used_total == 0, "F-31：ParsedRun 析构后额度归零");
        check(ledger.invariant_holds(), "F-31：账本不变式成立");
    }

    // ---- 统计定义 ----
    {
        const std::vector<double> v = { 1.0, 2.0, 3.0, std::numeric_limits<double>::quiet_NaN() };
        const ChannelStats st = compute_channel_stats(v);
        check(st.sample_count == 4, "统计：样本数 4");
        check(st.nan_count == 1, "统计：NaN 计数 1");
        check(st.min == 1.0 && st.max == 3.0, "统计：min/max 忽略 NaN");
        check(std::fabs(st.mean - 2.0) < 1e-12, "统计：mean 用有限值个数做分母");
        check(st.valid, "统计：含 NaN 本身不判无效（策略由上层定）");

        const std::vector<double> all_nan(3, std::numeric_limits<double>::quiet_NaN());
        const ChannelStats bad = compute_channel_stats(all_nan);
        check(bad.nan_count == 3 && bad.valid,
              "统计：全 NaN 的 valid 由解析服务决定，不由统计函数决定");
    }

    // ---- 工厂不可用 ----
    {
        ManualClock clock;
        FakeProbe probe;
        probe.st = FileStat{ true, kSize, kMtime, 0 };
        ResourceLedger ledger(1ULL << 30);
        FakeReader reader;
        FakeFactory factory;
        factory.reader = &reader;
        factory.available_ok = false;
        IngestionService svc(factory, probe, ledger, clock, g_ids);
        const IngestOutcome out = svc.ingest(make_identity(path, kSize, kMtime));
        check(!out.ok && out.failure.code == IngestErrorCode::kUnsupportedFormat,
              "工厂不可用 → unsupported_format（能力缺失，不是参数错）");
    }

    // ---- "先归档后解析"：身份是源文件，读的是本地副本 ----
    //
    // 这条用例的靶子是"实现偷偷忽略了 parse_path"。忽略之后一切仍然成功——
    // reader 会去读源路径（在网络共享上就是那条慢路径），而所有"成功"断言
    // 依然绿。所以判据必须落在**工厂看到的路径**上，不能落在 `out.ok` 上。
    {
        ManualClock clock;
        FakeProbe probe;
        probe.st = FileStat{ true, kSize, kMtime, 0 };
        ResourceLedger ledger(1ULL << 30);
        FakeReader reader;
        reader.channel_specs = { { 1000, false } };
        FakeFactory factory;
        factory.reader = &reader;

        const std::string source = "//server/share/源数据.dxd";
        const std::string copy = "C:/archive/Item_3/源数据.dxd";

        IngestionService svc(factory, probe, ledger, clock, g_ids);
        const IngestOutcome out = svc.ingest(make_identity(source, kSize, kMtime), copy);

        check(out.ok, "副本解析：成功");
        check(factory.last_create_path == copy,
              "副本解析：reader 打开的是**副本**路径，不是身份里的源路径");
        check(out.run.source_path == copy, "副本解析：ParsedRun.source_path 指向副本");
        check(out.run.identity.key.canonical_path == source,
              "副本解析：身份仍是源文件（去重/台账/追溯用它，不能跟着路径走）");

        bool has_copy_note = false;
        for (const auto &d : out.run.diagnostics) {
            if (d.code == "parsed_from_copy") {
                has_copy_note = true;
            }
        }
        check(has_copy_note, "副本解析：诊断里有 parsed_from_copy（说明读的不是身份路径）");

        // 默认重载必须回到老行为：读身份里的路径。若两个重载被写成同一个，
        // 上面几条会绿而这条会红——这正是"重载存在"的可证伪点。
        const IngestOutcome plain = svc.ingest(make_identity(source, kSize, kMtime));
        check(plain.ok, "默认重载：成功");
        check(factory.last_create_path == source,
              "默认重载：reader 打开的是身份里的路径（没有被副本逻辑污染）");
        check(plain.run.source_path == source, "默认重载：source_path 就是身份路径");
        bool plain_note = false;
        for (const auto &d : plain.run.diagnostics) {
            if (d.code == "parsed_from_copy") {
                plain_note = true;
            }
        }
        check(!plain_note, "默认重载：没有 parsed_from_copy 诊断");
    }

    // ---- 九个错误码都有稳定字符串 ----
    {
        const IngestErrorCode all[] = {
            IngestErrorCode::kChangedSinceAdmission,
            IngestErrorCode::kChangedDuringRead,
            IngestErrorCode::kUnsupportedFormat,
            IngestErrorCode::kOpenFailed,
            IngestErrorCode::kNoChannel,
            IngestErrorCode::kNoUsableChannel,
            IngestErrorCode::kResourceExhausted,
            IngestErrorCode::kCancelled,
            IngestErrorCode::kInternal,
        };
        std::set<std::string> names;
        for (const IngestErrorCode c : all) {
            names.insert(to_string(c));
        }
        check(names.size() == 9, "九个 IngestErrorCode 的字符串互不相同");
        check(names.count("unknown") == 0, "没有 unknown");
    }

    // ---- P7-A2.5-1：run 号来自**注入的端口**，不是实例内计数器 ----
    //
    // 判据必须写成"号**等于**源给的那个号"。只断言"号非零"是不够的：
    // 计数器也非零，那样改回计数器这条仍然绿——而"改回计数器"正是要防的变异。
    {
        struct FixedRunIds final : IRunIdSource
        {
            TestRunId next_run() override { return 9001; }
        };

        ManualClock clock;
        FakeProbe probe;
        probe.st = FileStat{ true, kSize, kMtime, 0 };
        ResourceLedger ledger(1ULL << 30);
        FakeReader reader;
        reader.channel_specs = { { 1000, false } };
        FakeFactory factory;
        factory.reader = &reader;

        FixedRunIds fixed;
        IngestionService svc(factory, probe, ledger, clock, fixed);
        const IngestOutcome out = svc.ingest(make_identity(path, kSize, kMtime));

        check(out.ok, "A2.5：注入定值源时解析应成功");
        check(out.run.run_id == 9001,
              "A2.5：run_id 必须取自注入的源（改回 next_run_id_++ 这条会红）");
    }

    evidence.set_failures(failures);
    if (failures != 0) {
        std::printf("\n%d 条断言失败\n", failures);
        return 1;
    }
    std::printf("\n全部通过\n");
    return 0;
}
