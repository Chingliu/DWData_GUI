// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 解析服务实现（P5-S2-03）。

#include "dva/application/IngestionService.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace dva {
namespace application {

namespace {

/// 无效通道的标记。**不用 `{0,0,0}` 哨兵**（§10.3 三个必须坚持的点之三）。
ChannelStats invalid_stats(std::string reason)
{
    ChannelStats st;
    st.valid = false;
    st.invalid_reason = std::move(reason);
    return st;
}

} // namespace

ChannelStats compute_channel_stats(const std::vector<double> &samples)
{
    ChannelStats st;
    st.sample_count = samples.size();
    if (samples.empty()) {
        // 空样本**不是**无效：0 点的通道是合法状态（`ChannelQuality::empty`）。
        // 判"可用/不可用"是调用方的事（`kNoUsableChannel` 按 usable 计数）。
        st.valid = true;
        return st;
    }

    double lo = std::numeric_limits<double>::infinity();
    double hi = -std::numeric_limits<double>::infinity();
    double sum = 0.0;
    double sq = 0.0;
    std::uint64_t finite = 0;
    for (const double v : samples) {
        if (std::isnan(v)) {
            ++st.nan_count;
            continue;
        }
        if (std::isinf(v)) {
            ++st.inf_count;
            continue;
        }
        ++finite;
        lo = std::min(lo, v);
        hi = std::max(hi, v);
        sum += v;
        sq += v * v;
    }
    if (finite == 0) {
        // 全是 NaN/Inf：min/max 保持 0 而不是 ±inf——inf 会污染下游的
        // 归一化与坐标轴范围，而"没有有限值"这件事已经由计数表达了。
        st.min = 0.0;
        st.max = 0.0;
        st.mean = 0.0;
        st.rms = 0.0;
        return st;
    }
    st.min = lo;
    st.max = hi;
    st.mean = sum / static_cast<double>(finite);
    // RMS 用**有限值个数**做分母，与 mean 一致。用 samples.size() 会把 NaN
    // 当成 0 参与平均，rms 于是随缺失比例下降——那是"看起来更小"的假象。
    st.rms = std::sqrt(sq / static_cast<double>(finite));
    return st;
}

IngestionService::IngestionService(IReaderFactory &factory, IDirectoryProbe &probe,
                                   ResourceLedger &ledger, IClock &clock, IRunIdSource &ids)
    : factory_(factory), probe_(probe), ledger_(ledger), clock_(clock), ids_(ids)
{
}

IngestOutcome IngestionService::ingest(const FileIdentity &identity, StopToken stop,
                                       IngestProgress on_progress)
{
    return ingest(identity, identity.key.canonical_path, stop, std::move(on_progress));
}

IngestOutcome IngestionService::ingest(const FileIdentity &identity, const std::string &parse_path,
                                       StopToken stop, IngestProgress on_progress)
{
    IngestOutcome out;
    const std::int64_t t0 = clock_.monotonic_ms();

    const auto fail = [&](IngestErrorCode code, std::string msg, std::string detail = {}) {
        IngestFailure f;
        f.code = code;
        f.message_zh = std::move(msg);
        f.detail = std::move(detail);
        out.ok = false;
        out.failure = std::move(f);
        ++failed_files_;
        return std::move(out);
    };

    const std::string src = parse_path;
    if (src.empty()) {
        return fail(IngestErrorCode::kInternal, "身份里没有规范化路径");
    }

    // ---- T2：与 T1 冻结值比对，不相等即中止，**一个字节都不读** ----
    //
    // 这一步在 `create()` 之前做：reader 一旦造出来就会占一个 SDK 槽位
    // （全局只有 8 个），"先开再发现文件变了"会白占一个槽位。
    FileStat st2;
    std::string stat_err;
    if (!probe_.stat_file(src, &st2, &stat_err)) {
        return fail(IngestErrorCode::kInternal, "读取文件属性失败", stat_err);
    }
    if (!st2.exists) {
        // 准入后被删了。语义上属于"变了"（可重试），不是内部错误。
        return fail(IngestErrorCode::kChangedSinceAdmission, "准入后文件已消失");
    }
    if (st2.size != identity.key.size || st2.mtime_unix_ns != identity.key.mtime_unix_ns) {
        return fail(IngestErrorCode::kChangedSinceAdmission, "准入后文件已变化，重新准入",
                    "size " + std::to_string(identity.key.size) + " → " + std::to_string(st2.size));
    }
    if (stop.stop_requested()) {
        return fail(IngestErrorCode::kCancelled, "解析被取消");
    }

    // ---- 造 reader（RAII：任何出口都会 close）----
    std::string factory_err;
    if (!factory_.available(&factory_err)) {
        return fail(IngestErrorCode::kUnsupportedFormat, "读取器不可用", factory_err);
    }
    std::unique_ptr<domain::ITestDataReader> reader = factory_.create(src);
    if (reader == nullptr) {
        return fail(IngestErrorCode::kInternal, "创建读取器失败");
    }

    // §10.3 的 `guard on_exit: reader->close()`——**显式的**，不靠析构。
    //
    // 为什么不靠 `~ITestDataReader`：那个虚析构在端口里是 `= default`，
    // 它不承诺调用 `close()`。适配器可以自己兜（`PluginTestDataReader` 就兜了），
    // 但"服务依赖每个实现都记得兜"是 F-05 最典型的失守方式——换一个实现、
    // 或者某个实现在某条路径上提前 `return`，槽位就漏了，而且**没有症状**。
    // 所以关闭责任放在**调用方**（这里），析构只是第二道。
    struct CloseGuard
    {
        domain::ITestDataReader *reader;
        ~CloseGuard()
        {
            if (reader != nullptr) {
                reader->close();
            }
        }
    } close_guard{ reader.get() };

    domain::SourceRef source;
    source.path = src;
    source.size = identity.key.size;
    source.mtime_unix = identity.key.mtime_unix_ns / 1000000000LL;

    std::string why;
    const domain::ReaderProbe probed = reader->probe(source, &why);
    if (!probed.can_open) {
        // "打不开"分两种：格式不认识（不可重试）与 SDK 缺失/被占用（能力问题）。
        // 两者都归 `kUnsupportedFormat`——`IngestErrorCode` 只有 9 个值，
        // 而"重试能不能解决"由 `retryable()` 决定，这里如实写进 detail。
        return fail(IngestErrorCode::kUnsupportedFormat, why.empty() ? "格式不支持或无法打开" : why,
                    probed.format);
    }

    domain::OpenOptions opt;
    const domain::OpenResult opened = reader->open(source, opt);
    if (!opened.ok) {
        return fail(IngestErrorCode::kOpenFailed,
                    opened.error.empty() ? "打开文件失败" : opened.error);
    }

    // ---- 通道表 ----
    const std::vector<domain::Channel> chans = reader->channels();
    if (chans.empty()) {
        // **必须明确失败**（F-53）：一个"成功但没有通道"的 ParsedRun 会让下游
        // 把"文件坏了"显示成"没有数据"，而且 M2 已经把它标成 kEnqueued，
        // 于是这个文件再也不会被重新准入。
        return fail(IngestErrorCode::kNoChannel, "文件里没有可用的通道",
                    "原生通道数 " + std::to_string(opened.run.channels.size()));
    }

    // ---- kParseResident 预留：**分配前**按估算申请 ----
    std::uint64_t est_bytes = 0;
    for (const domain::Channel &ch : chans) {
        const bool has_ts = ch.kind == domain::ChannelKind::async;
        est_bytes += ch.sample_count * 8ULL * (has_ts ? 2ULL : 1ULL);
    }
    std::optional<ResourceTicket> resident =
            ledger_.reserve(est_bytes, ResourceClass::kParseResident);
    if (!resident.has_value()) {
        // **不降级为"只读部分通道"**：那会造出一个"看起来完整其实缺通道"的结果，
        // 比失败更糟（§10.3 超预算一行）。
        return fail(IngestErrorCode::kResourceExhausted, "解析数据预算不足",
                    "需要 " + std::to_string(est_bytes) + " 字节");
    }

    ParsedRun run;
    // 号从端口取（P7-A2.5）。**分配即消耗**：这里拿到号之后若解析失败，
    // 这个号就永久空缺——不回收，因为复用会让"昨天删掉的 run 5"与"今天的 run 5"
    // 指向不同数据（`IdSource.h` 契约第 2 条）。
    run.run_id = ids_.next_run();
    run.run = opened.run;
    run.source_path = src;
    run.identity = identity;
    run.parse_ms = 0;

    // 读的不是身份里那个路径 → 留一条诊断。
    //
    // 这不是"顺便记一笔"：结果追溯里"输入是哪份文件"与"读的是哪份副本"必须
    // 都能回答。没有这条诊断时，用户看到 `source_path` 指向归档目录，会以为
    // 身份也被改过（而身份里仍是源路径）——两者不一致本身就是要说清楚的事实。
    if (src != identity.key.canonical_path) {
        Diagnostic diag;
        diag.code = "parsed_from_copy";
        diag.message = "解析的是归档副本（源：" + identity.key.canonical_path + "）";
        run.diagnostics.push_back(std::move(diag));
    }

    std::uint64_t actual_bytes = 0;
    std::size_t usable = 0;
    std::size_t done = 0;

    for (const domain::Channel &ch : chans) {
        const std::uint64_t total = ch.sample_count;
        // 0 点或超过 SDK 上限：标记无效并**点名原因**，不写 `{0,0,0}` 哨兵。
        if (total == 0) {
            run.stats[ch.id] = invalid_stats("sdk_count_invalid:0");
            ++done;
            continue;
        }
        if (total >= kSdkChannelLimit) {
            run.stats[ch.id] = invalid_stats("sdk_count_invalid:over_limit");
            ++done;
            continue;
        }

        if (stop.stop_requested()) {
            // reader 的 RAII 会 close；resident 票在 `out` 析构时归还。
            return fail(IngestErrorCode::kCancelled, "解析被取消");
        }

        const bool has_ts = ch.kind == domain::ChannelKind::async;
        std::vector<double> buf(static_cast<std::size_t>(total), 0.0);
        std::vector<double> ts;
        if (has_ts) {
            ts.assign(static_cast<std::size_t>(total), 0.0);
        }

        domain::SampleBuffer sb;
        sb.data = buf.data();
        sb.capacity = buf.size();
        if (has_ts) {
            sb.ts_s = ts.data();
            sb.ts_capacity = ts.size();
        }

        const domain::ReadResult read = reader->read_samples(ch.id, 0, total, &sb);
        if (read.cancelled) {
            return fail(IngestErrorCode::kCancelled, "解析被取消");
        }
        if (!read.ok) {
            run.stats[ch.id] = invalid_stats("read_failed:" + read.error);
            ++done;
            continue;
        }

        // ★ F-52：partial **不得**当成功。
        //
        // 旧实现（v2.2 伪代码）在这里只 warn 就 `usable++`，于是"少读了 5 万个点"
        // 变成一个"看起来完整"的通道。少读了就是少读了：标 invalid、进诊断、
        // **不进 samples**，让下游根本拿不到这个通道，而不是拿到一个短的。
        if (read.partial || read.count != total) {
            run.stats[ch.id] = invalid_stats("read_partial:" + std::to_string(read.count) + "/"
                                             + std::to_string(total));
            Diagnostic diag;
            diag.code = "channel_partial";
            diag.message = "通道 " + std::to_string(ch.id) + " 只读到 " + std::to_string(read.count)
                    + "/" + std::to_string(total) + " 点";
            // `truncated` 是**标志位而不是文案**（Result.h 的设计理由）：
            // 旧系统的静默截断之所以能长期存在，就是因为截断只写进了日志文本。
            diag.truncated = true;
            run.diagnostics.push_back(std::move(diag));
            ++done;
            continue;
        }

        buf.resize(static_cast<std::size_t>(read.count));
        ChannelStats st = compute_channel_stats(buf);
        if (st.nan_count == st.sample_count) {
            // 全 NaN：数据在，但没有一个可用值。标无效但**保留样本**——
            // "全 NaN"与"没读到"是两件事，前者是传感器掉线（可诊断），
            // 后者是 IO 失败。丢掉前者会让用户看不到"通道确实存在"。
            st.valid = false;
            st.invalid_reason = "all_nan";
        }
        run.stats[ch.id] = st;
        run.samples[ch.id] = std::move(buf);
        actual_bytes += read.count * 8ULL * (has_ts ? 2ULL : 1ULL);
        ++usable;
        ++done;
        if (on_progress) {
            on_progress(static_cast<double>(done) / static_cast<double>(chans.size()));
        }
    }

    if (usable == 0) {
        // F-53：有通道但全部无效 → 明确失败，不产出空 ParsedRun。
        std::string why_all = "所有通道均不可用（共 " + std::to_string(chans.size()) + " 个）";
        return fail(IngestErrorCode::kNoUsableChannel, why_all);
    }
    if (stop.stop_requested()) {
        return fail(IngestErrorCode::kCancelled, "解析被取消");
    }

    // ---- T3：读取结束再取一次；变了则本次结果**作废** ----
    FileStat st3;
    std::string stat3_err;
    if (!probe_.stat_file(src, &st3, &stat3_err)) {
        return fail(IngestErrorCode::kInternal, "读取后无法复核文件属性", stat3_err);
    }
    if (!st3.exists || st3.size != identity.key.size
        || st3.mtime_unix_ns != identity.key.mtime_unix_ns) {
        return fail(IngestErrorCode::kChangedDuringRead, "读取期间文件已变化，本次结果作废");
    }

    // 预留转实占，然后把票**转移**进 ParsedRun。
    //
    // 顺序不能反：先 `commit` 再 `std::move`。若先 move 再 commit，
    // `commit` 拿到的是 `run.resident_ticket`，而局部 `resident` 已经空了，
    // 于是票的 `owns` 状态与账本记账分家——那正是 F-48 断言"转移前后总量不变"
    // 要抓的双重释放来源。
    ledger_.commit(*resident, actual_bytes);
    run.resident_ticket = std::move(*resident);

    run.peak_bytes = actual_bytes;
    run.parse_ms = static_cast<std::uint64_t>(clock_.monotonic_ms() - t0);

    // ④ 耗时/点数/峰值内存进诊断（§10.3 后置条件之四）。
    {
        Diagnostic diag;
        diag.code = "parse_summary";
        diag.message = "解析 " + std::to_string(run.samples.size()) + " 个通道、"
                + std::to_string(actual_bytes) + " 字节、" + std::to_string(run.parse_ms) + " ms";
        run.diagnostics.push_back(std::move(diag));
    }

    out.ok = true;
    out.run = std::move(run);
    ++parsed_files_;
    return out;
}

} // namespace application
} // namespace dva
