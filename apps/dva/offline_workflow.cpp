// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `OfflineWorkflow` 的实现（S4a-I3）

#include "offline_workflow.h"

#include "display/DisplaySampler.h"
#include "engine_capabilities.h"

#include "dva/application/CacheKey.h"
#include "dva/application/Feature.h"
#include "dva/platform/Log.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QMetaObject>
#include <QObject>
#include <QPointer>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <optional>
#include <cmath>
#include <map>
#include <cctype>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace dva {
namespace app {
namespace {

/// S4a 的分析点数：4096 点在 `spectrum.bode` 上约 0.65 s（S1 实测整链），
/// 既够看出谱峰，也不让同步执行把界面卡成分钟级。
constexpr std::int64_t kAnalysisSamples = 4096;

/// 特征/频谱计算的点数上限（T-UI-022）。与在线批次的 `analysis_max_points` 默认值
/// 同源：旧系统在"数据分析与对比"窗口里也是切完区间再 `Take(50000)`
/// （`FormRTA.cs:906-910`）。这是**产品行为**不是优化——截断改变结果，
/// 所以窗口里如实显示"分析前 N 点"。
constexpr std::uint64_t kAnalysisCapPoints = 50000;

/// 等终态的上限。MCR 单次调用实测约 5 s（含初始化），留 24 倍余量：
/// 这个值的作用是"界面不会永远转圈"，不是性能指标——所以给足，超时即报错。
constexpr int kTerminalTimeoutMs = 120000;

/// 本类在终态总线上的订阅者身份。1 = `PlotEventBridge`（保留），2 = 批次终态泵，
/// 3 = 离线工作流的异步作业。**由总线分配语义、这里只是声明占用**——
/// 两个订阅者用同一个 id 会被 `register_subscriber` 拒掉。
constexpr application::SubscriberId kSubscriberId = 3;

/// 终态原因码 → 给人看的一句话。
///
/// 只翻译**已知**的码，未知码原样带出。把未知码硬翻成"分析失败"会让
/// "执行器没装配"和"引擎算错了"看起来一样，而那正是最难查的一类问题。
std::string terminal_reason_text(const std::string &code)
{
    if (code.empty()) {
        return "未知原因";
    }
    static const std::map<std::string, std::string> kText = {
        // 引擎状态码（`map_engine_status` 的稳定码）。**必须逐个翻**：
        // 只翻 `assemble_failed` 这类"阶段码"的话，用户看到的会是
        // "分析失败：invalid_value"——一个他读不懂、也无从纠正的标识符。
        { "invalid_argument", "引擎参数不合法" },
        { "invalid_value", "引擎判定输入数据无效" },
        { "buffer_too_small", "输出缓冲不足" },
        { "unsupported", "引擎不支持该算子" },
        { "abi_mismatch", "引擎 ABI 不匹配" },
        { "partial_output", "引擎只算出一部分（按失败处理）" },
        { "unknown_status_code", "引擎返回未知状态码" },
        { "output_count_mismatch", "输出路数与目录不一致" },
        { "engine_error", "引擎返回错误" },
        { "no_result", "引擎没有返回结果" },
        { "internal_error", "内部错误" },
        { "runner_exception", "执行器异常" },
        { "assemble_failed", "组装失败" },
        { "not_assembled", "执行器依赖未装配" },
        { "op_not_found", "算子不在目录里" },
        { "no_input", "任务没有输入引用" },
        { "run_not_found", "数据集不在仓库里" },
        { "channel_not_found", "通道没有样本" },
        { "invalid_range", "区间非法" },
        { "result_missing", "结果取不回来" },
        { "publish_failed", "结果发布失败" },
        { "backend_busy", "引擎忙（后端容量已满）" },
        { "shutdown", "程序关闭，任务被取消" },
        { "user", "任务被取消" },
        { "timeout", "任务超时" },
    };
    const auto it = kText.find(code);
    if (it != kText.end()) {
        return it->second + "（" + code + "）";
    }
    return code;
}

/// 这个算子的目录声明里有没有**必填**的 `fs`。
///
/// 用来在提交前拦住"异步通道 + 需要采样率的算子"：异步通道（转速）没有统一
/// 采样率，把 0 传给引擎会在组装深处抛 `invalid_argument`，用户看到的是
/// "组装失败：invalid_argument"，分不清"这个通道不能算"和"程序坏了"。
bool op_requires_sample_rate(const OpMeta *meta)
{
    if (meta == nullptr) {
        return false;
    }
    for (const ParamDecl &d : meta->params) {
        if (d.name == "fs" && d.required) {
            return true;
        }
    }
    return false;
}

/// 这一路通道是不是"转速通道"：有可用样本、单位是 rpm、均值是正数。
///
/// 单位是 io 插件给的事实（`Channel::suggested_role` 只是提示，`unit == "rpm"`
/// 是同一份证据里更硬的那个）。三个条件一起用，是为了不把"单位写着 rpm 但
/// 采样全是 0/无效"的通道当成事实来源。
bool is_rpm_channel(const ui::shell::ChannelInfo &ci)
{
    return ci.analysable && ci.unit.compare("rpm", Qt::CaseInsensitive) == 0 && ci.mean > 0.0;
}

/// 通道的**有效**采样率（Hz）。拿不到返回 0，**不编造**。
///
/// 等间隔轴直接取声明的 `fs`。时间戳轴（异步通道，典型就是转速）没有统一 `fs`，
/// 按 `(点数 - 1) / (末点时间 - 首点时间)` 推——与旧侧补丁
/// `legacy-win7/RealDxdData.cs::RateOfStamps()` 完全同口径
/// （`dt = (stamp[last] - stamp[0]) / (len - 1)`，`fs = 1 / dt`）。
///
/// 为什么必须推：旧系统四个阶次窗口把转速采样率写死成 100000 Hz
/// （`FormOfflineOrderPlot.cs:280` 等）。本数据集转速通道 1567 点、整段 300 s，
/// 真实速率约 5.22 Hz——差 1.9 万倍。这个值进 `jcp_v` 会决定角度重采样的时间轴，
/// 错一点点图就整体错位，错 1.9 万倍则"看着像图、横轴全错"。
///
/// `t_last_s` 的来源是 io 适配器的 `stamped.t_last_s = duration_s`
/// （`apps/dva/adapters/reader.cpp:183`，值来自插件给的**文件时长**），
/// 不是该通道自己的末点时间戳。对整段采集的转速通道两者一致；对时间戳原点
/// 偏移的文件会偏——所以这里只把它当"能拿到的最好证据"，界面上仍可编辑。
double channel_rate_hz(const domain::Channel &ch, std::int64_t samples)
{
    if (ch.axis.uniform.sample_rate_hz > 0.0) {
        return ch.axis.uniform.sample_rate_hz;
    }
    if (ch.axis.kind != domain::AxisSpec::Kind::timestamped || samples < 2) {
        return 0.0;
    }
    const double span = ch.axis.stamped.t_last_s - ch.axis.stamped.t0_s;
    if (!(span > 0.0)) {
        return 0.0;
    }
    return static_cast<double>(samples - 1) / span;
}

/// 这个算子要**几路**数组输入。
///
/// 离线窗口一次只提供一路（当前选中的通道）。`plot.orbit` 要 `x` + `y` 两路，
/// 只喂一路时插件在深处报 `invalid_argument`，用户看到的是"组装失败：
/// invalid_argument"——分不清"这个算子要两个通道"和"程序坏了"。
/// 这里如实拒绝，把要哪几路说出来。
std::size_t op_input_count(const OpMeta *meta)
{
    return meta != nullptr ? meta->array_params.size() : 0;
}

/// 离线窗口能自己补齐的两路输入：**当前通道 + 转速通道**。
///
/// 阶次追踪 `order.track` 要 `data` + `speed`，旧系统就是把振动通道和转速通道
/// 一起喂进去（`FormOfflineOrderTrackPlot.cs:342`）。转速序列取哪一个通道是
/// 确定的——数据集里唯一那个 `unit == "rpm"` 且有样本的通道，不靠用户猜。
/// 只有这两路、且名字恰好是 `data` / `speed` 时才认；其它组合（如 `plot.orbit`
/// 的 `x` + `y`）仍然如实拒绝，不臆测第二个通道是哪一个。
bool is_data_plus_speed(const OpMeta *meta)
{
    return meta != nullptr && meta->array_params.size() == 2 && meta->array_params[0] == "data"
            && meta->array_params[1] == "speed";
}

/// 这个算子是不是**要吃转速序列**（`data` + `speed`，且声明了 `fs_speed`）。
///
/// 用途只有一个：决定分析点数预算（见 `run()` 里的 `budget`）。转速序列比振动
/// 稀得多（本数据 5.22 Hz vs 25600 Hz），4096 点窗口只有 0.16 s，连 1 个转速点
/// 都取不到——`jcp_v` 的第一句 `speed(1:N/fs_vib*fs_speed)` 会算成 `speed(1:0)`，
/// 得到空数组后报"数据长度不足"。这不是参数错，是**窗口长度不够**。
bool needs_speed_series(const OpMeta *meta)
{
    if (!is_data_plus_speed(meta)) {
        return false;
    }
    for (const ParamDecl &d : meta->params) {
        if (d.name == "fs_speed") {
            return true;
        }
    }
    return false;
}

/// 拼出结果里实际有的输出 id 清单（诊断用："缺 X"要能对着"实际有 Y"看）。
std::string output_ids_text(const application::AnalysisResult &result)
{
    std::string ids;
    for (const application::OutputDesc &desc : result.outputs) {
        if (!ids.empty()) {
            ids += ",";
        }
        ids += desc.output_id;
        ids += "[";
        ids += std::to_string(desc.data.size());
        ids += "]";
    }
    return ids;
}

/// 把回调投递到 GUI 线程。目标对象已销毁则**丢弃**（不执行）。
///
/// 为什么丢弃而不是同步执行：同步执行会在 worker 线程上碰 `QWidget`，正是这一层
/// 要防的事。`QueuedConnection` 另带一条语义——投递后即使对象立刻销毁，
/// Qt 也会丢弃排队调用，所以"窗口先关、结果后到"不需要额外的存活检查。
void post_to_gui(QPointer<QObject> ctx, std::function<void()> fn)
{
    if (ctx.isNull()) {
        dva::log::write(dva::log::level::warn, "ui", "analysis.async.dropped",
                        "异步回调的目标对象已销毁，结果被丢弃", nullptr, 0);
        return;
    }
    QMetaObject::invokeMethod(ctx.data(), std::move(fn), Qt::QueuedConnection);
}

} // namespace

// ---- 异步作业的两个内部结构 ----
//
// 定义在这里（而不是头文件）是因为它们持有 `QPointer<QObject>`，而 `<QPointer>`
// 会拉进 `qobjectdefs.h` 的 `emit` 宏。本头文件被 `main.cpp` 在 `MonitorSession.h`
// 之前包含，宏一旦泄漏过去，`MonitorSession::emit(...)` 就会变成语法错误。

struct OfflineWorkflow::OpenJob
{
    quint64 token = 0;
    QPointer<QObject> ctx;
    std::function<void(ui::shell::JobHandle, ui::shell::FileInfo)> on_file;
    application::StopSource stop;
    std::atomic<bool> abandoned{ false };
};

struct OfflineWorkflow::PendingJob
{
    quint64 token = 0;
    QPointer<QObject> ctx;
    std::function<void(ui::shell::JobHandle, ui::shell::OverviewSeries)> on_overview;
    std::function<void(ui::shell::JobHandle, ui::shell::SourceSeries,
                       ui::shell::FeatureAnalysisSeries)>
            on_column;
    ui::shell::SourceSeries source; ///< 时域（GUI 线程预先算好，随作业带走）
    std::vector<application::TaskId> tids;
    std::vector<std::optional<application::ResultId>> results;
    std::vector<std::string> failures; ///< 与 `tids` 同序；空串 = 这一路成功
    std::vector<bool> got; ///< 逐路去重：终态事件与"补查已终态"可能撞车
    int remaining = 0;
    bool cancelled = false;
    /// `feature.analysis` 的派生量（守卫后的分段长度、参与点数）。建请求时算出，
    /// 结果摊平后回填到 `FeatureAnalysisSeries` 上屏。
    double feature_l_used = 0;
    std::uint64_t feature_n = 0;
};

OfflineWorkflow::OfflineWorkflow(OfflineServices services) : s_(services)
{
    // 订阅终态。**注册失败不抛**：解析那条路不经过总线，界面仍能打开文件；
    // 计算会退化成同步（见 `request_overview` 的 `subscriber_registered_` 分支），
    // 但必须留痕——否则症状是"点了详情一直转圈"，事后查不出来。
    if (s_.bus != nullptr) {
        const application::RegisterOutcome outcome = s_.bus->register_subscriber(this);
        subscriber_registered_ = outcome == application::RegisterOutcome::kAccepted;
        if (!subscriber_registered_) {
            dva::log::write(dva::log::level::error, "ui", "analysis.async.register_failed",
                            "终态订阅注册失败：异步计算将退化为同步", nullptr, 0);
        }
    }
}

OfflineWorkflow::~OfflineWorkflow()
{
    // 先摘订阅：析构期间不该再有回调进来（总线保证单线程投递，unregister 后不再投）。
    if (s_.bus != nullptr && subscriber_registered_) {
        s_.bus->unregister_subscriber(id());
        subscriber_registered_ = false;
    }
    // 让所有在飞解析尽早退出，再 join。
    {
        std::lock_guard<std::mutex> lock(open_mu_);
        for (auto &entry : open_jobs_) {
            entry.second->abandoned.store(true, std::memory_order_release);
            entry.second->stop.request_stop();
        }
        open_jobs_.clear();
    }
    std::vector<WorkerSlot> workers;
    {
        std::lock_guard<std::mutex> lock(workers_mu_);
        workers.swap(workers_);
    }
    for (WorkerSlot &slot : workers) {
        if (slot.thread.joinable()) {
            slot.thread.join(); // **绝不 detach**
        }
    }
}

bool OfflineWorkflow::has_file() const
{
    return parsed_ != nullptr;
}

const domain::Channel *OfflineWorkflow::find_speed_channel() const
{
    // 与 `FileInfo::rpm_hint` 同一条判据：单位 rpm、有样本、均值是正数。
    // 取第一个满足的通道——真实数据集里转速通道只有一路（见 P9 通道表）。
    if (parsed_ == nullptr) {
        return nullptr;
    }
    for (const domain::Channel &ch : parsed_->run.channels) {
        // `unit` 由 io 插件给（`"rpm"`）；比较前统一小写，免得大小写差异把转速通道漏掉。
        std::string unit = ch.unit;
        std::transform(unit.begin(), unit.end(), unit.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (unit != "rpm") {
            continue;
        }
        const auto it = parsed_->samples.find(ch.id);
        if (it == parsed_->samples.end() || it->second.empty()) {
            continue;
        }
        return &ch;
    }
    return nullptr;
}

const domain::Channel *OfflineWorkflow::find_channel(int channel_id) const
{
    if (parsed_ == nullptr) {
        return nullptr;
    }
    // 通道 id 是会话内稳定下标，但 `channels` 是向量——**不能用下标当 id**
    // （真实文件里 0/1/2 之后可能是 4，索引 3 被解析器判为无效而不出现）。
    for (const domain::Channel &ch : parsed_->run.channels) {
        if (static_cast<int>(ch.id) == channel_id) {
            return &ch;
        }
    }
    return nullptr;
}

bool OfflineWorkflow::attach_parsed_run(application::ParsedRun run)
{
    // 跳过"从磁盘再解析一次"，直接绑定一份解析好的运行。生产交互路径仍走
    // `load_file`；这条用于**不经过 io 插件**的入口（合成数据用例），
    // 免得为了测一条输入绑定的判据去造一个 `.dxd` 二进制。
    if (s_.repo == nullptr) {
        return false;
    }
    run_id_ = s_.repo->add(std::move(run));
    parsed_ = s_.repo->find_parsed(run_id_);
    return parsed_ != nullptr;
}

ui::shell::FileInfo OfflineWorkflow::load_file(const QString &path, int test_item_index)
{
    return load_impl(path, test_item_index, LoadMode::kImport);
}

ui::shell::FileInfo OfflineWorkflow::view_file(const QString &path, int test_item_index)
{
    return load_impl(path, test_item_index, LoadMode::kView);
}

ui::shell::FileInfo OfflineWorkflow::load_impl(const QString &path, int test_item_index,
                                               LoadMode mode, bool bind_members,
                                               application::TestRunId *out_run,
                                               std::string *out_identity,
                                               application::StopToken stop,
                                               application::IngestProgress progress)
{
    const bool importing = mode == LoadMode::kImport;
    ui::shell::FileInfo info;
    info.path = path;
    info.display_name = QFileInfo(path).fileName();
    QElapsedTimer load_timer;
    load_timer.start();

    if (s_.ingestion == nullptr || s_.repo == nullptr) {
        info.error = QStringLiteral("解析服务未装配");
        return info;
    }

    // 身份来自**真实 stat**（不编 mtime，否则 M3 的 T3 会判 changed_since_admission）
    application::FileStat st;
    std::string stat_err;
    if (!probe_.stat_file(path.toStdString(), &st, &stat_err)) {
        info.error = QString::fromStdString(stat_err);
        return info;
    }

    application::FileIdentity identity;
    identity.key.canonical_path = path.toStdString();
    identity.key.stable_source_id = "run:offline";
    identity.key.size = st.size;
    identity.key.mtime_unix_ns = st.mtime_unix_ns;
    identity.frozen_at_unix_ns = st.mtime_unix_ns;

    // ---- 查看路径的缓存命中（2026-11-09）----
    //
    // 同一身份键在本进程里已经解析过 → 直接复用仓库里那份数据集：不重解析
    // （109 MB 约 0.65 s）、不重新入仓（不多写一条 `runs` 行）、更不写账本。
    // **必须先 `find_parsed` 复核**：`repo` 允许释放数据集，释放后 `run_id`
    // 还在但样本没了，那时要退回重新解析。
    if (!importing) {
        // 缓存键带上项目号：`FileInfo::visible_features` 是按项目子集筛的，
        // 同一文件在两个项目下打开不该互相串用特征清单。
        const std::string cache_key =
                identity.key.str() + "|item:" + std::to_string(test_item_index);
        // 锁只包住 map 操作：`find_parsed` 有自己的锁，两者嵌套会拉长临界区。
        ViewedEntry cached_entry;
        bool cache_hit = false;
        {
            std::lock_guard<std::mutex> lock(viewed_mu_);
            const auto it = viewed_.find(cache_key);
            if (it != viewed_.end()) {
                cached_entry = it->second;
                cache_hit = true;
            }
        }
        if (cache_hit) {
            if (const application::ParsedRun *cached = s_.repo->find_parsed(cached_entry.run_id)) {
                if (bind_members) {
                    run_id_ = cached_entry.run_id;
                    parsed_ = cached;
                    identity_key_ = identity.key.str();
                }
                if (out_run != nullptr) {
                    *out_run = cached_entry.run_id;
                }
                if (out_identity != nullptr) {
                    *out_identity = identity.key.str();
                }
                ui::shell::FileInfo hit = cached_entry.info;
                hit.path = path;
                hit.display_name = info.display_name;
                const dva::log::kv fields[] = {
                    dva::log::kv_text("file", info.display_name.toUtf8().constData()),
                    dva::log::kv_int("run", static_cast<std::int64_t>(cached_entry.run_id)),
                    dva::log::kv_int("ms", load_timer.elapsed()),
                };
                dva::log::write(dva::log::level::info, "ui", "offline.file.view_cached",
                                "查看命中已解析数据集（不重解析、不写账本）", fields, 3);
                return hit;
            }
            // 复核失败（数据集已被释放）：摘掉这条缓存，退回重新解析。
            std::lock_guard<std::mutex> lock(viewed_mu_);
            viewed_.erase(cache_key);
        }
    }

    application::IngestOutcome ing = s_.ingestion->ingest(identity, stop, progress);
    if (!ing.ok) {
        info.error = QString::fromStdString(ing.failure.message_zh);
        // 失败也要留痕：这条路径原来连"打不开"都不记，事后无法回答
        // "用户到底点了哪个文件、为什么没打开"。
        const QByteArray failed_name = info.display_name.toUtf8();
        const QByteArray failed_dir = QFileInfo(path).dir().dirName().toUtf8();
        const std::string failed_code = application::to_string(ing.failure.code);
        const dva::log::kv fields[] = {
            dva::log::kv_text("file", failed_name.constData()),
            dva::log::kv_text("dir", failed_dir.constData()),
            dva::log::kv_text("code", failed_code.c_str()),
            dva::log::kv_int("ms", load_timer.elapsed()),
        };
        dva::log::write(dva::log::level::warn, "ui", "offline.file.load_failed",
                        "离线文件载入失败", fields, 4);
        return info;
    }

    // ---- 试验项目上下文（设计 §3.5 / D-3 / D-16）：一个导入批次一个项目 ----
    //
    // `test_item_index < 0`（未选择）→ 不带上下文：FileInfo 不填项目、结果层
    // 拿到空 ID 按 `Legacy/Unknown` 显示。界面侧已强制"先选项目才能浏览"，
    // 服务层保留无项目路径是为了不打破既有测试与脚本入口（记任务卡）。
    //
    // **fail-closed（D-16 / §3.5）**：快照、批次、Occurrence 是"这次导入声称
    // 可追溯"的三张凭据。持久化装配了（`contexts != nullptr`）却写不进去 →
    // **拒绝本次导入**（Run 不创建、归属不声明），错误可观察。反过来——
    // "人照常分析，来源没落库"——会让结果带着项目名却查无来源，正是 D-16
    // 禁止的静默降级。`contexts == nullptr`（结果库整体未装配）时不落库也
    // **不声称**：Run 不带项目字段，结果层如实显示 `Legacy/Unknown`。
    //
    // **查看路径（`kView`）只走前半段**：项目仍要解析出来（窗口要显示项目名、
    // 特征列表要按项目子集筛），三张凭据**一张都不新建**——"看一眼"不该在账本上
    // 留下"这个文件刚被导入"的痕迹（现场一天 18 条 `state='parsed'` 只对应 8 个
    // 文件，多出来的全是点详情点出来的，见 `tests/p9/offline_flow.cpp` 的 A12）。
    //
    // 但"不新建"不等于"不认已有的"（2026-12-01 修）：这条文件往往早就在同一个
    // 项目下登记过（监控发现 / 离线导入），那次登记就是现成的凭据。查看路径按
    // `identity_key + 快照` 去**复用**它：Run 接上去、归属如实落库，账本一行不涨。
    // 查不到（从没登记过 / 配置变过）就照旧不声称——D-16 说的"没有凭据不许声称"
    // 依然成立，只是"凭据"不必非得是这次新写的。
    std::int64_t occurrence_id = 0;
    bool claim_context = false;
    std::string claimed_snapshot_id;
    /// 显示用的项目信息（与"是否已落库"无关）：查看路径也要显示对。
    int display_item_index = -1;
    std::string display_item_id;
    std::string display_item_name;
    if (test_item_index >= 0 && s_.test_items != nullptr && s_.test_items->ok) {
        const std::optional<application::TestItemContext> context =
                s_.test_items->make_context(static_cast<std::uint32_t>(test_item_index));
        if (!context.has_value()) {
            info.error = QStringLiteral("项目不可用（不存在或已禁用），请重新选择试验项目");
            return info;
        }
        display_item_index = test_item_index;
        display_item_id = context->id();
        display_item_name = context->name_snapshot();
        if (!importing && s_.contexts != nullptr) {
            const std::string traced_snapshot = application::snapshot_id_of(*context);
            std::string find_err;
            const std::optional<std::int64_t> traced = s_.contexts->find_traced_occurrence(
                    identity.key.str(), traced_snapshot, &find_err);
            if (traced.has_value()) {
                occurrence_id = *traced;
                claimed_snapshot_id = traced_snapshot;
                claim_context = true;
            } else if (!find_err.empty()) {
                // 查不到是常态（没登记过），查询**失败**才是异常：留痕但不拦——
                // 这次查看照样能分析，只是结果回到"无归属"，和改造前一致。
                const dva::log::kv fields[] = {
                    dva::log::kv_text("code", find_err.c_str()),
                    dva::log::kv_int("item", test_item_index),
                };
                dva::log::write(dva::log::level::warn, "store", "source.occurrence.lookup_failed",
                                "查看路径反查既有来源事件失败（结果将不带项目归属）", fields, 2);
            }
        }
        if (importing && s_.contexts != nullptr) {
            std::string ctx_err;
            const std::string snapshot_id = s_.contexts->persist_snapshot(*context, &ctx_err);
            if (snapshot_id.empty()) {
                info.error = QStringLiteral("项目快照落库失败，导入被拒绝（设计 D-16：来源登记未确认不导入）：")
                        + QString::fromStdString(ctx_err);
                return info;
            }
            const std::optional<std::int64_t> batch = s_.contexts->begin_offline_batch(
                    snapshot_id, std::string(), false, &ctx_err);
            if (!batch.has_value()) {
                info.error = QStringLiteral("导入批次落库失败，导入被拒绝（设计 §3.5：批次行写入失败不开始导入）：")
                        + QString::fromStdString(ctx_err);
                return info;
            }
            application::OccurrenceDraft draft;
            draft.identity_key = identity.key.str();
            draft.test_item_snapshot_id = snapshot_id;
            draft.origin = application::SourceOrigin::kOfflineImport;
            draft.import_batch_id = batch;
            const std::optional<std::int64_t> occ = s_.contexts->record_occurrence(draft, &ctx_err);
            if (!occ.has_value()) {
                info.error = QStringLiteral("来源事件落库失败，导入被拒绝（设计 §3.6）：")
                        + QString::fromStdString(ctx_err);
                return info;
            }
            occurrence_id = *occ;
            claimed_snapshot_id = snapshot_id;
            claim_context = true;
        }
        // 凭据到手（新建的或复用的）才把归属写进 Run（后面 `repo.add()` 会按它
        // 落 runs 行）。查看路径没有可复用的登记 → `claim_context` 仍为 false，
        // Run 的归属字段保持默认（`test_item_index = -1`）。
        if (claim_context) {
            ing.run.test_item_index = static_cast<std::int32_t>(test_item_index);
            ing.run.test_item_id = context->id();
            ing.run.test_item_name = context->name_snapshot();
            ing.run.test_item_snapshot_id = claimed_snapshot_id;
        }
    }

    // 记住事实（页面显示用），再入库（执行要按 run_id 取样本）。
    // `info` 反映的是**实际确认过的归属**，不是下拉当前值：没有凭据就显示无归属。
    // 查看路径的显示值取自目录（只用于上屏），与"是否复用到了既有登记"无关——
    // 窗口标题该显示项目名，不该因为账本里没这行就变成"未选择"。
    info.ok = true;
    info.test_item_index = importing ? (claim_context ? test_item_index : -1) : display_item_index;
    info.test_item_id = QString::fromStdString(importing ? ing.run.test_item_id : display_item_id);
    info.test_item_name =
            QString::fromStdString(importing ? ing.run.test_item_name : display_item_name);
    info.channel_count = static_cast<int>(ing.run.run.channels.size());
    if (ing.run.samples.count(0) != 0) {
        info.sample_count = static_cast<std::int64_t>(ing.run.samples.at(0).size());
    }
    if (!ing.run.run.channels.empty()) {
        info.sample_rate_hz = ing.run.run.channels[0].axis.uniform.sample_rate_hz;
    }
    // 通道清单：按解析器给的顺序，**id 原样保留**（真实文件里可能是 0/1/2/4）。
    // 没有样本的通道照样列出来，但 `analysable=false`——界面据此禁用而不是猜。
    info.channels.reserve(ing.run.run.channels.size());
    for (const domain::Channel &ch : ing.run.run.channels) {
        ui::shell::ChannelInfo ci;
        ci.id = static_cast<int>(ch.id);
        ci.name = QString::fromStdString(ch.name);
        ci.unit = QString::fromStdString(ch.unit);
        const auto it = ing.run.samples.find(ch.id);
        ci.analysable = (it != ing.run.samples.end() && !it->second.empty());
        ci.sample_count = ci.analysable ? static_cast<std::int64_t>(it->second.size())
                                        : static_cast<std::int64_t>(ch.sample_count);
        ci.sample_rate_hz = ch.axis.uniform.sample_rate_hz;
        const auto st = ing.run.stats.find(ch.id);
        if (st != ing.run.stats.end()) {
            ci.mean = st->second.mean;
            ci.min = st->second.min;
            ci.max = st->second.max;
        }
        // 转速提示：unit 是 io 插件给的事实（`Channel::suggested_role` 只是提示，
        // 但 unit=="rpm" 是同一份证据里更硬的那个）。
        // 转速采样率同理：等间隔通道取声明值；异步（时间戳）通道按点数÷时长推
        // ——`channel_rate_hz` 的注释里写了为什么不能沿用旧系统的 100000。
        // 同一路通道被识别为 `rpm_hint` 的来源，两者取自同一份证据，不会拧着来。
        if (is_rpm_channel(ci)) {
            if (info.rpm_hint <= 0.0 && ci.mean > 0.0) {
                info.rpm_hint = ci.mean;
            }
            if (info.speed_rate_hz <= 0.0) {
                info.speed_rate_hz = channel_rate_hz(ch, ci.sample_count);
            }
        }
        info.channels.push_back(std::move(ci));
    }

    // 可见特征（T-UI-022）：项目号有效且子集可用时按 `FeaturePolicy::feature_ids`
    // 的**文件顺序**填（旧 `LoadFeatureItems` 的语义）；拿不到项目号就留空，
    // 界面回退到注册表全集——不猜默认项目（与 `PipelineHost::policy_of` 同一条纪律）。
    if (test_item_index >= 0 && s_.test_items != nullptr && s_.test_items->ok
        && test_item_index < static_cast<int>(s_.test_items->policies.size())) {
        const application::FeaturePolicy &policy =
                s_.test_items->policies[static_cast<std::size_t>(test_item_index)];
        info.visible_features.reserve(policy.feature_ids.size());
        for (const application::FeatureId fid : policy.feature_ids) {
            const application::FeatureMeta *meta = application::find_feature(fid);
            if (meta == nullptr) {
                continue; // 注册表缺失：不猜名字，跳过并留待对账（find_feature 的契约）
            }
            ui::shell::FeatureInfo fi;
            fi.id = static_cast<int>(fid.value);
            fi.label_zh = QString::fromStdString(meta->display_label_zh);
            fi.unit = QString::fromStdString(meta->unit);
            info.visible_features.push_back(std::move(fi));
        }
    }

    // **本地变量而不是直接写成员**：异步路径下本函数跑在解析 worker 上，
    // `run_id_` / `parsed_` 属于 GUI 线程，worker 写就是数据竞争。
    const application::TestRunId run = s_.repo->add(std::move(ing.run));
    const application::ParsedRun *parsed = s_.repo->find_parsed(run);
    if (parsed == nullptr) {
        info.ok = false;
        info.error = QStringLiteral("解析结果入库后取不回来（repo 异常）");
        return info;
    }
    if (bind_members) {
        run_id_ = run;
        parsed_ = parsed;
        identity_key_ = identity.key.str();
    }
    if (out_run != nullptr) {
        *out_run = run;
    }
    if (out_identity != nullptr) {
        *out_identity = identity.key.str();
    }
    // 查看路径：把这次解析的结果记进缓存，同一文件再点详情就是 O(1)。
    // 只缓存在本进程内——`ParsedRun` 本来就活在 `repo` 里，缓存只是"知道它是哪一个"。
    if (!importing) {
        std::lock_guard<std::mutex> lock(viewed_mu_);
        viewed_[identity.key.str() + "|item:" + std::to_string(test_item_index)] =
                ViewedEntry{ run, info };
    }
    // Run → Occurrence（设计 §3.6）。attach 失败 = 来源没挂上，而 Run 已入仓：
    // 按同一纪律如实报错（结果层的一致性校验会拒绝这种 Run 的可追溯结果）。
    if (occurrence_id != 0 && s_.contexts != nullptr) {
        std::string attach_err;
        if (!s_.contexts->attach_run(occurrence_id, static_cast<std::int64_t>(run),
                                     &attach_err)) {
            info.ok = false;
            info.error = QStringLiteral("Run 关联来源失败（runs.source_occurrence_id 未写上）：")
                    + QString::fromStdString(attach_err);
            return info;
        }
    }

    // ---- 终结状态：离线导入也必须写回（2026-11-09 修）----
    //
    // 在线路径在 `pipeline_host.cpp` 解析成功后调 `mark_occurrence(…, "parsed")`，
    // 离线路径**从来没有**这一句：`record_occurrence()` 的默认状态是 `pending`，
    // 于是每个离线导入过的文件在源数据页永远显示"待解析"；而按 D-11 未解析行
    // 不给详情按钮——用户既看不出它其实已经能分析，也没有任何补救入口。
    //
    // 失败按 **best-effort** 处理（与在线路径一致）：文件与 Run 都已就位，状态列
    // 写失败只让这一行显示成"待解析"，不该把整次导入判失败——但必须留痕，
    // 否则下次还是只能靠翻库才知道。
    if (occurrence_id != 0 && s_.contexts != nullptr) {
        std::string state_err;
        if (!s_.contexts->mark_occurrence(occurrence_id, "parsed", std::string(), &state_err)) {
            const dva::log::kv fields[] = {
                dva::log::kv_int("occurrence", occurrence_id),
                dva::log::kv_text("code", state_err.empty() ? "mark_failed" : state_err.c_str()),
            };
            dva::log::write(dva::log::level::warn, "store", "source.occurrence.mark_failed",
                            "来源事件状态写回失败（该行会一直显示待解析）", fields, 2);
        }
    }

    // ---- 审计：离线载入也留一条带字段的记录 ----
    //
    // 这条路径原来**一句日志都没有**，事后只能翻库。字段刻意带上父目录名：
    // 日志按设计只写 basename（`Log.cpp` 的 `scrub_path`），而
    // `share/x.dxd` 与 `incoming/x.dxd` 是**两个不同文件**——只写 basename
    // 的话它们在这份日志里长得一模一样，等于没记。
    const QByteArray loaded_name = info.display_name.toUtf8();
    const QByteArray loaded_dir = QFileInfo(path).dir().dirName().toUtf8();
    const dva::log::kv loaded_fields[] = {
        dva::log::kv_text("file", loaded_name.constData()),
        dva::log::kv_text("dir", loaded_dir.constData()),
        dva::log::kv_int("bytes", static_cast<std::int64_t>(st.size)),
        dva::log::kv_int("mtime_ns", st.mtime_unix_ns),
        dva::log::kv_int("item", info.test_item_index),
        dva::log::kv_int("occurrence", occurrence_id),
        dva::log::kv_int("run", static_cast<std::int64_t>(run)),
        dva::log::kv_int("ms", load_timer.elapsed()),
    };
    dva::log::write(dva::log::level::info, "ui",
                    importing ? "offline.file.loaded" : "offline.file.viewed",
                    importing ? "离线文件载入完成（解析 + Run 登记）"
                              : "只读查看：已解析，未写来源账本（occurrence=0）",
                    loaded_fields, 8);
    return info;
}

std::vector<ui::shell::ParamSpec> OfflineWorkflow::params_of(const std::string &op_id) const
{
    std::vector<ui::shell::ParamSpec> out;
    if (s_.catalog == nullptr) {
        return out;
    }
    const OpMeta *meta = s_.catalog->meta(op_id);
    if (meta == nullptr) {
        return out;
    }
    out.reserve(meta->params.size());
    for (const ParamDecl &d : meta->params) {
        ui::shell::ParamSpec p;
        p.name = d.name;
        p.type = d.type;
        p.required = d.required;
        p.has_default = d.has_default;
        p.default_value = d.default_value;
        p.has_gt = d.has_gt;
        p.gt = d.gt;
        p.finite = d.finite;
        p.min_len = d.min_len;
        out.push_back(std::move(p));
    }
    return out;
}

ui::shell::RunOutcome OfflineWorkflow::run(const std::string &op_id,
                                           const std::map<std::string, double> &params, int channel)
{
    return run_impl(op_id, params, channel, -1);
}

ui::shell::RunOutcome OfflineWorkflow::run_pair(const std::string &op_id,
                                                const std::map<std::string, double> &params,
                                                int x_channel, int y_channel)
{
    return run_impl(op_id, params, x_channel, y_channel);
}

ui::shell::RunOutcome OfflineWorkflow::run_impl(const std::string &op_id,
                                                const std::map<std::string, double> &params,
                                                int channel, int second_channel)
{
    ui::shell::RunOutcome outcome;

    if (s_.analysis == nullptr || s_.tasks == nullptr || s_.store == nullptr) {
        outcome.error = QStringLiteral("分析服务未装配");
        return outcome;
    }
    if (parsed_ == nullptr) {
        outcome.error = QStringLiteral("尚未载入文件");
        return outcome;
    }
    const auto entry = s_.catalog != nullptr ? s_.catalog->find(op_id) : std::nullopt;
    if (!entry.has_value()) {
        outcome.error = QStringLiteral("算子不在目录里或没有能力声明");
        return outcome;
    }

    // ---- 0) 选中的通道必须真的有样本。用 `.at()` 会让"通道无效"变成异常，
    //         这里如实拒绝，界面才能把原因显示出来（而不是窗口消失）。
    const domain::Channel *ch = find_channel(channel);
    if (ch == nullptr) {
        outcome.error = QStringLiteral("通道 %1 不在本次数据集里").arg(channel);
        return outcome;
    }
    const auto samples_it = parsed_->samples.find(static_cast<application::ChannelId>(channel));
    if (samples_it == parsed_->samples.end() || samples_it->second.empty()) {
        outcome.error = QStringLiteral("通道 %1 没有可用样本").arg(channel);
        return outcome;
    }
    const std::vector<double> &channel_samples = samples_it->second;

    // ---- 0b) 需要采样率的算子遇到异步通道（如转速）必须**如实拒绝**。
    const double fs_hz = ch->axis.uniform.sample_rate_hz;
    const OpMeta *meta = s_.catalog != nullptr ? s_.catalog->meta(op_id) : nullptr;
    if (!(fs_hz > 0.0) && op_requires_sample_rate(meta)) {
        const QString ch_label = ch->name.empty() ? QStringLiteral("通道 %1").arg(channel + 1)
                                                  : QStringLiteral("通道 %1（%2）")
                                                            .arg(channel + 1)
                                                            .arg(QString::fromStdString(ch->name));
        outcome.error = QStringLiteral("%1是异步通道，没有采样率，不能做「%2」分析")
                                .arg(ch_label)
                                .arg(meta != nullptr && !meta->title.empty()
                                             ? QString::fromStdString(meta->title)
                                             : QString::fromStdString(op_id));
        return outcome;
    }

    // ---- 0c') 双通道请求（轴心轨迹 x/y）。界面层的 `evaluate_orbit_pair` 已经
    //          拦过一轮，服务端再兜一次：请求也可能来自别的调用点，不能靠 UI 保平安。
    //          两个 InputRef 顺序即目录参数顺序，引擎门面会绑成 x / y。
    const bool pair_mode = second_channel >= 0;
    const std::vector<double> *pair_y_samples = nullptr;
    if (pair_mode) {
        if (meta == nullptr || meta->array_params.size() != 2 || meta->array_params[0] != "x"
            || meta->array_params[1] != "y") {
            outcome.error = QStringLiteral("算子「%1」不接受 x / y 双通道输入")
                                    .arg(QString::fromStdString(op_id));
            return outcome;
        }
        const domain::Channel *y_ch = find_channel(second_channel);
        if (y_ch == nullptr) {
            outcome.error = QStringLiteral("Y 通道 %1 不在本次数据集里").arg(second_channel);
            return outcome;
        }
        const auto y_it =
                parsed_->samples.find(static_cast<application::ChannelId>(second_channel));
        if (y_it == parsed_->samples.end() || y_it->second.empty()) {
            outcome.error = QStringLiteral("Y 通道 %1 没有可用样本").arg(second_channel);
            return outcome;
        }
        pair_y_samples = &y_it->second;
        const double y_fs = y_ch->axis.uniform.sample_rate_hz;
        if (!(y_fs > 0.0)) {
            outcome.error = QStringLiteral("Y 通道「%1」是异步通道，没有统一采样率")
                                    .arg(QString::fromStdString(y_ch->name));
            return outcome;
        }
        if (y_ch->unit != ch->unit) {
            outcome.error = QStringLiteral("两路单位不同：X 为 %1，Y 为 %2")
                                    .arg(QString::fromStdString(ch->unit),
                                         QString::fromStdString(y_ch->unit));
            return outcome;
        }
        if (y_fs != fs_hz) {
            outcome.error = QStringLiteral("两路采样率不同：X %1 Hz，Y %2 Hz")
                                    .arg(fs_hz)
                                    .arg(y_fs);
            return outcome;
        }
        if (pair_y_samples->size() != channel_samples.size()) {
            outcome.error = QStringLiteral("两路长度不等：X %1 点，Y %2 点；轴心轨迹要求等长")
                                    .arg(static_cast<qlonglong>(channel_samples.size()))
                                    .arg(static_cast<qlonglong>(pair_y_samples->size()));
            return outcome;
        }
    }

    // ---- 0c) 多路数组输入：`data` + `speed`（阶次追踪）由转速通道补齐；
    //          其余的单通道路径喂不出来的算子如实拒绝（x/y 现在由上面的 0c' 接走）。
    //
    //          不拦的话失败点落在插件里，报 `invalid_argument`，界面显示
    //          "组装失败：invalid_argument"，和"程序坏了"分不开。
    const domain::Channel *speed_ch = nullptr;
    const std::vector<double> *speed_samples = nullptr;
    if (!pair_mode && op_input_count(meta) > 1) {
        if (is_data_plus_speed(meta)) {
            speed_ch = find_speed_channel();
            // 用户自己选了转速通道：喂进去等于"转速当振动、转速又是转速"，
            // 算出来的东西看着像图，其实没有意义。如实拒绝，不静默凑数。
            if (speed_ch != nullptr && static_cast<int>(speed_ch->id) == channel) {
                outcome.error =
                        QStringLiteral("「%1」需要振动通道；当前选中的是转速通道，请改选振动通道")
                                .arg(meta != nullptr && !meta->title.empty()
                                             ? QString::fromStdString(meta->title)
                                             : QString::fromStdString(op_id));
                return outcome;
            }
            if (speed_ch != nullptr) {
                const auto it =
                        parsed_->samples.find(static_cast<application::ChannelId>(speed_ch->id));
                if (it != parsed_->samples.end() && !it->second.empty()) {
                    speed_samples = &it->second;
                }
            }
            if (speed_samples == nullptr) {
                outcome.error =
                        QStringLiteral(
                                "「%1」需要转速通道（单位 rpm），本次数据集里没有可用的转速通道")
                                .arg(meta != nullptr && !meta->title.empty()
                                             ? QString::fromStdString(meta->title)
                                             : QString::fromStdString(op_id));
                return outcome;
            }
        } else {
            QString names;
            for (const std::string &n : meta->array_params) {
                if (!names.isEmpty()) {
                    names += QStringLiteral(" / ");
                }
                names += QString::fromStdString(n);
            }
            outcome.error =
                    QStringLiteral("「%1」需要 %2 路输入（%3），离线窗口一次只提供当前通道一路")
                            .arg(meta != nullptr && !meta->title.empty()
                                         ? QString::fromStdString(meta->title)
                                         : QString::fromStdString(op_id))
                            .arg(static_cast<int>(meta->array_params.size()))
                            .arg(names);
            return outcome;
        }
    }

    // ---- 1) 提交（八步校验 + 建记录 + 入队）。**走 AnalysisService**，不绕开它。
    //
    // 从这里开始，执行不再是本类的事：调度线程取走任务、`PipelineRunner` 执行、
    // `ResultAssembler` 组装。本类只做三件事——拼请求、等终态、取结果。
    //
    // ## 为什么必须改成这样（不是"更整洁"而已）
    //
    // 旧写法在 `submit()` 之后**自己** `tasks->start()` + `assembler->run()`。
    // `submit()` 内部已经 `scheduler.enqueue(tid)`，于是队列里那条记录永远没人取：
    //   * 每分析一次漏一个槽位 → 交互队列 32 个满了之后每次提交都被
    //     `queue_full` 拒（实测第 33 次，见 `tests/p9/offline_queue_probe.cpp`）；
    //   * 一旦派发线程打开，同一个任务会被执行两次（队列一次、这里一次），
    //     第二次 `start()` 在已 `Succeeded` 的任务上失败 → 状态机冲突。
    std::int64_t available = static_cast<std::int64_t>(channel_samples.size());
    if (pair_mode && pair_y_samples != nullptr) {
        available = std::min<std::int64_t>(
                available, static_cast<std::int64_t>(pair_y_samples->size()));
    }
    // 分析点数预算：默认 4096（与旧侧 `DW_ANALYSIS_N=4096` 的对照口径一致）。
    // 但要**吃转速序列**的算子必须按整段上限取——理由见 `needs_speed_series()`。
    // 50000 与旧侧 `RealDxdData.DefaultVibrationCap` 的默认上限同值，也是本文件
    // 既有的 `kAnalysisCapPoints`；1.95 s 里约 10 个转速点，够 `cumtrapz` 积分转角。
    const std::int64_t budget = needs_speed_series(meta)
            ? static_cast<std::int64_t>(kAnalysisCapPoints)
            : kAnalysisSamples;
    const std::int64_t count = std::min<std::int64_t>(budget, available);

    application::AnalysisRequest req;
    application::InputRef in;
    in.run = run_id_;
    in.channel = static_cast<application::ChannelId>(channel);
    in.start = 0;
    in.count = static_cast<std::uint64_t>(count);
    req.inputs.push_back(in);
    // 双通道：第二路与 X 同 run、同起点、同 count（引擎要求 x/y 等长）。
    if (pair_mode) {
        application::InputRef y_in;
        y_in.run = run_id_;
        y_in.channel = static_cast<application::ChannelId>(second_channel);
        y_in.start = 0;
        y_in.count = static_cast<std::uint64_t>(count);
        req.inputs.push_back(y_in);
    }
    // 第二路 = 转速通道：整段喂给算子（旧系统也是整段 `rpm_data`）。
    // `count = 0` 由 `resolve_range` 解释为"到通道末尾"——转速序列短得多，
    // 用 4096 点截断会让转速时间轴只覆盖振动数据的一小段。
    if (speed_samples != nullptr && speed_ch != nullptr) {
        application::InputRef speed_in;
        speed_in.run = run_id_;
        speed_in.channel = static_cast<application::ChannelId>(speed_ch->id);
        speed_in.start = 0;
        speed_in.count = 0;
        req.inputs.push_back(speed_in);
    }
    req.operator_id = op_id;
    req.options.input_policy = application::InputPolicy::kRejectIfExceeds;

    // 引擎由 `EngineRouter` 决定，**不在这里写死**（T-UI-020）。
    resolve_engine(op_id, &req);

    // `fs` / `n` 以数据为准，用户表单不得覆盖（与 S4a 的纪律一致）。
    req.parameters.emplace("fs", domain::ParamValue::make_f64(fs_hz));
    req.parameters.emplace("n", domain::ParamValue::make_f64(static_cast<double>(count)));
    for (const auto &kv : params) {
        if (kv.first == "fs" || kv.first == "n") {
            continue;
        }
        req.parameters[kv.first] = domain::ParamValue::make_f64(kv.second);
    }

    std::shared_ptr<const application::AnalysisResult> produced =
            submit_and_acquire(req, &outcome.error);
    if (produced == nullptr) {
        return outcome;
    }
    outcome.ok = true;
    outcome.result_id = std::to_string(produced->result_id);
    outcome.result = std::move(produced);
    return outcome;
}

std::shared_ptr<const application::AnalysisResult>
OfflineWorkflow::submit_and_acquire(const application::AnalysisRequest &req, QString *error)
{
    if (s_.analysis == nullptr || s_.tasks == nullptr || s_.store == nullptr) {
        *error = QStringLiteral("分析服务未装配");
        return nullptr;
    }

    const application::SubmitOutcome sub =
            s_.analysis->submit(req, application::TaskClass::kInteractive);
    if (!sub.ok) {
        *error = QStringLiteral("提交被拒：%1").arg(QString::fromStdString(sub.error.message_zh));
        return nullptr;
    }

    // ---- 等终态（唯一等待点）----
    //
    // 同步等待是**当前界面形态**的选择，不是接口的限制：`DvaPreviewDialog` 的
    // `run()` 本来就是同步的（忙态里拒绝重入）。等的是工作线程，所以界面在这段
    // 时间里没有响应，与改造前的时长相同——**没有变慢，但也不再漏队列槽位**。
    // 改成异步（先返回、终态到了再画）是独立的一片，属于界面改造。
    application::TaskView view;
    if (!s_.tasks->wait_terminal(sub.task.tid, kTerminalTimeoutMs, &view)) {
        *error = QStringLiteral("任务未在 %1 s 内结束（它可能仍在运行）")
                         .arg(kTerminalTimeoutMs / 1000);
        return nullptr;
    }
    if (view.state != application::TaskState::kSucceeded) {
        // 稳定码 + 引擎原文。只打稳定码时，`invalid_value` 无法区分
        // "转速非单调"和"数据太短"——那是用户唯一能自己纠正的两类错误。
        QString why = QString::fromStdString(terminal_reason_text(view.error_code));
        const QString detail = QString::fromStdString(view.error_message);
        const QString tail =
                (!detail.isEmpty() && detail != QString::fromStdString(view.error_code))
                ? detail
                : QString::fromStdString(view.error_code);
        if (!tail.isEmpty()) {
            why += QStringLiteral("（%1）").arg(tail);
        }
        *error = QStringLiteral("分析失败：%1").arg(why);
        return nullptr;
    }
    if (!view.result_id.has_value()) {
        // 成功终态却没有结果 id = 终态仲裁违约。**不当成"空结果"放过去**：
        // 那会让界面画出一张空图，而用户以为算子算出了空数据。
        *error = QStringLiteral("任务成功但没有结果 id（终态仲裁异常）");
        return nullptr;
    }

    std::shared_ptr<const application::AnalysisResult> produced =
            s_.store->acquire(*view.result_id);
    if (!produced) {
        *error = QStringLiteral("结果取不回来（store 未持有该 id）");
        return nullptr;
    }
    return produced;
}

void OfflineWorkflow::resolve_engine(const std::string &op_id,
                                     application::AnalysisRequest *req) const
{
    EngineChoice choice;
    if (s_.router != nullptr) {
        choice = s_.router->resolve(op_id, EngineScope::kOffline);
    } else {
        choice.engine_id = kEngineIdM2c;
    }
    req->engine_id = choice.engine_id;
    // 路由回退必须留痕：否则用户看到"我选了 MCR，数值却没变"时无从判断是
    // 回退了还是 MCR 算出来就这样。上下文由执行器建，事实要跟着请求走。
    if (!choice.note.empty()) {
        domain::Diagnostic note;
        note.code = "engine_fallback";
        note.message = choice.note;
        req->diagnostics.push_back(std::move(note));
    }
}

ui::shell::SourceSeries OfflineWorkflow::source_series(int channel, std::size_t max_points)
{
    QElapsedTimer timer;
    timer.start();
    ui::shell::SourceSeries out;
    const std::vector<double> *samples = channel_samples(channel, &out.error);
    if (samples == nullptr) {
        return out;
    }
    out.sample_count = samples->size();

    // min/max 桶降采样（T-VIEW-010：显示采样只走 src/ui/display，产物不进分析链路）。
    ui::SampleRequest req;
    req.y = samples->data();
    req.count = samples->size();
    req.first = 0;
    req.last = samples->size() - 1;
    req.px_width = max_points > 0 ? max_points : 1;
    std::vector<std::string> diags;
    const ui::DisplaySeries series = ui::sample(req, &diags);

    const domain::Channel *ch = find_channel(channel);
    double t0_s = 0.0;
    double dt_s = 0.0;
    const bool uniform = ch != nullptr && ch->axis.kind == domain::AxisSpec::Kind::uniform_time
            && ch->axis.uniform.sample_rate_hz > 0.0;
    if (uniform) {
        t0_s = ch->axis.uniform.t0_s;
        dt_s = 1.0 / ch->axis.uniform.sample_rate_hz;
        out.x_s.reserve(series.x.size());
        for (const double index : series.x) {
            out.x_s.push_back(t0_s + index * dt_s);
        }
    } else {
        out.x_s = std::move(series.x);
        out.axis_note = QStringLiteral("非等间隔通道，按点号显示");
    }
    out.y = std::move(series.y);
    out.ok = true;
    // 时域图用**整通道** min/max 包络，而频域/特征图用前 5 万点（`slice_by_ratio`）。
    // 这个口径差异原本完全不可见；此处如实记录，不修口径本身（属另立的功能改造）。
    dva::log::write(dva::log::level::info, "ui", "offline.source_series", "源波形显示序列已生成",
                    std::array<dva::log::kv, 5>{
                            {
                                    dva::log::kv_int("channel", channel),
                                    dva::log::kv_text("scope", "whole_file"),
                                    dva::log::kv_int("source_points",
                                                     static_cast<std::int64_t>(out.sample_count)),
                                    dva::log::kv_int("display_points",
                                                     static_cast<std::int64_t>(out.y.size())),
                                    dva::log::kv_int("ms", timer.elapsed()),
                            } }
                            .data(),
                    5);
    return out;
}

// ---- 建请求 / 摊平：同步与异步共用 ----
//
// 抽出来的理由不是"复用几行"，而是**不许两条路径对参数与输出名的理解分叉**：
// 异步路径如果自己拼一份 `req`，那么 `l` 守卫、`fs` 来源、区间换算任一处漂移，
// 都会变成"点详情算一次、切通道算一次，两次结果不一样"——最难查的一类 bug。

// ---- 结果缓存（S2）----
//
// 键的语义在 `dva/application/CacheKey.h`，这里只负责"用当前数据集的三个事实
// （身份键、引擎、区间）把键填满"以及"命中就跳过引擎"。

std::string OfflineWorkflow::engine_version_of(const std::string &engine_id) const
{
    if (s_.caps == nullptr || engine_id.empty()) {
        return std::string();
    }
    if (const EngineCapabilities::Info *info = s_.caps->info(engine_id)) {
        return info->engine_version;
    }
    return std::string();
}

void OfflineWorkflow::fill_cache_key(application::AnalysisRequest *req, std::uint64_t start,
                                     std::uint64_t count) const
{
    if (req == nullptr) {
        return;
    }
    application::CacheKeyInput in;
    in.identity_key = identity_key_;
    in.channel_id =
            req->inputs.empty() ? 0 : static_cast<std::int64_t>(req->inputs.front().channel);
    in.op_id = req->operator_id;
    if (s_.catalog != nullptr) {
        if (const OpMeta *meta = s_.catalog->meta(req->operator_id)) {
            in.op_version = meta->algorithm_version;
        }
    }
    // 引擎取**路由之后**的值：回退前的名字是"用户想用的"，回退后的才是"真正算的"。
    in.engine_id = req->engine_id;
    in.engine_version = engine_version_of(req->engine_id);
    in.start = start;
    in.count = count;
    in.parameters = &req->parameters;
    req->cache_key = application::build_cache_key(in);
}

bool OfflineWorkflow::has_declared_outputs(const application::AnalysisResult &result,
                                           const std::string &op_id) const
{
    const OpMeta *meta = s_.catalog != nullptr ? s_.catalog->meta(op_id) : nullptr;
    if (meta == nullptr) {
        return false;
    }
    if (result.outputs.size() < meta->output_names.size()) {
        return false; // 旧版结果路数更少：形状不符
    }
    for (std::size_t i = 0; i < meta->output_names.size(); ++i) {
        if (meta->output_is_text[i]) {
            continue; // 文本输出（diagnostics）不参与绘图
        }
        if (result.outputs[i].data.empty()) {
            return false; // 输出在但载荷为空：与 flatten_output 同一条判据
        }
    }
    return true;
}

std::shared_ptr<const application::AnalysisResult> OfflineWorkflow::try_cache_hit(
        const application::AnalysisRequest &req, const char *op_tag)
{
    if (req.cache_key.empty() || s_.store == nullptr) {
        return nullptr;
    }
    const std::optional<application::ResultId> id = s_.store->find_by_cache_key(req.cache_key);
    if (!id.has_value()) {
        dva::log::write(dva::log::level::info, "ui", "result.cache.miss", "结果缓存未命中",
                        std::array<dva::log::kv, 2>{ { dva::log::kv_text("op", op_tag),
                                                      dva::log::kv_text("reason", "absent") } }
                                .data(),
                        2);
        return nullptr;
    }
    std::shared_ptr<const application::AnalysisResult> produced = s_.store->acquire(*id);
    if (produced == nullptr) {
        // 键在、载荷没了（被清理或写坏）。**不能**当命中：那会画出一张空图。
        dva::log::write(
                dva::log::level::warn, "ui", "result.cache.miss", "结果缓存载荷缺失",
                std::array<dva::log::kv, 3>{ { dva::log::kv_text("op", op_tag),
                                              dva::log::kv_text("reason", "payload"),
                                              dva::log::kv_int("result", static_cast<std::int64_t>(
                                                                               *id)) } }
                        .data(),
                3);
        return nullptr;
    }
    if (!has_declared_outputs(*produced, req.operator_id)) {
        // 旧版结果可能换了输出路数/名字。**当 miss 回退重算**，不能当"分析失败"。
        dva::log::write(
                dva::log::level::warn, "ui", "result.cache.miss", "结果输出形状不符",
                std::array<dva::log::kv, 3>{ { dva::log::kv_text("op", op_tag),
                                              dva::log::kv_text("reason", "shape"),
                                              dva::log::kv_int("result", static_cast<std::int64_t>(
                                                                               *id)) } }
                        .data(),
                3);
        return nullptr;
    }
    dva::log::write(dva::log::level::info, "ui", "result.cache.hit", "结果缓存命中（跳过引擎）",
                    std::array<dva::log::kv, 2>{ { dva::log::kv_text("op", op_tag),
                                                  dva::log::kv_int(
                                                          "result",
                                                          static_cast<std::int64_t>(*id)) } }
                            .data(),
                    2);
    return produced;
}

bool OfflineWorkflow::build_feature_request(int channel, double l, int feature_id,
                                            double start_ratio, double stop_ratio,
                                            application::AnalysisRequest *req, QString *error,
                                            double *l_used, std::uint64_t *n)
{
    const std::vector<double> *samples = channel_samples(channel, error);
    if (samples == nullptr) {
        return false;
    }
    if (s_.catalog == nullptr || s_.catalog->meta("feature.analysis") == nullptr) {
        *error = QStringLiteral("算子不在目录里（feature.analysis）");
        return false;
    }
    const domain::Channel *ch = find_channel(channel);
    const double fs_hz = ch != nullptr ? ch->axis.uniform.sample_rate_hz : 0.0;
    if (!(fs_hz > 0.0)) {
        *error = QStringLiteral("该通道没有采样率，不能做特征分析");
        return false;
    }
    std::uint64_t start = 0;
    std::uint64_t count = 0;
    if (!slice_by_ratio(samples->size(), start_ratio, stop_ratio, &start, &count, error)) {
        return false;
    }

    // 分段长度守卫（旧 `FormRTA.cs:915-918`：`l*20 ≥ N → l = N/20`；目录要求 l ≥ 2）。
    double used = l >= 2.0 ? l : 2.0;
    if (used * 20.0 >= static_cast<double>(count)) {
        used = std::max(2.0, std::floor(static_cast<double>(count) / 20.0));
    }

    application::InputRef in;
    in.run = run_id_;
    in.channel = static_cast<application::ChannelId>(channel);
    in.start = start;
    in.count = count;
    req->inputs.push_back(in);
    req->operator_id = "feature.analysis";
    req->options.input_policy = application::InputPolicy::kRejectIfExceeds;
    resolve_engine("feature.analysis", req);
    req->parameters.emplace("fs", domain::ParamValue::make_f64(fs_hz));
    req->parameters.emplace("n", domain::ParamValue::make_f64(static_cast<double>(count)));
    req->parameters.emplace("l", domain::ParamValue::make_f64(used));
    req->parameters.emplace("feature_id", domain::ParamValue::make_f64(feature_id));

    *l_used = used;
    *n = count;
    // 键在**守卫之后**才算：`l_used` 与 `count` 才是真正喂给引擎的值。
    fill_cache_key(req, start, count);
    return true;
}

bool OfflineWorkflow::flatten_feature(const application::AnalysisResult &result,
                                      ui::shell::FeatureAnalysisSeries *out)
{
    const OpMeta *meta = s_.catalog != nullptr ? s_.catalog->meta("feature.analysis") : nullptr;
    if (meta == nullptr) {
        out->error = QStringLiteral("算子不在目录里（feature.analysis）");
        return false;
    }
    // 四个输出与旧 MATLAB 封装一一对应；缺任何一路都算失败——拼半张图等于
    // 让"算子没给"伪装成"数据就是平的"。
    if (!flatten_output(result, meta->output_names, "time_series", &out->time_series)
        || !flatten_output(result, meta->output_names, "feature", &out->feature)
        || !flatten_output(result, meta->output_names, "time_trends", &out->time_trends)
        || !flatten_output(result, meta->output_names, "feature_trends", &out->feature_trends)) {
        out->error = QStringLiteral("结果缺少特征序列输出（time_series/feature/time_trends/"
                                    "feature_trends）—— 实际输出：%1")
                             .arg(QString::fromStdString(output_ids_text(result)));
        return false;
    }
    out->ok = true;
    return true;
}

ui::shell::FeatureAnalysisSeries OfflineWorkflow::run_feature_analysis(int channel, double l,
                                                                       int feature_id,
                                                                       double start_ratio,
                                                                       double stop_ratio)
{
    ui::shell::FeatureAnalysisSeries out;
    application::AnalysisRequest req;
    if (!build_feature_request(channel, l, feature_id, start_ratio, stop_ratio, &req, &out.error,
                               &out.l_used, &out.n)) {
        return out;
    }
    // S2：命中缓存直接返回，**不提交任务**。形状不符当 miss（旧版结果可能换了输出名），
    // 不能把它当"分析失败"上屏。
    if (std::shared_ptr<const application::AnalysisResult> cached =
                try_cache_hit(req, "feature.analysis")) {
        ui::shell::FeatureAnalysisSeries cached_out;
        cached_out.n = out.n;
        cached_out.l_used = out.l_used;
        if (flatten_feature(*cached, &cached_out)) {
            return cached_out;
        }
        dva::log::write(dva::log::level::warn, "ui", "result.cache.miss", "结果输出形状不符",
                        std::array<dva::log::kv, 2>{ {
                                dva::log::kv_text("op", "feature.analysis"),
                                dva::log::kv_text("reason", "shape"),
                        } }
                                .data(),
                        2);
    }
    std::shared_ptr<const application::AnalysisResult> produced =
            submit_and_acquire(req, &out.error);
    if (produced == nullptr) {
        return out;
    }
    flatten_feature(*produced, &out);
    return out;
}

bool OfflineWorkflow::build_spectrum_request(int channel, double start_ratio, double stop_ratio,
                                             application::AnalysisRequest *req, QString *error)
{
    const std::vector<double> *samples = channel_samples(channel, error);
    if (samples == nullptr) {
        return false;
    }
    if (s_.catalog == nullptr || s_.catalog->meta("spectrum.bode") == nullptr) {
        *error = QStringLiteral("算子不在目录里（spectrum.bode）");
        return false;
    }
    const domain::Channel *ch = find_channel(channel);
    const double fs_hz = ch != nullptr ? ch->axis.uniform.sample_rate_hz : 0.0;
    if (!(fs_hz > 0.0)) {
        *error = QStringLiteral("该通道没有采样率，不能做频谱分析");
        return false;
    }
    std::uint64_t start = 0;
    std::uint64_t count = 0;
    if (!slice_by_ratio(samples->size(), start_ratio, stop_ratio, &start, &count, error)) {
        return false;
    }

    application::InputRef in;
    in.run = run_id_;
    in.channel = static_cast<application::ChannelId>(channel);
    in.start = start;
    in.count = count;
    req->inputs.push_back(in);
    req->operator_id = "spectrum.bode";
    req->options.input_policy = application::InputPolicy::kRejectIfExceeds;
    resolve_engine("spectrum.bode", req);
    req->parameters.emplace("fs", domain::ParamValue::make_f64(fs_hz));
    req->parameters.emplace("n", domain::ParamValue::make_f64(static_cast<double>(count)));
    fill_cache_key(req, start, count);
    return true;
}

bool OfflineWorkflow::flatten_spectrum(const application::AnalysisResult &result,
                                       ui::shell::SpectrumSeries *out)
{
    const OpMeta *meta = s_.catalog != nullptr ? s_.catalog->meta("spectrum.bode") : nullptr;
    if (meta == nullptr) {
        out->error = QStringLiteral("算子不在目录里（spectrum.bode）");
        return false;
    }
    if (!flatten_output(result, meta->output_names, "freq", &out->freq_hz)
        || !flatten_output(result, meta->output_names, "mag_db", &out->mag_db)) {
        out->error = QStringLiteral("结果缺少频谱输出（freq/mag_db）—— 实际输出：%1")
                             .arg(QString::fromStdString(output_ids_text(result)));
        return false;
    }
    out->ok = true;
    return true;
}

ui::shell::SpectrumSeries OfflineWorkflow::run_spectrum(int channel, double start_ratio,
                                                        double stop_ratio)
{
    ui::shell::SpectrumSeries out;
    application::AnalysisRequest req;
    if (!build_spectrum_request(channel, start_ratio, stop_ratio, &req, &out.error)) {
        return out;
    }
    if (std::shared_ptr<const application::AnalysisResult> cached =
                try_cache_hit(req, "spectrum.bode")) {
        ui::shell::SpectrumSeries cached_out;
        if (flatten_spectrum(*cached, &cached_out)) {
            return cached_out;
        }
        dva::log::write(dva::log::level::warn, "ui", "result.cache.miss", "结果输出形状不符",
                        std::array<dva::log::kv, 2>{ {
                                dva::log::kv_text("op", "spectrum.bode"),
                                dva::log::kv_text("reason", "shape"),
                        } }
                                .data(),
                        2);
    }
    std::shared_ptr<const application::AnalysisResult> produced =
            submit_and_acquire(req, &out.error);
    if (produced == nullptr) {
        return out;
    }
    flatten_spectrum(*produced, &out);
    return out;
}

const std::vector<double> *OfflineWorkflow::channel_samples(int channel, QString *error) const
{
    if (parsed_ == nullptr) {
        *error = QStringLiteral("尚未载入文件");
        return nullptr;
    }
    const domain::Channel *ch = find_channel(channel);
    if (ch == nullptr) {
        *error = QStringLiteral("通道 %1 不在本次数据集里").arg(channel);
        return nullptr;
    }
    const auto it = parsed_->samples.find(static_cast<application::ChannelId>(channel));
    if (it == parsed_->samples.end() || it->second.empty()) {
        *error = QStringLiteral("通道 %1 没有可用样本").arg(channel);
        return nullptr;
    }
    return &it->second;
}

bool OfflineWorkflow::slice_by_ratio(std::uint64_t total, double start_ratio, double stop_ratio,
                                     std::uint64_t *start, std::uint64_t *count,
                                     QString *error) const
{
    if (total == 0) {
        *error = QStringLiteral("通道没有样本");
        return false;
    }
    const double s = std::clamp(start_ratio, 0.0, 100.0);
    const double e = std::clamp(stop_ratio, 0.0, 100.0);
    const std::uint64_t start_i =
            static_cast<std::uint64_t>(static_cast<double>(total) * s / 100.0);
    const std::uint64_t stop_i = static_cast<std::uint64_t>(static_cast<double>(total) * e / 100.0);
    if (start_i >= stop_i) {
        *error = QStringLiteral("分析区间非法（起始 ≥ 终止）");
        return false;
    }
    std::uint64_t n = stop_i - start_i;
    if (n > kAnalysisCapPoints) {
        n = kAnalysisCapPoints; // 截断前段（旧 `Take(50000)`，见 kAnalysisCapPoints 注释）
    }
    *start = start_i;
    *count = n;
    return true;
}

bool OfflineWorkflow::flatten_output(const application::AnalysisResult &result,
                                     const std::vector<std::string> &output_names,
                                     const std::string &output_name, std::vector<double> *out)
{
    // 名字 → 位置（目录声明与引擎输出严格同序）；找不到名字 = 目录与引擎漂移，
    // 如实失败（调用方的错误信息会带上实际输出清单）。
    for (std::size_t i = 0; i < output_names.size(); ++i) {
        if (output_names[i] != output_name) {
            continue;
        }
        if (i >= result.outputs.size()) {
            return false;
        }
        const application::OutputDesc &desc = result.outputs[i];
        if (desc.data.empty()) {
            return false; // 输出在但载荷为空：按缺失处理，不给界面画"平线"的机会
        }
        // 行主序摊平（矩阵含多行时与旧窗体把 `double[,]` 拆成 List 的行为一致）。
        *out = desc.data;
        return true;
    }
    return false;
}

// ---------------------------------------------------------------- 异步（S1）
//
// 设计：`docs/design/ANALYSIS-OPEN-ASYNC-AND-RESULT-CACHE-DESIGN.md` §2。
//
// 三条纪律（接口注释里也有，这里重写是因为它们是本文件最容易改坏的地方）：
//   1. 方法**立即返回**：不在调用线程解析、不等终态；
//   2. 回调**永远投递到 GUI 线程，且永远异步**——命中走同步、未命中走异步的
//      两条路径迟早分叉，而且会在点击回调的调用栈里重入 UI；
//   3. 每个 token **至多回调一次**，被 `cancel()` 或新作业取代的不再回调。

void OfflineWorkflow::spawn_worker(std::function<void()> fn)
{
    auto done = std::make_shared<std::atomic<bool>>(false);
    std::thread thread([fn = std::move(fn), done]() {
        // 执行器抛异常不能让 `done` 永远为 false——那会让析构时 join 到一个
        // 早已结束的线程，且线程登记永远回收不掉。
        try {
            fn();
        } catch (...) {
            dva::log::write(dva::log::level::error, "ui", "analysis.async.worker_exception",
                            "异步作业抛异常（已捕获，线程继续收尾）", nullptr, 0);
        }
        done->store(true, std::memory_order_release);
    });
    std::lock_guard<std::mutex> lock(workers_mu_);
    workers_.push_back(WorkerSlot{ std::move(thread), std::move(done) });
}

void OfflineWorkflow::reap_workers()
{
    std::vector<WorkerSlot> finished;
    {
        std::lock_guard<std::mutex> lock(workers_mu_);
        for (auto it = workers_.begin(); it != workers_.end();) {
            if (it->done->load(std::memory_order_acquire)) {
                finished.push_back(std::move(*it));
                it = workers_.erase(it);
            } else {
                ++it;
            }
        }
    }
    // **在锁外 join**：线程退出时可能还要拿别的锁，锁内 join 会成环。
    for (WorkerSlot &slot : finished) {
        if (slot.thread.joinable()) {
            slot.thread.join();
        }
    }
}

ui::shell::JobHandle OfflineWorkflow::open_async(
        const QString &path, int test_item_index, QObject *ctx,
        std::function<void(ui::shell::JobHandle, ui::shell::FileInfo)> on_file,
        std::function<void(ui::shell::JobHandle, double)> on_progress)
{
    reap_workers();

    auto job = std::make_shared<OpenJob>();
    job->token = next_token_.fetch_add(1, std::memory_order_relaxed);
    job->ctx = QPointer<QObject>(ctx);
    job->on_file = std::move(on_file);
    {
        std::lock_guard<std::mutex> lock(open_mu_);
        open_jobs_[job->token] = job;
    }

    const QString path_copy = path;
    const int item = test_item_index;
    const application::StopToken stop = job->stop.token();

    // 进度：`IngestProgress` 是 0..1 的比例，投递到 GUI 由窗口决定怎么显示。
    application::IngestProgress progress;
    if (on_progress) {
        auto cb = std::move(on_progress);
        progress = [job, cb](double ratio) {
            post_to_gui(job->ctx, [job, cb, ratio]() {
                if (job->abandoned.load(std::memory_order_acquire)) {
                    return;
                }
                cb(ui::shell::JobHandle{ job->token }, ratio);
            });
        };
    }

    spawn_worker([this, job, path_copy, item, stop, progress]() {
        application::TestRunId run = 0;
        std::string identity;
        const ui::shell::FileInfo info = load_impl(path_copy, item, LoadMode::kView,
                                                   /*bind_members=*/false, &run, &identity, stop,
                                                   progress);
        post_to_gui(job->ctx, [this, job, info, run, identity]() {
            if (job->abandoned.load(std::memory_order_acquire)) {
                return;
            }
            {
                std::lock_guard<std::mutex> lock(open_mu_);
                open_jobs_.erase(job->token);
            }
            // **成员只在这里写**（GUI 线程）：worker 碰 `run_id_` / `parsed_` 就是数据竞争。
            if (info.ok && run != 0) {
                run_id_ = run;
                parsed_ = s_.repo != nullptr ? s_.repo->find_parsed(run) : nullptr;
                identity_key_ = identity;
            }
            if (job->on_file) {
                job->on_file(ui::shell::JobHandle{ job->token }, info);
            }
        });
    });

    return ui::shell::JobHandle{ job->token };
}

ui::shell::JobHandle OfflineWorkflow::request_overview(
        int channel, double l, int feature_id, double start_ratio, double stop_ratio, QObject *ctx,
        std::function<void(ui::shell::JobHandle, ui::shell::OverviewSeries)> on_ready)
{
    auto job = std::make_shared<PendingJob>();
    job->token = next_token_.fetch_add(1, std::memory_order_relaxed);
    job->ctx = QPointer<QObject>(ctx);
    job->on_overview = std::move(on_ready);

    // 时域包络在 GUI 线程算：它要 `parsed_`（GUI 线程所有），代价是整通道一次扫描
    // （7.68 M 点约 30 ms），远低于"可感知卡顿"的门槛；搬去 worker 反而要引入
    // 样本指针的跨线程生命周期问题——那是 S3 的范畴，不在 S1。
    job->source = source_series(channel, ui::shell::kSourcePreviewPoints);

    std::vector<application::AnalysisRequest> requests;
    application::AnalysisRequest feature_req;
    QString error;
    if (!build_feature_request(channel, l, feature_id, start_ratio, stop_ratio, &feature_req,
                               &error, &job->feature_l_used, &job->feature_n)) {
        ui::shell::OverviewSeries out;
        out.source = job->source;
        out.feature.error = error;
        out.spectrum.error = error;
        post_to_gui(job->ctx, [job, out]() {
            if (job->on_overview) {
                job->on_overview(ui::shell::JobHandle{ job->token }, out);
            }
        });
        return ui::shell::JobHandle{ job->token };
    }
    requests.push_back(std::move(feature_req));

    application::AnalysisRequest spectrum_req;
    if (!build_spectrum_request(channel, start_ratio, stop_ratio, &spectrum_req, &error)) {
        ui::shell::OverviewSeries out;
        out.source = job->source;
        out.feature.error = error;
        out.spectrum.error = error;
        post_to_gui(job->ctx, [job, out]() {
            if (job->on_overview) {
                job->on_overview(ui::shell::JobHandle{ job->token }, out);
            }
        });
        return ui::shell::JobHandle{ job->token };
    }
    requests.push_back(std::move(spectrum_req));

    start_pending(job, std::move(requests));
    return ui::shell::JobHandle{ job->token };
}

ui::shell::JobHandle OfflineWorkflow::request_column(
        int channel, double l, int feature_id, double start_ratio, double stop_ratio, QObject *ctx,
        std::function<void(ui::shell::JobHandle, ui::shell::SourceSeries,
                           ui::shell::FeatureAnalysisSeries)>
                on_ready)
{
    auto job = std::make_shared<PendingJob>();
    job->token = next_token_.fetch_add(1, std::memory_order_relaxed);
    job->ctx = QPointer<QObject>(ctx);
    job->on_column = std::move(on_ready);
    job->source = source_series(channel, ui::shell::kSourcePreviewPoints);

    application::AnalysisRequest feature_req;
    QString error;
    if (!build_feature_request(channel, l, feature_id, start_ratio, stop_ratio, &feature_req, &error,
                               &job->feature_l_used, &job->feature_n)) {
        ui::shell::SourceSeries src = job->source;
        ui::shell::FeatureAnalysisSeries fa;
        fa.error = error;
        post_to_gui(job->ctx, [job, src, fa]() {
            if (job->on_column) {
                job->on_column(ui::shell::JobHandle{ job->token }, src, fa);
            }
        });
        return ui::shell::JobHandle{ job->token };
    }
    std::vector<application::AnalysisRequest> requests;
    requests.push_back(std::move(feature_req));
    start_pending(job, std::move(requests));
    return ui::shell::JobHandle{ job->token };
}

void OfflineWorkflow::start_pending(std::shared_ptr<PendingJob> job,
                                    std::vector<application::AnalysisRequest> requests)
{
    job->tids.assign(requests.size(), 0);
    job->results.assign(requests.size(), std::nullopt);
    job->failures.assign(requests.size(), std::string());
    job->got.assign(requests.size(), false);
    job->remaining = static_cast<int>(requests.size());

    if (s_.analysis == nullptr || s_.tasks == nullptr || !subscriber_registered_) {
        // 退化路径：没有总线就等不到终态，只能同步算完再投递。
        // 结果语义不变（仍然异步投递），代价是调用线程被占住——必须留痕。
        dva::log::write(dva::log::level::warn, "ui", "analysis.async.degraded",
                        "终态订阅不可用：本次计算退化为同步", nullptr, 0);
        for (std::size_t i = 0; i < requests.size(); ++i) {
            QString err;
            std::shared_ptr<const application::AnalysisResult> produced =
                    submit_and_acquire(requests[i], &err);
            if (produced == nullptr) {
                job->failures[i] = err.toStdString();
            } else {
                job->results[i] = produced->result_id;
            }
        }
        finish_pending(job);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(pending_mu_);
        pending_by_token_[job->token] = job;
    }

    for (std::size_t i = 0; i < requests.size(); ++i) {
        // S2：命中缓存的那一路**不提交**，直接把已有结果挂进作业。
        // 两路里可能一路命中一路不命中——`remaining` 只按真正提交的数量算。
        if (std::shared_ptr<const application::AnalysisResult> cached =
                    try_cache_hit(requests[i], requests[i].operator_id.c_str())) {
            job->results[i] = cached->result_id;
            job->got[i] = true;
            --job->remaining;
            continue;
        }
        const application::SubmitOutcome sub =
                s_.analysis->submit(requests[i], application::TaskClass::kInteractive);
        if (!sub.ok) {
            // 提交失败：把已提交的那几路取消掉，别让它们白算。
            for (std::size_t k = 0; k < i; ++k) {
                s_.tasks->request_cancel(job->tids[k]);
            }
            {
                std::lock_guard<std::mutex> lock(pending_mu_);
                pending_by_token_.erase(job->token);
                for (application::TaskId tid : job->tids) {
                    pending_by_tid_.erase(tid);
                }
            }
            job->failures[i] = sub.error.message_zh.empty() ? sub.error.code : sub.error.message_zh;
            finish_pending(job); // 锁外：收尾里有磁盘 I/O（取结果）
            return;
        }
        job->tids[i] = sub.task.tid;
        std::lock_guard<std::mutex> lock(pending_mu_);
        pending_by_tid_[sub.task.tid] = job;
    }

    // 两路全部命中缓存：没有任何任务会跑，也不会有终态事件——直接收尾。
    // 漏了这一条的症状是"点详情一直转圈"（等一个永远不会来的终态）。
    if (job->remaining == 0) {
        {
            std::lock_guard<std::mutex> lock(pending_mu_);
            pending_by_token_.erase(job->token);
        }
        finish_pending(job); // 锁外：收尾里有磁盘 I/O
        return;
    }

    // 竞态兜底：调度器可能在 `submit` 返回后、我们登记之前就把任务跑完，
    // 那时终态事件已经投递过一轮（我们不在表里 → 丢弃）。补查一次当前状态，
    // `got[i]` 保证与正常事件不重复记账。
    for (std::size_t i = 0; i < requests.size(); ++i) {
        const std::optional<application::TaskView> view = s_.tasks->view(job->tids[i]);
        if (!view.has_value() || !application::is_terminal(view->state)) {
            continue;
        }
        on_terminal(view->tid, view->state, view->error_code, view->result_id);
    }
}

void OfflineWorkflow::on_event(const application::TerminalEvent &ev)
{
    on_terminal(ev.task_id, ev.state, ev.reason, ev.result_id);
}

void OfflineWorkflow::on_terminal(application::TaskId tid, application::TaskState state,
                                  const std::string &reason,
                                  std::optional<application::ResultId> result_id)
{
    std::shared_ptr<PendingJob> job;
    {
        std::lock_guard<std::mutex> lock(pending_mu_);
        const auto it = pending_by_tid_.find(tid);
        if (it == pending_by_tid_.end()) {
            return; // 不是本类关心的任务（批次任务等）
        }
        job = it->second;
        if (job->cancelled) {
            return;
        }
        std::size_t index = job->tids.size();
        for (std::size_t i = 0; i < job->tids.size(); ++i) {
            if (job->tids[i] == tid) {
                index = i;
                break;
            }
        }
        if (index == job->tids.size() || job->got[index]) {
            return; // 重复终态：事件与补查撞车
        }
        job->got[index] = true;
        if (state == application::TaskState::kSucceeded && result_id.has_value()) {
            job->results[index] = result_id;
        } else {
            job->failures[index] = reason.empty() ? "unknown" : reason;
        }
        --job->remaining;
        if (job->remaining > 0) {
            return;
        }
        // 全部到齐：从两张登记表里摘掉，之后不会被 cancel 或重复投递命中。
        for (application::TaskId other : job->tids) {
            pending_by_tid_.erase(other);
        }
        pending_by_token_.erase(job->token);
    }
    // 取结果 + 摊平放 worker：既不占总线投递线程（那是全进程唯一的），也不占 GUI。
    spawn_worker([this, job]() { finish_pending(job); });
}

void OfflineWorkflow::finish_pending(std::shared_ptr<PendingJob> job)
{
    ui::shell::OverviewSeries out;
    out.source = job->source;
    out.feature.n = job->feature_n;
    out.feature.l_used = job->feature_l_used;

    for (std::size_t i = 0; i < job->tids.size(); ++i) {
        const bool is_feature = i == 0;
        if (!job->results[i].has_value()) {
            // 失败原因分两种：有稳定码就翻译，没有就是"没提交/被取消"——
            // **不能**把空码翻成"未知原因"，那会让取消看起来像故障。
            const QString why = job->failures[i].empty()
                    ? QStringLiteral("已取消或未提交")
                    : QString::fromStdString(terminal_reason_text(job->failures[i]));
            const QString text = QStringLiteral("分析失败：%1").arg(why);
            if (is_feature) {
                out.feature.error = text;
            } else {
                out.spectrum.error = text;
            }
            continue;
        }
        std::shared_ptr<const application::AnalysisResult> produced =
                s_.store != nullptr ? s_.store->acquire(*job->results[i]) : nullptr;
        if (produced == nullptr) {
            const QString text = QStringLiteral("结果取不回来（store 未持有该 id）");
            if (is_feature) {
                out.feature.error = text;
            } else {
                out.spectrum.error = text;
            }
            continue;
        }
        if (is_feature) {
            flatten_feature(*produced, &out.feature);
        } else {
            flatten_spectrum(*produced, &out.spectrum);
        }
    }

    post_to_gui(job->ctx, [job, out]() {
        if (job->on_overview) {
            job->on_overview(ui::shell::JobHandle{ job->token }, out);
            return;
        }
        if (job->on_column) {
            job->on_column(ui::shell::JobHandle{ job->token }, out.source, out.feature);
        }
    });
}

void OfflineWorkflow::cancel(ui::shell::JobHandle job)
{
    if (!job.valid()) {
        return;
    }
    // 解析阶段：置停止标志，`IngestService` 在通道边界早退。
    {
        std::lock_guard<std::mutex> lock(open_mu_);
        const auto it = open_jobs_.find(job.token);
        if (it != open_jobs_.end()) {
            it->second->abandoned.store(true, std::memory_order_release);
            it->second->stop.request_stop();
            open_jobs_.erase(it);
            return;
        }
    }
    // 计算阶段：标记取消 + 逐路请求取消（不可取消的算子会被后端拒绝，如实回显）。
    std::vector<application::TaskId> tids;
    {
        std::lock_guard<std::mutex> lock(pending_mu_);
        const auto it = pending_by_token_.find(job.token);
        if (it == pending_by_token_.end()) {
            return;
        }
        std::shared_ptr<PendingJob> pending = it->second;
        pending->cancelled = true;
        tids = pending->tids;
        pending_by_token_.erase(it);
        for (application::TaskId tid : tids) {
            pending_by_tid_.erase(tid);
        }
    }
    if (s_.tasks != nullptr) {
        for (application::TaskId tid : tids) {
            if (tid != 0) {
                s_.tasks->request_cancel(tid);
            }
        }
    }
}

std::vector<application::TerminalEvent> OfflineWorkflow::query_terminal_since(std::uint64_t seq)
{
    // 追平交给总线自己的历史表：本类没有独立的通知存储，也不该有第二份事实源。
    return s_.bus != nullptr ? s_.bus->query_terminal_since(seq)
                             : std::vector<application::TerminalEvent>{};
}

application::SubscriberId OfflineWorkflow::id() const
{
    return kSubscriberId;
}

} // namespace app
} // namespace dva
