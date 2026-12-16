// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `PluginTestDataReader` 实现（P5-S2-01）。
//
// 与 `tests/dxd/io_dxd_smoke.cpp` 的关系：那个测试直接调插件，验证的是
// **插件**是否符合 IO 契约；本文件是**宿主侧**的翻译层，验证的是"应用层拿到
// 的 `TestRun` / `ReadResult` 是否与插件事实一致"。两者不可互相替代——
// 插件对了不等于翻译对了（名字方向、单位、kind 映射都是翻译层的事）。

#include "adapters/reader.h"

#include "dva/application/Ingestion.h"
#include "dva/bridge/Value.h"
#include "dva/platform/Process.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

namespace dva {
namespace app {

// 计数器在 `application` 命名空间里定义（端口那一侧），这里只是把名字引进来，
// 免得每处调用都写全限定名。**不重新定义**：F-05 的事实源必须只有一处。
using application::reader_lifecycle_counters;

namespace {

using bridge::value;

// ---------------------------------------------------------------- 两段式打开（DEV-012）
//
// 背景：`DWOpenDataFile` 在"头部完好、载荷被截断"的 `.dxd` 上**段错误**，且崩在
// SDK 内部——`try/catch` 接不住原生访问违例，麒麟的 GCC 9.3 也没有 SEH 可用。
// 纯 C++ 代码在本进程内**无法**兜住它（这条不是推测，见 DEV-012 的实测）。
//
// 所以分两段：
//   第一段  派一个一次性子进程跑**同一段** `io.probe`（= open + close），
//           宿主只看退出码。崩了，死的是子进程，宿主只拿到一个 0xC0000005。
//   第二段  子进程没崩 → 进程内 probe 对**同一份字节**走**同一条代码路径**，
//           确定性通过。
//
// 这不是"抽样"：同一文件、同一 SDK、同一段代码，唯一变量是进程。
//
// 残余风险（登记在 DEV-012，本文件不假装解决）：
//   * 两次打开之间文件被改写（TOCTOU）。M2 的 stat 稳定窗口挡掉了绝大多数，
//     只剩"恰好在这几十毫秒里被改写"。
//   * 打开成功之后 `io.read` 若也崩，本机制不覆盖。实测崩溃点在 open 内。
//
// 为什么不做"头部预检"代替它：段表确实存在，但它能推出来的文件下界比 SDK 的
// 崩溃阈值低 31 字节（收紧到"最后非零字节"仍低 5 字节），盲区实测存在，
// 详见 DEV-012 与 `tools/dxd_layout_probe.py`。

/// 子进程的退出码契约，与 `apps/dxd_rehearsal/main.cpp` 一一对应。
constexpr int kRehearsalCanOpen = 0;
constexpr int kRehearsalRejected = 3;
constexpr int kRehearsalEnvProblem = 2;
constexpr int kRehearsalUsage = 4;

/// 超时给足：108 MB 的 `.dxd` 打开约 0.1 s，但网络盘/杀软扫描能拖到秒级。
/// 超时不是"性能参数"，是"被调方挂住时的止损"。
constexpr std::uint64_t kRehearsalTimeoutMs = 30000;

enum class Rehearsal {
    kSafe, ///< 子进程跑完了 probe 且没崩 → 进程内调用对同一份字节是安全的
    kCrashed, ///< 子进程在 probe 里崩了 → **绝不能**在进程内再试
    kNoHelper, ///< 找不到/起不来子进程 → 没验证（降级，但必须留痕）
    kHelperMisbehaved ///< 子进程正常退出但退出码不认识 → 没验证（降级，必须留痕）
};

bool rehearsal_disabled()
{
    const char *v = std::getenv("DVA_DXD_REHEARSAL");
    return v != nullptr && v[0] == '0';
}

std::string rehearsal_exe()
{
    // 环境变量优先：测试程序与产品可执行文件不在同一目录。
    // 与 `DVA_MCR_WORKER` 同一套约定（`engine.matlab` 的 worker_path）。
    const char *override_path = std::getenv("DVA_DXD_REHEARSAL_EXE");
    if (override_path != nullptr && override_path[0] != '\0') {
        return std::string(override_path);
    }
    return platform::sibling_executable("dva_dxd_rehearsal");
}

Rehearsal rehearse(const std::string &plugin_path, const std::string &file, std::string *why)
{
    if (why != nullptr) {
        why->clear();
    }
    if (rehearsal_disabled()) {
        if (why != nullptr) {
            *why = "两段式打开被 DVA_DXD_REHEARSAL=0 关闭（文件未经隔离验证）";
        }
        return Rehearsal::kNoHelper;
    }
    const std::string exe = rehearsal_exe();
    if (exe.empty()) {
        if (why != nullptr) {
            *why = "找不到探测子进程 dva_dxd_rehearsal（部署不完整，文件未经隔离验证）";
        }
        return Rehearsal::kNoHelper;
    }

    const platform::ProcessResult r =
            platform::run_and_wait(exe, { plugin_path, file }, kRehearsalTimeoutMs);
    switch (r.outcome) {
    case platform::ProcessOutcome::kCrashed:
        if (why != nullptr) {
            *why = "读取器打开该文件时崩溃（多半是文件写入未完成或已损坏）：" + r.why;
        }
        return Rehearsal::kCrashed;
    case platform::ProcessOutcome::kSpawnFailed:
        if (why != nullptr) {
            *why = "探测子进程起不来：" + r.why;
        }
        return Rehearsal::kNoHelper;
    case platform::ProcessOutcome::kExited:
        break;
    }

    if (r.exit_code == kRehearsalCanOpen || r.exit_code == kRehearsalRejected
        || r.exit_code == kRehearsalEnvProblem) {
        return Rehearsal::kSafe;
    }
    if (why != nullptr) {
        *why = "探测子进程返回未知退出码 " + std::to_string(r.exit_code) + "（文件未经隔离验证）";
    }
    return Rehearsal::kHelperMisbehaved;
}

/// `dva_channel_desc` 的字段顺序与 ABI 头一致；这里不重新声明结构，直接用
/// ABI 的类型——**翻译层不得有第二份描述符定义**（那会让布局漂移无处发现）。
constexpr std::uint32_t kFileFields = 5;

domain::ChannelKind to_channel_kind(std::uint32_t kind) noexcept
{
    switch (kind) {
    case DVA_CH_ASYNC:
        return domain::ChannelKind::async;
    case DVA_CH_SCALAR:
        return domain::ChannelKind::scalar;
    case DVA_CH_SYNC:
    default:
        // 未知 kind（>= 3）按 sync 处理是**错的**：契约 §5.4.3 的"前置 2"
        // 明确要求未知类型保守映射成 async（避免用错时间轴）。插件侧已经这么
        // 做了，这里再兜一次是为了"插件换了实现也不至于把未知轴当等间隔"。
        return kind == DVA_CH_SYNC ? domain::ChannelKind::sync : domain::ChannelKind::async;
    }
}

/// 由通道 kind + 采样率构造领域轴。
///
/// SCALAR 必须是 `Kind::none`（契约 §5.3 的额外约束）：给它
/// `uniform_time(sample_rate = 0)` 会违反"fs 必须 > 0"，给 `timestamped`
/// 则与"没有时间戳"矛盾。两种错法都会在下游除零或读空数组。
domain::AxisSpec make_axis(domain::ChannelKind kind, double sample_rate, double duration_s)
{
    if (kind == domain::ChannelKind::scalar) {
        return domain::AxisSpec::make_none();
    }
    if (kind == domain::ChannelKind::async) {
        domain::TimestampedAxis stamped;
        stamped.t0_s = 0.0;
        stamped.t_last_s = duration_s;
        stamped.source = domain::TimestampedAxis::Source::native;
        return domain::AxisSpec::make_timestamped(stamped);
    }
    domain::UniformTimeAxis uniform;
    uniform.sample_rate_hz = sample_rate;
    uniform.t0_s = 0.0;
    return domain::AxisSpec::make_uniform_time(uniform);
}

/// 从**自己持有的**输出缓冲里取回填文本。
///
/// 为什么不经 `invoke_reply.outputs[i]` 取：`value` 没有公开的裸指针访问器
/// （`v_.data` 是 private），而插件写的就是我们传进去的那块内存——直接读本地
/// 缓冲既省一次间接，也不会因为"reply 里 outputs 的顺序"出岔子。文本长度按
/// `strnlen` 截断：`writable_utf8` 的容量是"可写字符数"，不保证有结尾 0。
std::string text_of(const char *buf, std::size_t cap)
{
    if (buf == nullptr || cap == 0) {
        return {};
    }
    std::size_t n = 0;
    while (n < cap && buf[n] != '\0') {
        ++n;
    }
    return std::string(buf, n);
}

std::string error_of(const bridge::invoke_reply &r)
{
    if (!r.error.empty()) {
        return r.error;
    }
    return "插件返回状态码 " + std::to_string(r.status);
}

} // namespace

// ---------------------------------------------------------------- reader

PluginTestDataReader::PluginTestDataReader(bridge::plugin_ref plugin, std::string path)
    : plugin_(std::move(plugin)), path_(std::move(path))
{
    bridge::instance_result ir = bridge::create_instance(plugin_);
    if (!ir.ok) {
        instance_ok_ = false;
        init_error_ = ir.error.empty() ? "create_instance 失败" : ir.error;
        return;
    }
    instance_ = std::move(ir.instance);
    instance_ok_ = true;
}

PluginTestDataReader::~PluginTestDataReader()
{
    // §10.3 的 `guard on_exit`：无论成功、失败还是取消，析构都会走到这里。
    // 先 `io.close`（归还 SDK 槽位）再让 `plugin_instance` 析构（销毁会话）。
    // 顺序不能反：实例销毁后再调 `io.close` 会打到已释放的 session。
    close();
    instance_.reset();
}

bool PluginTestDataReader::ensure_rehearsed(const std::string &target)
{
    // **两段式打开是 `.dxd` 专属**（DEV-012：`.dxd` 的 DWOpenDataFile 在"头部
    // 完好、载荷截断"时会段错误）。`io.dvc` 是自研只读解析器，没有这个崩溃面，
    // 也**没有对应的 rehearsal 子进程**——对它跑这段只会得到"找不到子进程"的
    // 假诊断。所以非 dxd 插件直接跳过隔离验证。
    {
        const bridge::plugin_info info = plugin_.info();
        const std::string id = info.module_id.empty() ? plugin_.id() : info.module_id;
        if (id != "io.dxd") {
            rehearsal_note_.clear();
            return true;
        }
    }
    // 同一个文件只撞一次：本对象本来就一文件一实例，重复 probe 不该重复派进程。
    // 注意**失败也要记住**——否则每次 probe 都再崩一个子进程，日志会被刷满。
    if (!rehearsed_for_.empty() && rehearsed_for_ == target) {
        return !rehearsal_blocked_;
    }
    rehearsed_for_ = target;
    rehearsal_blocked_ = false;

    const std::string plugin_path = plugin_.info().library_path;
    if (plugin_path.empty()) {
        // 插件不是按路径加载的（理论上不该发生）→ 子进程无从加载，
        // 不能把"没验证"记成"验证通过"。
        rehearsal_note_ = "插件没有可加载路径，无法做隔离验证";
        return true;
    }

    std::string why;
    const Rehearsal rv = rehearse(plugin_path, target, &why);
    rehearsal_note_ = why;
    if (rv == Rehearsal::kCrashed) {
        rehearsal_blocked_ = true;
        return false;
    }
    if (rv == Rehearsal::kSafe) {
        // 验证通过：note 留空才表示"真的验过了"。
        rehearsal_note_.clear();
        return true;
    }
    // kNoHelper / kHelperMisbehaved：拿不到结论时退回进程内探测（旧行为），
    // 但 note 会一路带出去。让"保护没生效"静默消失，比缺陷本身更难查。
    return true;
}

domain::ReaderProbe PluginTestDataReader::probe(const domain::SourceRef &src, std::string *reason)
{
    domain::ReaderProbe out;
    if (!instance_ok_) {
        out.reason = init_error_;
        if (reason != nullptr) {
            *reason = init_error_;
        }
        return out;
    }
    const std::string target = src.path.empty() ? path_ : src.path;

    // 两段式打开的第一段（DEV-012）：先让一次性子进程去撞，撞死了宿主还活着。
    // 这一段必须在**任何**进程内 SDK 调用之前，包括 probe 自己——probe 内部就是
    // open + close，崩得和 open 一模一样。
    if (!ensure_rehearsed(target)) {
        out.can_open = false;
        out.format = format_;
        out.sdk_version = sdk_version_;
        out.reason = rehearsal_note_.empty() ? std::string("文件未经隔离验证，拒绝打开")
                                             : rehearsal_note_;
        if (reason != nullptr) {
            *reason = out.reason;
        }
        return out;
    }

    std::vector<value> in;
    in.push_back(value::owned_utf8("path", target));
    char fmt[32] = { 0 };
    char ver[32] = { 0 };
    char why[512] = { 0 };
    std::vector<value> outs;
    outs.push_back(value::writable_utf8("format", fmt, sizeof(fmt) - 1));
    outs.push_back(value::writable_utf8("sdk_version", ver, sizeof(ver) - 1));
    outs.push_back(value::writable_utf8("reason", why, sizeof(why) - 1));

    bridge::invoke_reply r =
            bridge::invoke(plugin_, instance_->handle(), "io.probe", in, outs, nullptr);

    // `io.probe` 的三种返回：OK（可打开）、UNSUPPORTED（格式不认识 / SDK 缺失 /
    // 损坏 / 被占用）、INVALID_VALUE（路径非法）。**只有 OK 算 can_open**。
    // 把 UNSUPPORTED 当"可以试试"是旧系统"打不开就崩在解析里"的来源。
    out.can_open = r.ok();
    out.format = text_of(fmt, sizeof(fmt) - 1);
    out.sdk_version = text_of(ver, sizeof(ver) - 1);
    out.reason = text_of(why, sizeof(why) - 1);
    // 诊断字段：`probe` 是唯一知道"格式串"的地方（`io.open` 不回 format）。
    // 早先这里漏了赋值，`format()` 访问器恒返回空串——一个永远为空的
    // 诊断字段比没有更糟：它看起来像"探测不到格式"，而不是"没实现"。
    format_ = out.format;
    sdk_version_ = out.sdk_version;
    if (out.reason.empty() && !out.can_open) {
        out.reason = error_of(r);
    }
    if (reason != nullptr) {
        *reason = out.reason;
    }
    return out;
}

domain::OpenResult PluginTestDataReader::open(const domain::SourceRef &src,
                                              const domain::OpenOptions &opt)
{
    domain::OpenResult res;
    if (!instance_ok_) {
        res.error = init_error_;
        return res;
    }
    if (opened_) {
        // 契约 §3.2：Open 上重复调用 → INVALID_VALUE。这里在宿主侧就拦住，
        // 因为"重复 open"是调用方的缺陷，让插件报错会让错误信息里出现
        // "同一实例重复 io.open"这种只有插件知道的措辞。
        res.error = "同一 reader 重复 open";
        return res;
    }
    const std::string target = src.path.empty() ? path_ : src.path;

    // 两段式打开的第一段（DEV-012）。`probe` 已经跑过的话这里是命中缓存、不派进程；
    // 若调用方跳过 `probe` 直接 `open`，这一层仍然拦得住——**不能依赖"上层一定会先
    // probe"**，那是把安全性建立在调用顺序上。
    if (!ensure_rehearsed(target)) {
        res.error = rehearsal_note_.empty() ? std::string("文件未经隔离验证，拒绝打开")
                                            : rehearsal_note_;
        return res;
    }

    std::vector<value> in;
    in.push_back(value::owned_utf8("path", target));
    if (opt.flags != 0) {
        const double f = static_cast<double>(opt.flags);
        in.push_back(value::from_f64("options", &f, 1));
    }
    double file[kFileFields] = { 0, 0, 0, 0, 0 };
    char ver[32] = { 0 };
    std::vector<value> outs;
    outs.push_back(value::writable_f64("file", file, kFileFields));
    outs.push_back(value::writable_utf8("sdk_version", ver, sizeof(ver) - 1));

    bridge::invoke_reply r =
            bridge::invoke(plugin_, instance_->handle(), "io.open", in, outs, nullptr);
    if (!r.ok()) {
        res.error = error_of(r);
        return res;
    }

    file_sample_rate_ = file[0];
    file_duration_s_ = file[1];
    // file[2] 是 start_store_time_days：**不透明值**，纪元未知，只保留不计算
    // （契约 §6.5）。这里连存都不存，避免有人在 P5 里拿它做时间换算。
    native_channel_count_ = static_cast<std::uint64_t>(file[3]);
    sdk_version_ = text_of(ver, sizeof(ver) - 1);

    cache_channels();

    res.run.id = target;
    res.run.source.path = target;
    res.run.source.size = src.size;
    res.run.source.mtime_unix = src.mtime_unix;
    res.run.origin.relative_t0_s = 0.0;
    res.run.origin.start_store_time_days = file[2];
    res.run.origin.epoch_known = false; // 官方不定义纪元，恒 false（P3 决定）
    res.run.channels = channels_;

    if (channels_.empty()) {
        // 空通道表是"文件里没有可支持的通道"，不是"打开成功但没内容"。
        // 这里不把它当 open 失败——`kNoChannel` 是 M3 的错误码，由 M3 判，
        // 因为"没有通道"与"通道都不支持"在诊断上要分开说（契约 §10）。
        res.ok = true;
        opened_ = true;
        reader_lifecycle_counters().opened.fetch_add(1, std::memory_order_acq_rel);
        return res;
    }

    opened_ = true;
    reader_lifecycle_counters().opened.fetch_add(1, std::memory_order_acq_rel);
    res.ok = true;
    return res;
}

void PluginTestDataReader::cache_channels()
{
    channels_.clear();
    has_ts_.clear();
    if (!instance_ok_) {
        return;
    }

    // 两段式（契约 §5.3）：先问大小，再取内容。一次就猜一个够大的缓冲
    // 在通道数变化时会静默少读——"少读"在这里的表现是"通道数变少"，
    // 而通道数变少不会报错。
    std::vector<value> out1;
    out1.push_back(value::writable_bytes("channels", nullptr, 0));
    bridge::invoke_reply r1 =
            bridge::invoke(plugin_, instance_->handle(), "io.channels", {}, out1, nullptr);
    if (r1.status != DVA_STATUS_BUFFER_TOO_SMALL) {
        return; // 打不开或没有通道：保持空
    }
    const std::size_t need = r1.outputs.empty() ? 0 : r1.outputs[0].byte_size();
    if (need == 0) {
        return;
    }
    std::vector<unsigned char> buf(need, 0);
    std::vector<value> out2;
    out2.push_back(value::writable_bytes("channels", buf.data(), buf.size()));
    bridge::invoke_reply r2 =
            bridge::invoke(plugin_, instance_->handle(), "io.channels", {}, out2, nullptr);
    if (!r2.ok()) {
        return;
    }

    const std::size_t n = buf.size() / sizeof(dva_channel_desc);
    const auto *d = reinterpret_cast<const dva_channel_desc *>(buf.data());
    channels_.reserve(n);
    has_ts_.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        domain::Channel ch;
        ch.id = static_cast<domain::ChannelId>(i);
        ch.native_index = d[i].native_index;
        // 契约 §8：字符串指针只在实例生命周期内有效，bridge 义务是"立即拷贝"。
        ch.name = d[i].name != nullptr ? std::string(d[i].name) : std::string();
        ch.unit = d[i].unit != nullptr ? std::string(d[i].unit) : std::string();
        ch.kind = to_channel_kind(d[i].kind);
        ch.sample_count = d[i].sample_count;
        ch.sample_type = domain::SampleType::f64;
        ch.axis = make_axis(ch.kind, d[i].sample_rate, file_duration_s_);
        // role 保持 unknown：**只有上层能指派角色**（`Channel.h` 的硬规则）。
        // 把 "unit == rpm" 当转速通道就是旧系统"第二个通道就是转速"的翻版。
        channels_.push_back(std::move(ch));
        has_ts_.push_back((d[i].flags & DVA_CHANNEL_DESC_HAS_TIMESTAMPS) != 0);
    }
}

bool PluginTestDataReader::channel_has_timestamps(std::size_t index) const
{
    return index < has_ts_.size() && has_ts_[index];
}

std::vector<domain::Channel> PluginTestDataReader::channels() const
{
    return channels_;
}

domain::ReadResult PluginTestDataReader::read_samples(domain::ChannelId ch, std::uint64_t start,
                                                      std::uint64_t count,
                                                      domain::SampleBuffer *out)
{
    domain::ReadResult res;
    if (!instance_ok_) {
        res.error = init_error_;
        return res;
    }
    if (!opened_) {
        res.error = "未打开";
        return res;
    }
    if (out == nullptr || out->data == nullptr || out->capacity == 0) {
        res.error = "样本缓冲为空";
        return res;
    }
    if (ch >= channels_.size()) {
        res.error = "通道下标越界";
        return res;
    }
    if (count == 0) {
        res.error = "count 必须 >= 1";
        return res;
    }
    if (cancel_requested_) {
        res.cancelled = true;
        res.error = "已请求取消";
        return res;
    }

    // 缓冲能装多少就请求多少：请求超过容量的部分插件会回 BUFFER_TOO_SMALL
    // 且一个字节都不写（契约 §5.4.1 第 4 步的原子失败），那等于白跑一趟。
    const std::uint64_t want = std::min<std::uint64_t>(count, out->capacity);
    const double chd = static_cast<double>(ch);
    const double stdv = static_cast<double>(start);
    const double cnt = static_cast<double>(want);
    std::vector<value> in;
    in.push_back(value::from_f64("channel", &chd, 1));
    in.push_back(value::from_f64("start", &stdv, 1));
    in.push_back(value::from_f64("count", &cnt, 1));

    const bool need_ts = channel_has_timestamps(ch);
    std::vector<value> outs;
    outs.push_back(value::writable_f64("samples", out->data, out->capacity));
    if (need_ts) {
        if (out->ts_s == nullptr || out->ts_capacity < want) {
            // 缺时间戳的样本块对调用方不可解释（不知道该放时间轴哪里），
            // 比"没读到"更糟（契约 §5.4.1 第 4 步的理由）。
            res.buffer_too_small = true;
            res.error = "异步通道需要时间戳缓冲";
            return res;
        }
        outs.push_back(value::writable_f64("timestamps", out->ts_s, out->ts_capacity));
    }

    bridge::invoke_reply r =
            bridge::invoke(plugin_, instance_->handle(), "io.read", in, outs, nullptr);

    switch (r.status) {
    case DVA_STATUS_OK:
        res.ok = true;
        break;
    case DVA_STATUS_PARTIAL:
        res.ok = true;
        res.partial = true;
        break;
    case DVA_STATUS_BUFFER_TOO_SMALL:
        res.buffer_too_small = true;
        res.error = error_of(r);
        return res;
    case DVA_STATUS_CANCELLED:
        res.cancelled = true;
        res.error = error_of(r);
        return res;
    default:
        res.error = error_of(r);
        return res;
    }

    // `element_count` 的两种含义靠状态码区分（契约 §5.4.2）：OK/PARTIAL 时是
    // "已写入"，BUFFER_TOO_SMALL 时是"所需"。上面已经分开了，这里按"已写入"读。
    const std::size_t written =
            r.outputs.empty() ? 0 : std::min(r.outputs[0].element_count(), out->capacity);
    out->count = written;
    res.count = written;
    if (need_ts && r.outputs.size() > 1) {
        out->ts_count = std::min(r.outputs[1].element_count(), out->ts_capacity);
    }

    // `ok` 但一个点都没写：这不是"读到空"，是插件违反契约。如实报失败，
    // 否则 M3 会把 0 点当成"读完了"，通道被判成空通道。
    if (written == 0 && want > 0) {
        res.ok = false;
        res.partial = false;
        res.error = "插件返回 OK 但未写入任何样本";
        return res;
    }
    if (written < want) {
        res.partial = true;
    }
    return res;
}

void PluginTestDataReader::close()
{
    if (!instance_ok_) {
        return;
    }
    // 幂等（契约 §3.2）：已关闭时插件返回 OK，这里也直接返回。
    // **注意计数器**：只有真正从 Open → Closed 才加 `closed`，否则重复 close
    // 会把泄漏数算成负数（`opened - closed` 变负），F-05 就失去意义。
    if (!opened_) {
        return;
    }
    bridge::invoke_reply r =
            bridge::invoke(plugin_, instance_->handle(), "io.close", {}, {}, nullptr);
    // 即使 `io.close` 返回 INTERNAL_ERROR，插件也已经进入 Closed（契约 §5.5）。
    // 所以本地状态与计数器都要推进——否则一个 SDK 关闭失败会让 reader 永久
    // 停留在"打开"状态，后续 read 打到已关闭会话。
    (void)r;
    opened_ = false;
    reader_lifecycle_counters().closed.fetch_add(1, std::memory_order_acq_rel);
}

void PluginTestDataReader::request_cancel()
{
    cancel_requested_ = true;
}

// ---------------------------------------------------------------- factory

PluginReaderFactory::PluginReaderFactory(bridge::plugin_ref plugin)
{
    if (plugin.valid()) {
        plugins_.push_back(std::move(plugin));
    }
}

std::unique_ptr<PluginReaderFactory> PluginReaderFactory::from_host(const bridge::plugin_host &host,
                                                                    std::string *err)
{
    auto factory = std::make_unique<PluginReaderFactory>(bridge::plugin_ref{});
    for (const auto &p : host.plugins()) {
        const bridge::plugin_info info = p.info();
        const std::string id = info.module_id.empty() ? p.id() : info.module_id;
        if (id.rfind("io.", 0) == 0) { // io.dxd / io.dvc
            factory->plugins_.push_back(p);
        }
    }
    if (factory->plugins_.empty()) {
        if (err != nullptr) {
            *err = "未加载任何 io 插件（io.dxd / io.dvc）";
        }
        return nullptr;
    }
    return factory;
}

bridge::plugin_ref PluginReaderFactory::plugin() const
{
    // 首选 io.dxd（历史行为），否则第一个。
    for (const auto &p : plugins_) {
        const bridge::plugin_info info = p.info();
        if (info.module_id == "io.dxd" || p.id() == "io.dxd") {
            return p;
        }
    }
    return plugins_.empty() ? bridge::plugin_ref{} : plugins_.front();
}

bridge::plugin_ref PluginReaderFactory::pick_for(const std::string &path) const
{
    // `.dvc` 走 io.dvc；其余（.dxd/.dxz/.d7d）走 io.dxd。找不到对应插件就回落首个可用。
    std::string ext;
    const std::size_t dot = path.find_last_of('.');
    if (dot != std::string::npos) {
        ext = path.substr(dot);
    }
    const char *want = (ext == ".dvc") ? "io.dvc" : "io.dxd";
    for (const auto &p : plugins_) {
        const bridge::plugin_info info = p.info();
        if (info.module_id == want || p.id() == want) {
            return p;
        }
    }
    // 回落：`.dvc` 没有 io.dvc 时装的是 io.dxd（会 probe 失败，但给出真实原因）；
    // 反之亦然。总比"没有插件"更接近真相。
    return plugin();
}

std::unique_ptr<domain::ITestDataReader> PluginReaderFactory::create(const std::string &path)
{
    return std::make_unique<PluginTestDataReader>(pick_for(path), path);
}

bool PluginReaderFactory::any_ready(std::string *reason) const
{
    for (const auto &p : plugins_) {
        if (p.valid() && p.state() == bridge::lifecycle_state::ready) {
            if (reason != nullptr) {
                reason->clear();
            }
            return true;
        }
    }
    if (reason != nullptr) {
        *reason = "没有处于 ready 状态的 io 插件";
    }
    return false;
}

bool PluginReaderFactory::available(std::string *reason) const
{
    return any_ready(reason);
}

} // namespace app
} // namespace dva
