// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `PipelineHost` 的实现（S1）。顺序、失败回写、暂停语义见头文件。

#include "pipeline_host.h"

#include "dva/application/PathText.h"
#include "dva/platform/Log.h"

#include <algorithm>
#include <chrono>
#include <thread>
#include <utility>

namespace dva {
namespace app {

namespace {

/// 暂停后换项目时等在途文件收尾的上限。暂停已经停了扫描，worker 只剩收尾，
/// 通常几十毫秒；2 s 是"别把界面冻住"与"别误判忙"之间的取舍——超时就拒绝
/// （`test_item_busy`），让用户重试，而不是赌一把错归属。
constexpr int kSwitchDrainMs = 2000;

/// `handle()` 的在途计数（RAII：任何 return 路径都会减回去）。
struct ActiveFileGuard
{
    explicit ActiveFileGuard(std::atomic<int> &n) : count(n)
    {
        count.fetch_add(1, std::memory_order_acq_rel);
    }
    ~ActiveFileGuard() { count.fetch_sub(1, std::memory_order_acq_rel); }
    ActiveFileGuard(const ActiveFileGuard &) = delete;
    ActiveFileGuard &operator=(const ActiveFileGuard &) = delete;
    std::atomic<int> &count;
};

/// `AdmissionRejectReason` → `FileRow::error_code` 用的稳定串。
/// 直接复用 `application::to_string`，不另起一套词表（两套必然漂移）。
std::string reason_code(application::AdmissionRejectReason reason)
{
    return std::string(application::to_string(reason));
}

/// 路径文本 → basename（日志字段 `file` 用）。与 `display_name_of` 同一口径，
/// 区别只是入参是**字符串路径**而不是身份键（会话事件里只有 path）。
std::string display_name_of_from_path(const std::string &path)
{
    std::string name = application::path_to_utf8(application::path_from_utf8(path).filename());
    if (name.empty()) {
        name = path;
    }
    return name;
}

/// 与最近文件表同一口径的文件名（basename；空回落完整路径）。
/// 与 `handle()` 里两处 upsert 的写法同源；那是既有代码（本卡不重构），
/// 预览捕获这里用同一份逻辑的最小封装。
std::string display_name_of(const application::DiscoveryKey &key)
{
    std::string name =
            application::path_to_utf8(application::path_from_utf8(key.canonical_path).filename());
    if (name.empty()) {
        name = key.canonical_path;
    }
    return name;
}

} // namespace

PipelineHost::PipelineHost(PipelineDeps deps, PipelineConfig cfg)
    : deps_(deps), cfg_(std::move(cfg))
{
    stability_.quiet_ms = cfg_.stability_quiet_ms;
    stability_.require_readable = true;
    stability_.min_bytes = 0; // 旧系统的 1 MiB 阈值会静默漏掉小试验文件
}

PipelineHost::~PipelineHost()
{
    shutdown();
    // 会话行正常收尾（best effort）：析构路径上报错也无处显示。
    if (session_row_id_ != 0 && deps_.contexts != nullptr) {
        std::string end_err;
        (void)deps_.contexts->end_monitor_session(session_row_id_, "stopped", &end_err);
        session_row_id_ = 0;
    }
}

bool PipelineHost::select_test_item(std::uint32_t index, std::string *err)
{
    if (running_.load(std::memory_order_acquire)) {
        if (err != nullptr) {
            *err = "test_item_locked";
        }
        return false;
    }
    if (session_ != nullptr) {
        // 暂停 ≠ 停止：会话还开着，快照不能换（§3.4）。但用户要能"暂停后换项目"
        // （2026-11-04 交互要求），所以这里**结束**旧会话再换——一个 session row
        // 不能挂两个项目快照。
        //
        // 结束是**有界排空**的：队列里还有待处理 / 还有文件正在处理时拒绝切换
        // （`test_item_busy`），否则那些文件会带着**新**项目的快照落库——正是
        // D-16 禁止的静默错归属。暂停后 worker 仍在收尾，通常几十毫秒就空。
        if (!drain_in_flight(kSwitchDrainMs)) {
            if (err != nullptr) {
                *err = "test_item_busy";
            }
            return false;
        }
        session_->request_stop();
        if (monitor_.joinable()) {
            monitor_.join();
        }
        session_.reset();
        running_.store(false, std::memory_order_release);
        // 会话行收尾：库里不能留一条永不结束的会话（下次 start 开新行）。
        if (session_row_id_ != 0 && deps_.contexts != nullptr) {
            std::string end_err;
            (void)deps_.contexts->end_monitor_session(session_row_id_, "stopped", &end_err);
            session_row_id_ = 0;
        }
        active_context_ = application::TestItemContext{};
    }
    // 可用性现在就判：让"选了一个不存在的项目"在启动前报出来，而不是启动时。
    if (deps_.test_items != nullptr && deps_.test_items->ok
        && deps_.test_items->make_context(index) == std::nullopt) {
        if (err != nullptr) {
            *err = "test_item_unavailable";
        }
        return false;
    }
    cfg_.test_item_index = index;
    return true;
}

bool PipelineHost::drain_in_flight(int timeout_ms) const
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(q_mu_);
            if (pending_.empty() && active_files_.load(std::memory_order_acquire) == 0) {
                return true;
            }
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

bool PipelineHost::start(std::string *err)
{
    const auto fail = [err](const char *code) {
        // 预检拒绝发生在 MonitorSession 创建之前，不会产生 SessionEvent；
        // 必须在这里落一条稳定事件，否则"点击启动无反应"只存在于 UI 返回码。
        const dva::log::kv fields[] = { dva::log::kv_text("code",
                                                          code == nullptr ? "unknown" : code) };
        dva::log::write(dva::log::level::error, "io", "monitor.session.start_rejected",
                        "监控会话启动预检拒绝", fields, 1);
        if (err != nullptr) {
            *err = code;
        }
        return false;
    };

    if (running_.load(std::memory_order_acquire)) {
        return true;
    }
    if (deps_.clock == nullptr || deps_.probe == nullptr || deps_.seen == nullptr
        || deps_.ingestion == nullptr || deps_.files == nullptr) {
        return fail("not_configured");
    }
    // D-10：归档是解析的前置条件。没有归档根就没有"先复制后解析"，不启动。
    if (deps_.archive == nullptr || cfg_.archive_root.empty()) {
        return fail("archive_unavailable");
    }
    // journal 不给就失去"崩溃也不丢待入队"的保证；生产必须给（MonitorSession 文件头）。
    if (deps_.journal == nullptr) {
        return fail("journal_unavailable");
    }
    if (cfg_.directory.empty()) {
        return fail("not_configured");
    }

    {
        std::lock_guard<std::mutex> lock(q_mu_);
        pending_.clear();
    }
    in_flight_.clear();

    // ---- 项目上下文在**第一个文件之前**冻结（设计 D-1/D-2）----
    //
    // 目录缺失 → 沿用旧行为（只解析不分析、无项目上下文）；这不能静默升级成
    // "有项目"——那会让旧路径的结果假装可追溯。
    active_context_ = application::TestItemContext{};
    if (deps_.test_items != nullptr && deps_.test_items->ok) {
        std::optional<application::TestItemContext> resolved =
                deps_.test_items->make_context(cfg_.test_item_index);
        if (!resolved.has_value()) {
            return fail("test_item_unavailable");
        }
        active_context_ = std::move(*resolved);

        // 快照 + 会话行（G-1）。持久化失败**不启动**：没有退路的监控写出来的
        // Occurrence 会宣称"可追溯"，而那正是 D-16 禁止的静默降级。
        if (deps_.contexts != nullptr) {
            std::string ctx_err;
            const std::string snapshot_id =
                    deps_.contexts->persist_snapshot(active_context_, &ctx_err);
            if (snapshot_id.empty()) {
                if (err != nullptr) {
                    *err = "snapshot_persist_failed";
                }
                note_error("snapshot_persist_failed", ctx_err);
                return false;
            }
            const std::optional<std::int64_t> session_row =
                    deps_.contexts->begin_monitor_session(snapshot_id, cfg_.directory, &ctx_err);
            if (!session_row.has_value()) {
                if (err != nullptr) {
                    *err = "session_persist_failed";
                }
                note_error("session_persist_failed", ctx_err);
                return false;
            }
            session_row_id_ = *session_row;
        }
    }

    queue_ = std::make_unique<application::InMemoryAdmissionQueue>(cfg_.queue_capacity);
    // consumer 在**监控线程**里被同步调用：只做入 deque + notify，不碰 I/O。
    queue_->set_consumer([this](const application::FileCandidate &cand) {
        {
            std::lock_guard<std::mutex> lock(q_mu_);
            pending_.push_back(cand);
        }
        q_cv_.notify_one();
    });

    admission_ = std::make_unique<application::FileAdmission>(*deps_.clock, *deps_.probe,
                                                              deps_.ledger, deps_.seen, stability_);

    application::SessionConfig sc;
    sc.directory = cfg_.directory;
    sc.stable_source_id = cfg_.stable_source_id;
    sc.patterns = cfg_.patterns;
    sc.recursive = false;
    sc.scan_period_ms = cfg_.scan_period_ms;
    sc.start_policy = cfg_.start_policy;
    sc.backfill_window_ms = cfg_.backfill_window_ms;

    session_ = std::make_unique<application::MonitorSession>(
            sc, *deps_.clock, *deps_.probe, *queue_, *deps_.seen, deps_.ledger, deps_.journal);
    session_->set_event_sink([this](const application::SessionEvent &ev) { on_session_event(ev); });

    std::string start_err;
    if (!session_->start(&start_err)) {
        if (err != nullptr) {
            *err = start_err.empty() ? std::string("session_start_failed") : start_err;
        }
        session_.reset();
        return false;
    }

    // 先起工作线程再起监控线程：反过来的话，监控线程第一批 `try_push` 会撞进
    // 一个还没人消费的 deque（不致命，但会让"启动瞬间"的行为依赖线程调度）。
    if (!worker_.joinable()) {
        worker_ = std::thread([this]() { worker_loop(); });
    }
    if (!monitor_.joinable()) {
        monitor_ = std::thread([this]() { monitor_loop(); });
    }
    running_.store(true, std::memory_order_release);
    return true;
}

void PipelineHost::monitor_loop()
{
    if (session_ != nullptr) {
        // `run()` 在 `request_stop()` 或 stop token 置位后返回。
        session_->run(session_stop_.token());
    }
}

void PipelineHost::worker_loop()
{
    for (;;) {
        application::FileCandidate cand;
        {
            std::unique_lock<std::mutex> lock(q_mu_);
            q_cv_.wait(lock,
                       [this]() { return !pending_.empty() || worker_stop_.stop_requested(); });
            if (pending_.empty()) {
                return; // 只有"停止且没有待处理"才退出：已入队的照常做完
            }
            cand = std::move(pending_.front());
            pending_.pop_front();
        }
        handle(cand);
    }
}

void PipelineHost::handle(const application::FileCandidate &cand)
{
    // 在途计数：`select_test_item` 在暂停态换项目前要等它归零（归属边界）。
    ActiveFileGuard active_guard(active_files_);
    if (admission_ == nullptr || deps_.archive == nullptr || deps_.ingestion == nullptr
        || deps_.files == nullptr) {
        const dva::log::kv fields[] = {
            dva::log::kv_int("admission", admission_ != nullptr ? 1 : 0),
            dva::log::kv_int("archive", deps_.archive != nullptr ? 1 : 0),
            dva::log::kv_int("ingestion", deps_.ingestion != nullptr ? 1 : 0),
            dva::log::kv_int("files", deps_.files != nullptr ? 1 : 0),
        };
        dva::log::write(dva::log::level::error, "io", "source.pipeline.dependencies_missing",
                        "采集处理依赖未装配，候选文件未处理", fields, 4);
        return;
    }

    const application::AdmissionDecision dec = admission_->decide(cand, in_flight_);
    if (!dec.accepted) {
        // M2 自己已经把 seen 回写成 `kRejected`（可重试）并带原因。
        // 这里只把"为什么还没解析"落到表格上，不改状态机。
        const std::string code = dec.reason.has_value() ? reason_code(*dec.reason) : "rejected";
        // ★ 必须带文件名：事故当天两个文件**大小相同**（109086208），只写 code+bytes
        //   的话日志里根本分不出被拒的是哪一个。basename 是工程基线允许的粒度。
        const std::string rejected_name = display_name_of(dec.key);
        const dva::log::kv rejected[] = {
            dva::log::kv_text("code", code.c_str()),
            dva::log::kv_text("file", dva::log::scrub_path(rejected_name.c_str())),
            dva::log::kv_int("bytes", static_cast<std::int64_t>(cand.size))
        };
        dva::log::write(dva::log::level::warn, "io", "source.admission.rejected",
                        "源文件未通过接纳", rejected, 3);
        {
            std::lock_guard<std::mutex> lock(mu_);
            last_error_code_ = code;
            last_error_detail_ = dec.detail_zh;
        }
        if (deps_.files != nullptr) {
            deps_.files->set_parse_state(row_id_of(dec.key), application::FileParseState::kPending,
                                         code);
        }
        return;
    }

    const application::DiscoveryKey &key = dec.identity.key;
    const std::string row_id = row_id_of(key);
    in_flight_.insert(key);

    // ---- 来源事件（设计 §3.6 / D-5）：归属写在 Occurrence，不写 files ----
    //
    // file_pk 此刻还不知道（files 行在解析后才落库），按 DDL 留 NULL。
    // 持久化失败**不中断处理**：文件照常走复制/解析，但快照里会少一条
    // 来源——这件事通过 last_error 暴露，而不是静默。
    std::int64_t occurrence_id = 0;
    if (deps_.contexts != nullptr && session_row_id_ != 0) {
        application::OccurrenceDraft draft;
        draft.identity_key = key.str();
        draft.test_item_snapshot_id = active_context_.snapshot.config_digest.empty()
                ? std::string()
                : active_context_.id() + "@" + active_context_.snapshot.config_digest;
        draft.origin = application::SourceOrigin::kMonitor;
        draft.monitor_session_id = session_row_id_;
        draft.discovered_unix_ns =
                deps_.clock != nullptr ? deps_.clock->wallclock_unix_ms() * 1000000LL : 0;
        std::string occ_err;
        const std::optional<std::int64_t> occ = deps_.contexts->record_occurrence(draft, &occ_err);
        if (occ.has_value()) {
            occurrence_id = *occ;
        } else {
            note_error("occurrence_rejected", occ_err);
            const dva::log::kv fields[] = { dva::log::kv_text("code", "occurrence_rejected") };
            dva::log::write(dva::log::level::warn, "store", "source.occurrence.persist_failed",
                            "来源记录持久化失败；文件继续处理但关联记录缺失", fields, 1);
        }
    }

    // ---- 行：先登记"已发现"，让页面立刻能看到它 ----
    {
        application::FileRow row;
        row.id = row_id;
        row.path = key.canonical_path;
        row.display_name = application::path_to_utf8(
                application::path_from_utf8(key.canonical_path).filename());
        if (row.display_name.empty()) {
            row.display_name = key.canonical_path;
        }
        row.test_item_index = static_cast<int>(cfg_.test_item_index);
        row.test_item_name = active_context_.name_snapshot();
        row.parse_state = application::FileParseState::kPending;
        row.archive_state = application::FileArchiveState::kNotArchived;
        row.discovered_at_unix_ns =
                deps_.clock != nullptr ? deps_.clock->wallclock_unix_ms() * 1000000LL : 0;
        row.bytes = key.size;
        deps_.files->upsert(std::move(row));
    }

    // ---- M4：复制到本地归档（D-10 的顺序，不可换）----
    const application::ArchiveOutcome ao =
            deps_.archive->archive_source(dec.identity, cfg_.test_item_index);
    if (!ao.verified()) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            ++archive_failed_;
            last_error_code_ = ao.error_code;
            last_error_detail_ = ao.error_message;
        }
        // 带文件名（同 admission/parsed 的理由）：失败必须能指认到文件。
        const std::string archive_name = display_name_of(key);
        const dva::log::kv failure[] = {
            dva::log::kv_text("code", ao.error_code.c_str()),
            dva::log::kv_text("file", dva::log::scrub_path(archive_name.c_str())),
            dva::log::kv_int("bytes", static_cast<std::int64_t>(key.size)),
        };
        dva::log::write(dva::log::level::error, "io", "source.archive.failed",
                        ao.error_message.c_str(), failure, 3);
        deps_.files->set_parse_state(row_id, application::FileParseState::kPending, ao.error_code);
        // 归档失败**可重试**（磁盘满、目标被占用都是暂时的）。
        // 用 `kUnreadable` 而不是 `kPolicyBlocked`：后者是永久拒绝，会把文件钉死。
        deps_.seen->mark_admission_rejected(key, application::AdmissionRejectReason::kUnreadable);
        in_flight_.erase(key);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        ++archived_;
    }
    deps_.files->upsert([&]() {
        application::FileRow row;
        row.id = row_id;
        row.path = key.canonical_path;
        row.display_name = application::path_to_utf8(
                application::path_from_utf8(key.canonical_path).filename());
        if (row.display_name.empty()) {
            row.display_name = key.canonical_path;
        }
        row.test_item_index = static_cast<int>(cfg_.test_item_index);
        row.test_item_name = active_context_.name_snapshot();
        row.parse_state = application::FileParseState::kPending;
        row.archive_state = application::FileArchiveState::kArchived;
        row.discovered_at_unix_ns =
                deps_.clock != nullptr ? deps_.clock->wallclock_unix_ms() * 1000000LL : 0;
        row.bytes = key.size;
        return row;
    }());

    // ---- M3：解析**副本**（不是共享目录上的原件）----
    //
    // 非 const：解析结果要搬进 `IRunRepository`（`ParsedRun` 是 move-only）。
    application::IngestOutcome io =
            deps_.ingestion->ingest(dec.identity, ao.target_path, worker_stop_.token());
    if (!io.ok) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            ++parse_failed_;
            last_error_code_ = std::string(application::to_string(io.failure.code));
            last_error_detail_ = io.failure.message_zh;
        }
        const std::string failure_code = application::to_string(io.failure.code);
        const std::string parse_name = display_name_of(key);
        const dva::log::kv failure[] = {
            dva::log::kv_text("code", failure_code.c_str()),
            dva::log::kv_text("file", dva::log::scrub_path(parse_name.c_str())),
            dva::log::kv_int("bytes", static_cast<std::int64_t>(key.size)),
        };
        dva::log::write(dva::log::level::error, "io", "source.parse.failed",
                        io.failure.message_zh.c_str(), failure, 3);
        deps_.files->set_parse_state(row_id, application::FileParseState::kFailed, failure_code);
        deps_.seen->mark_admission_rejected(key, application::AdmissionRejectReason::kUnreadable);
        in_flight_.erase(key);
        // 解析失败也留痕（§3.6）："失败文件归哪个项目"要能查。
        if (occurrence_id != 0 && deps_.contexts != nullptr) {
            std::string occ_err;
            (void)deps_.contexts->mark_occurrence(
                    occurrence_id, "parse_failed",
                    std::string(application::to_string(io.failure.code)), &occ_err);
        }
        return;
    }

    // ---- 项目上下文进 Run（设计 §3.7）：从会话快照复制，不读任何全局/UI 状态 ----
    io.run.test_item_index = static_cast<std::int32_t>(cfg_.test_item_index);
    io.run.test_item_id = active_context_.id();
    io.run.test_item_name = active_context_.name_snapshot();
    io.run.test_item_snapshot_id = active_context_.snapshot.config_digest.empty()
            ? std::string()
            : active_context_.id() + "@" + active_context_.snapshot.config_digest;

    {
        std::lock_guard<std::mutex> lock(mu_);
        ++parsed_;
    }
    // 同样带文件名：只写 `source.file.parsed bytes=... channels=...` 时，
    // 两条解析记录分不出是两个文件还是同一个文件被处理了两次。
    const std::string parsed_name = display_name_of(key);
    const dva::log::kv parsed_fields[] = {
        dva::log::kv_text("file", dva::log::scrub_path(parsed_name.c_str())),
        dva::log::kv_int("bytes", static_cast<std::int64_t>(key.size)),
        dva::log::kv_int("channels", static_cast<std::int64_t>(io.run.usable_channel_count())),
    };
    dva::log::write(dva::log::level::info, "io", "source.file.parsed", "源文件解析完成",
                    parsed_fields, 3);
    deps_.files->set_parse_state(row_id, application::FileParseState::kParsed);
    // 解析成功 → 跨进程幂等命中（台账里 archive_source 已写 kVerified）。
    deps_.seen->mark_processed(key);
    in_flight_.erase(key);

    if (occurrence_id != 0 && deps_.contexts != nullptr) {
        std::string occ_err;
        (void)deps_.contexts->mark_occurrence(occurrence_id, "parsed", std::string(), &occ_err);
    }

    // ---- 通道曲线预览（T-UI-021）：解析完成当场捕获 ----
    //
    // 放在 `submit_batch` 之前是硬约束：入仓后 `ParsedRun` 被搬走，批次终态还要
    // release——"GUI 轮询时波形已释放"正是捕获存储存在的原因（channel_preview_store.h）。
    capture_preview(io, display_name_of(key));

    // ---- S2：一文件一批的在线特征分析 ----
    //
    // 放在 `mark_processed` 之后：文件"已解析"这件事与"分析提交成功"是两件事，
    // 分析失败不该让文件回到可重试队列（那会把同一个 109 MB 文件反复解析）。
    submit_batch(io, occurrence_id);
}

void PipelineHost::set_preview_capture(PreviewCaptureFn fn)
{
    preview_capture_ = std::move(fn);
}

ChannelPreviewData PipelineHost::channel_preview() const
{
    return preview_.load();
}

void PipelineHost::capture_preview(const application::IngestOutcome &io,
                                   const std::string &display_name)
{
    if (preview_capture_ == nullptr) {
        return; // 未注入（无 Qt 宿主/用例）：不捕获，行为与 T-UI-021 之前一致
    }
    std::string skip_reason;
    ChannelPreviewData data = preview_capture_(io, display_name, &skip_reason);
    if (!skip_reason.empty()) {
        // 捕获失败（编程性错误）不上屏：generation 不变，页面上一次显示保持。
        // 日志必须能看见——静默丢预览的症状是"曲线不动了"，没人知道为什么。
        const dva::log::kv kvs[] = { dva::log::kv_text("reason", skip_reason.c_str()),
                                     dva::log::kv_text(
                                             "file", dva::log::scrub_path(display_name.c_str())) };
        dva::log::write(dva::log::level::warn, "io", "source.preview.captured_skipped",
                        "通道曲线预览未捕获", kvs, 2);
        return;
    }

    std::uint64_t points_total = 0;
    for (const ChannelPreviewChannel &ch : data.channels) {
        points_total += ch.x.size();
    }
    const std::int64_t channel_count = static_cast<std::int64_t>(data.channels.size());
    preview_.store(std::move(data)); // 之后 data 是 moved-from，不能再读
    // 不写样本值、文件名过 scrub_path（工程基线 §17.3）。
    const dva::log::kv kvs[] = {
        dva::log::kv_int("channels", channel_count),
        dva::log::kv_int("points_total", static_cast<std::int64_t>(points_total)),
        dva::log::kv_text("file", dva::log::scrub_path(display_name.c_str()))
    };
    dva::log::write(dva::log::level::info, "io", "source.preview.captured", "通道曲线预览已捕获",
                    kvs, 3);
}

void PipelineHost::submit_batch(application::IngestOutcome &io, std::int64_t occurrence_id)
{
    if (deps_.runs == nullptr || deps_.batches == nullptr) {
        return; // 未装配：S1 行为（只解析，不分析）
    }

    const application::FeaturePolicy *policy = policy_of(cfg_.test_item_index);
    if (policy == nullptr) {
        note_error("feature_policy_missing",
                   "项目特征子集不可用（config/TestItems.ini 未加载，或项目号 "
                           + std::to_string(cfg_.test_item_index) + " 越界）");
        const dva::log::kv fields[] = { dva::log::kv_int(
                "test_item_index", static_cast<std::int64_t>(cfg_.test_item_index)) };
        dva::log::write(dva::log::level::error, "engine", "analysis.policy.unavailable",
                        "项目特征策略不可用，跳过分析批次", fields, 1);
        return;
    }
    if (policy->feature_ids.empty()) {
        note_error("feature_subset_empty",
                   "项目 " + std::to_string(cfg_.test_item_index) + " 的特征子集为空");
        const dva::log::kv fields[] = { dva::log::kv_int(
                "test_item_index", static_cast<std::int64_t>(cfg_.test_item_index)) };
        dva::log::write(dva::log::level::warn, "engine", "analysis.policy.empty",
                        "项目特征子集为空，跳过分析批次", fields, 1);
        return;
    }

    // 窗口长度要在**搬走 run 之前**算：入仓之后只剩 `TestRunId`。
    const std::vector<application::ChannelId> channels = analysable_channels(io.run);
    const std::uint64_t window = window_len(io.run);
    if (channels.empty() || window == 0) {
        note_error("no_analysable_channel",
                   "文件里没有可用于特征分析的通道（全为转速/键相、无采样率或空通道）");
        const dva::log::kv fields[] = { dva::log::kv_int(
                "channels", static_cast<std::int64_t>(io.run.usable_channel_count())) };
        dva::log::write(dva::log::level::warn, "engine", "analysis.input.no_channels",
                        "输入数据没有可分析通道", fields, 1);
        return;
    }

    const application::TestRunId run_id = deps_.runs->add(std::move(io.run));
    if (run_id == 0) {
        note_error("run_rejected", "数据集被仓库拒绝（仓库未装配或额度不足）");
        dva::log::write(dva::log::level::error, "store", "analysis.run.rejected",
                        "数据集仓库拒绝接收解析结果", nullptr, 0);
        return;
    }

    // Run → Occurrence（设计 §3.6）：分析链写入的 Run 必须能追到来源。
    if (occurrence_id != 0 && deps_.contexts != nullptr) {
        std::string attach_err;
        if (!deps_.contexts->attach_run(occurrence_id, static_cast<std::int64_t>(run_id),
                                        &attach_err)) {
            note_error("occurrence_attach_failed", attach_err);
        }
    }

    application::BatchPlan plan;
    // 批次标签用**名称快照**：改名后历史批次仍显示当时的项目名（D-7）。
    plan.label_zh = (active_context_.name_snapshot().empty()
                             ? "项目 " + std::to_string(cfg_.test_item_index)
                             : active_context_.name_snapshot())
            + " · " + std::to_string(policy->feature_ids.size()) + " 项特征";
    plan.run = run_id;
    plan.test_item_index = cfg_.test_item_index;
    // 显式给通道清单：与"窗口"用**同一个**判据（`analysable_channels`）。
    // 让协调器自己按 `is_usable` 挑会把转速通道带进来——它没有 fs，20 项全失败。
    plan.channels = channels;
    plan.feature_ids.reserve(policy->feature_ids.size());
    for (const application::FeatureId id : policy->feature_ids) {
        plan.feature_ids.push_back(id.value);
    }
    // `fs` 与 `feature_id` 由协调器按通道/计划项填；这里只给"整批共用"的分段长度。
    // `n` **不填**：它必须等于这一路输入的长度，而各路通道可能不等长——填一个
    // 常数就是给不同通道算不同段数。目录里 `n` 的默认值 0 恰好就是"取 data 长度"。
    plan.common_params["l"] =
            application::ParamValue::make_f64(static_cast<double>(segment_for(window)));
    plan.window.start = 0;
    plan.window.max_points = cfg_.analysis_max_points;
    plan.policy = application::BatchPolicy::kBestEffort;
    plan.engine_id = cfg_.engine_id;

    const application::BatchCoordinator::StartResult started = deps_.batches->start(plan);
    if (!started.ok) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            ++batch_failed_;
        }
        const dva::log::kv failed[] = {
            dva::log::kv_text("code", started.error_code.c_str()),
            dva::log::kv_int("run_id", static_cast<std::int64_t>(run_id)),
            dva::log::kv_int("features", static_cast<std::int64_t>(plan.feature_ids.size()))
        };
        dva::log::write(dva::log::level::error, "engine", "analysis.batch.failed",
                        started.error_message.c_str(), failed, 3);
        note_error(started.error_code, started.error_message);
        // 批次没起来 → 这份数据集不会再有人用。立刻放手，否则就是纯泄漏
        // （而"分析没起来"在界面上是个错误，用户不会知道内存还在涨）。
        if (cfg_.release_run_after_batch) {
            deps_.runs->release(run_id);
        }
        return;
    }

    {
        std::lock_guard<std::mutex> lock(batch_mu_);
        run_of_batch_[run_id] = started.id;
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        ++batches_started_;
    }
    const dva::log::kv started_fields[] = {
        dva::log::kv_int("batch_id", static_cast<std::int64_t>(started.id)),
        dva::log::kv_int("run_id", static_cast<std::int64_t>(run_id)),
        dva::log::kv_int("features", static_cast<std::int64_t>(plan.feature_ids.size())),
        dva::log::kv_int("channels", static_cast<std::int64_t>(plan.channels.size()))
    };
    dva::log::write(dva::log::level::info, "engine", "analysis.batch.started", "分析批次已启动",
                    started_fields, 4);
}

const application::FeaturePolicy *PipelineHost::policy_of(std::uint32_t test_item_index) const
{
    if (deps_.test_items == nullptr || !deps_.test_items->ok) {
        return nullptr;
    }
    if (test_item_index >= deps_.test_items->policies.size()) {
        return nullptr; // 越界不猜默认项目：算错项目的特征比不算危险
    }
    return &deps_.test_items->policies[test_item_index];
}

std::vector<application::ChannelId>
PipelineHost::analysable_channels(const application::ParsedRun &run) const
{
    std::vector<application::ChannelId> out;
    for (const domain::Channel &channel : run.run.channels) {
        if (!application::BatchCoordinator::is_usable(channel)) {
            continue; // 质量不可用 / 0 样本 / 转速 / 键相
        }
        // 特征分析的 `fs` 来自**通道轴**（`feature.analysis` 要求 `fs > 0`）。
        // 没有均匀时间轴的通道（异步转速、按角度/阶次采样的通道）算不出 fs：
        // 旧系统用 `1 / mean(Δt)` 硬凑一个，对转速通道那个数是假的。
        // 真样本实测：4 路里 3 路振动 + 1 路转速（1567 点、无采样率）——
        // 不过滤就会把转速通道也提交 20 次，20 次全失败。
        if (channel.axis.kind != domain::AxisSpec::Kind::uniform_time) {
            continue;
        }
        if (!(channel.axis.uniform.sample_rate_hz > 0.0)) {
            continue;
        }
        out.push_back(channel.id);
    }
    return out;
}

std::uint64_t PipelineHost::window_len(const application::ParsedRun &run) const
{
    std::uint64_t len = 0;
    const std::vector<application::ChannelId> channels = analysable_channels(run);
    for (const application::ChannelId id : channels) {
        const domain::Channel *channel = run.run.find(id);
        if (channel == nullptr) {
            continue;
        }
        const std::uint64_t capped = cfg_.analysis_max_points == 0
                ? channel->sample_count
                : std::min(channel->sample_count, cfg_.analysis_max_points);
        if (len == 0 || capped < len) {
            len = capped;
        }
    }
    return len;
}

std::uint64_t PipelineHost::segment_for(std::uint64_t window) const
{
    std::uint64_t l = cfg_.feature_segment < 2 ? 2 : cfg_.feature_segment;
    // 旧系统守卫（`FormRTA.cs:517-520`）：`l*20 >= N` 时把 l 收到 N/20，
    // 保证分段数不少于约 20。不做这一步时，一个 3 000 点的文件会只剩 6 段，
    // 趋势曲线短到看不出东西，而用户会以为是算法有问题。
    if (window > 0 && l * 20 >= window) {
        const std::uint64_t shrunk = window / 20;
        l = shrunk < 2 ? 2 : shrunk;
    }
    return l;
}

void PipelineHost::on_batch_terminal(application::BatchId id)
{
    application::TestRunId run = 0;
    {
        std::lock_guard<std::mutex> lock(batch_mu_);
        for (auto it = run_of_batch_.begin(); it != run_of_batch_.end(); ++it) {
            if (it->second == id) {
                run = it->first;
                run_of_batch_.erase(it);
                break;
            }
        }
    }
    if (run != 0 && cfg_.release_run_after_batch && deps_.runs != nullptr) {
        deps_.runs->release(run);
    }
}

void PipelineHost::pause()
{
    if (session_ == nullptr) {
        return;
    }
    session_->request_stop();
    if (monitor_.joinable()) {
        monitor_.join();
    }
    running_.store(false, std::memory_order_release);
    if (deps_.clock != nullptr) {
        paused_at_unix_ns_ = deps_.clock->wallclock_unix_ms() * 1000000LL;
    }
}

bool PipelineHost::resume(std::string *err)
{
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }
    if (session_ == nullptr) {
        // 从没启动过 → 走完整的 start()（它会做目录/凭据预检）。
        return start(err);
    }

    // 暂停期间出现的文件必须能被捡回来：`kOnlyNew` 的基线登记会把它们当成
    // "启动前就存在"而永久跳过。所以恢复用 `kBackfill`，窗口 = [暂停时刻, 现在]。
    application::SessionConfig sc;
    sc.directory = cfg_.directory;
    sc.stable_source_id = cfg_.stable_source_id;
    sc.patterns = cfg_.patterns;
    sc.recursive = false;
    sc.scan_period_ms = cfg_.scan_period_ms;
    sc.start_policy = application::SessionStartPolicy::kBackfill;
    const std::int64_t now_ns =
            deps_.clock != nullptr ? deps_.clock->wallclock_unix_ms() * 1000000LL : 0;
    sc.backfill_window_ms = std::max<std::int64_t>(1000, (now_ns - paused_at_unix_ns_) / 1000000LL);

    session_stop_.reset();
    session_ = std::make_unique<application::MonitorSession>(
            sc, *deps_.clock, *deps_.probe, *queue_, *deps_.seen, deps_.ledger, deps_.journal);
    session_->set_event_sink([this](const application::SessionEvent &ev) { on_session_event(ev); });

    std::string start_err;
    if (!session_->start(&start_err)) {
        if (err != nullptr) {
            *err = start_err.empty() ? std::string("session_start_failed") : start_err;
        }
        return false;
    }
    if (!monitor_.joinable()) {
        monitor_ = std::thread([this]() { monitor_loop(); });
    }
    running_.store(true, std::memory_order_release);
    return true;
}

void PipelineHost::shutdown()
{
    session_stop_.request_stop();
    if (session_ != nullptr) {
        session_->request_stop();
    }
    if (monitor_.joinable()) {
        monitor_.join();
    }
    worker_stop_.request_stop();
    q_cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
    running_.store(false, std::memory_order_release);
}

PipelineSnapshot PipelineHost::snapshot() const
{
    PipelineSnapshot out;
    out.running = running_.load(std::memory_order_acquire);
    if (session_ != nullptr) {
        out.session_state = session_->state();
        out.counters = session_->counters();
    }
    if (queue_ != nullptr) {
        out.queue_depth = queue_->depth();
        out.queue_capacity = queue_->capacity();
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        out.archived = archived_;
        out.parsed = parsed_;
        out.parse_failed = parse_failed_;
        out.archive_failed = archive_failed_;
        out.batches_started = batches_started_;
        out.batch_failed = batch_failed_;
        out.last_error_code = last_error_code_;
        out.last_error_detail = last_error_detail_;
    }
    out.analysis_ready = deps_.runs != nullptr && deps_.batches != nullptr
            && policy_of(cfg_.test_item_index) != nullptr;
    out.runs_resident = deps_.runs != nullptr ? deps_.runs->size() : 0;
    out.curves_generation = preview_.generation();
    return out;
}

application::ScanReport PipelineHost::scan_once()
{
    if (session_ == nullptr) {
        application::ScanReport report;
        report.error_code = "not_started";
        return report;
    }
    return session_->scan_once();
}

application::IFileQuery *PipelineHost::file_query()
{
    return deps_.files;
}

void PipelineHost::set_daily_stats_source(IDailyStatsSource *source)
{
    daily_stats_source_ = source;
}

DailyStats PipelineHost::daily_stats() const
{
    // 持久域优先：它是唯一能让"今日"在**重启之后**仍然成立的来源。
    // 注意它在"还没点启动监控"时也要返回数字——重启后的第一屏正是要靠它
    // 显示今天的处理量（事故现场：重启后四张卡全 0）。
    if (daily_stats_source_ != nullptr) {
        const std::int64_t now_ns =
                deps_.clock != nullptr ? deps_.clock->wallclock_unix_ms() * 1000000LL : 0;
        // "今日"= 本地时区零点之后。时区折算只在这一处（`local_midnight_unix_ns`），
        // 持久域实现只认时间下界——两边各算一次必然在夏令时那天分歧。
        return daily_stats_source_->today(local_midnight_unix_ns(now_ns));
    }
    if (session_ == nullptr) {
        // 没有持久域、也没启动过会话：**没有可查的东西**。
        // 页面据此显示 `—`（P9 §8.2），而不是 `0`（那是"查了、今天没有"）。
        return DailyStats{};
    }
    // 降级 = 本次运行。计数器来源与 `snapshot()` 相同口径（`admitted` 是文件数，
    // `pushed` 是尝试次数，**不能**拿后者顶替前者）。
    const PipelineSnapshot snap = snapshot();
    return session_daily_stats(snap.counters.admitted, snap.parsed,
                               snap.parse_failed + snap.archive_failed + snap.counters.abandoned);
}

void PipelineHost::set_recent_files_source(IRecentFilesSource *source)
{
    recent_files_source_ = source;
}

application::FileQueryPage PipelineHost::recent_files(std::size_t limit)
{
    application::FileQueryPage page;
    page.scope = application::QueryScope::kSession;
    page.total_exact = true;

    // 会话行：本次运行的状态最准（持久行只在解析完成时落库，且不更新状态列）。
    std::vector<application::FileRow> session_rows;
    if (deps_.files != nullptr) {
        const application::FileQueryPage session_page = deps_.files->list(
                application::FileFilter{}, application::FileSortKey::kDiscoveredAtDesc, "", limit);
        session_rows = session_page.rows;
        if (!session_page.error.code.empty()) {
            page.error = session_page.error;
        }
    }

    if (recent_files_source_ == nullptr) {
        page.rows = std::move(session_rows);
        page.total = page.rows.size();
        return page;
    }

    const std::int64_t now_ns =
            deps_.clock != nullptr ? deps_.clock->wallclock_unix_ms() * 1000000LL : 0;
    // "今日"的边界只在这里算一次（与 `daily_stats()` 同一处口径）。
    const std::int64_t since_ns = local_midnight_unix_ns(now_ns);

    std::string history_error;
    std::vector<application::FileRow> history =
            recent_files_source_->recent(since_ns, limit, &history_error);
    page.scope = application::QueryScope::kPersistent;

    // 按 id 合并：持久行先入，会话行覆盖同 id —— 本次运行的状态更新鲜。
    // 顺序用插入序 + 事后排序，不依赖 map 的键序（键是身份串，没有时间含义）。
    std::map<std::string, std::size_t> at;
    std::vector<application::FileRow> merged;
    merged.reserve(history.size() + session_rows.size());
    for (application::FileRow &row : history) {
        if (row.discovered_at_unix_ns < since_ns) {
            continue; // 持久域理论上已经按窗口过滤；这里是防御，不是主判据
        }
        at[row.id] = merged.size();
        merged.push_back(std::move(row));
    }
    for (application::FileRow &row : session_rows) {
        if (row.discovered_at_unix_ns < since_ns) {
            continue; // 跨零点仍在跑的会话：昨天发现的行不属于"今日"
        }
        const auto it = at.find(row.id);
        if (it != at.end()) {
            merged[it->second] = std::move(row);
        } else {
            at[row.id] = merged.size();
            merged.push_back(std::move(row));
        }
    }

    std::stable_sort(merged.begin(), merged.end(),
                     [](const application::FileRow &a, const application::FileRow &b) {
                         return a.discovered_at_unix_ns > b.discovered_at_unix_ns;
                     });
    if (merged.size() > limit) {
        merged.resize(limit);
    }
    page.total = merged.size();
    page.rows = std::move(merged);

    // 持久域查不了（库没升级/表缺失）：**不能**静默退回"只有本次运行"，
    // 那会让表头写着"今日"而实际只有几行。错误码上屏，页面照原样显示原因。
    if (!history_error.empty() && page.error.code.empty()) {
        page.error.kind = application::FileQueryError::Kind::kInternal;
        page.error.code = history_error;
    }
    return page;
}

void PipelineHost::on_session_event(const application::SessionEvent &ev)
{
    // 监控会话是在线采集的边界：把状态迁移和扫描统计写入统一日志。
    //
    // ## 路径怎么写（2026-11-06 事故的教训）
    //
    // 旧注释写的是"不记录 ev.path（可能含用户名/共享目录）"，于是**哪个文件**
    // 被跳过、被拒、被解析，日志里全都没有——两个同样大小的文件同时出现时，
    // 光看日志无法判断被拒的是哪一个。工程基线 §17.3 的口径是"路径只写
    // basename 或 hash"，basename 本来就允许。所以现在统一写 `file`（basename，
    // 过 `scrub_path`）——完整路径仍然不落盘。
    const char *event = "monitor.session.unknown";
    dva::log::level lv = dva::log::level::info;
    switch (ev.kind) {
    case application::SessionEventKind::kStarted:
        event = "monitor.session.started";
        break;
    case application::SessionEventKind::kStartFailed:
        event = "monitor.session.start_failed";
        lv = dva::log::level::error;
        break;
    case application::SessionEventKind::kResumed:
        event = "monitor.session.resumed";
        break;
    case application::SessionEventKind::kPaused:
        event = "monitor.session.paused";
        lv = dva::log::level::warn;
        break;
    case application::SessionEventKind::kScanned:
        event = "monitor.session.scanned";
        // 每轮一条：默认级别下不落盘（大目录会淹掉日志），由下面的心跳兜底。
        lv = dva::log::level::debug;
        break;
    case application::SessionEventKind::kSkipped:
        // 逐文件一条（政策跳过）。同理降 debug——**总数**由 started/心跳报出来，
        // "哪个文件"是排查时才需要的细节。
        event = "monitor.scan.skipped";
        lv = dva::log::level::debug;
        break;
    case application::SessionEventKind::kStopped:
        event = "monitor.session.stopped";
        break;
    case application::SessionEventKind::kError:
        event = "monitor.session.error";
        lv = dva::log::level::error;
        break;
    case application::SessionEventKind::kDegraded:
        event = "monitor.session.degraded";
        lv = dva::log::level::warn;
        break;
    case application::SessionEventKind::kRecovered:
        event = "monitor.session.recovered";
        break;
    }

    const std::string file_name = ev.path.empty() ? std::string() : display_name_of_from_path(ev.path);
    const dva::log::kv fields[] = {
        dva::log::kv_text("state", application::to_string(ev.state)),
        dva::log::kv_text("code", ev.code.c_str()),
        dva::log::kv_text("file", dva::log::scrub_path(file_name.c_str())),
        dva::log::kv_int("policy",
                         static_cast<std::int64_t>(ev.policy == application::SessionStartPolicy::kBackfill
                                                           ? 1
                                                           : (ev.policy
                                                                              == application::SessionStartPolicy::kManual
                                                                      ? 2
                                                                      : 0))),
        dva::log::kv_int("rounds", static_cast<std::int64_t>(ev.counters.rounds)),
        dva::log::kv_int("enumerated", static_cast<std::int64_t>(ev.counters.enumerated)),
        // ★ 三个**跳过**计数必须进日志：事故当天 205 轮扫描跳过了 205 次，
        //   而日志里一个数都没有——"被策略跳过"与"扫描没看见"长得一样。
        dva::log::kv_int("skipped_in_window",
                         static_cast<std::int64_t>(ev.counters.skipped_in_window)),
        dva::log::kv_int("skipped_seen", static_cast<std::int64_t>(ev.counters.skipped_seen)),
        dva::log::kv_int("skipped_processed",
                         static_cast<std::int64_t>(ev.counters.skipped_processed)),
        dva::log::kv_int("baseline", static_cast<std::int64_t>(ev.counters.baseline)),
        // 两个口径都写出来，且**名字**就说明了口径：发现的是"文件数"，
        // 入队的是"尝试次数"。只写一个会让读日志的人重复这次事故的误判。
        dva::log::kv_int("admitted", static_cast<std::int64_t>(ev.counters.admitted)),
        dva::log::kv_int("pushed", static_cast<std::int64_t>(ev.counters.pushed)),
        dva::log::kv_int("pending_admission",
                         static_cast<std::int64_t>(ev.counters.pending_admission)),
    };
    dva::log::write(lv, "io", event, ev.detail_zh.c_str(), fields,
                    sizeof(fields) / sizeof(fields[0]));

    if (ev.kind == application::SessionEventKind::kScanned)
        maybe_emit_scan_heartbeat(ev);

    if (ev.kind == application::SessionEventKind::kError
        || ev.kind == application::SessionEventKind::kDegraded
        || ev.kind == application::SessionEventKind::kStartFailed) {
        note_error(ev.code, ev.detail_zh);
    }
}

void PipelineHost::maybe_emit_scan_heartbeat(const application::SessionEvent &ev)
{
    // 默认级别是 info，而每轮扫描是 debug —— 于是"监控在跑"这件事在日志里
    // 完全不可见：线程死了与目录里没有新文件长得一样。这里每分钟补一条 info 级
    // 心跳（速率与 scan_period 无关，60 s 一条不会淹掉日志）。
    constexpr std::int64_t kHeartbeatPeriodMs = 60000;
    std::int64_t now_ms = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        now_ms = deps_.clock != nullptr ? deps_.clock->monotonic_ms() : 0;
        if (last_heartbeat_ms_ != 0 && now_ms - last_heartbeat_ms_ < kHeartbeatPeriodMs)
            return;
        last_heartbeat_ms_ = now_ms;
    }
    const dva::log::kv fields[] = {
        dva::log::kv_int("rounds", static_cast<std::int64_t>(ev.counters.rounds)),
        dva::log::kv_int("enumerated", static_cast<std::int64_t>(ev.counters.enumerated)),
        dva::log::kv_int("skipped_seen", static_cast<std::int64_t>(ev.counters.skipped_seen)),
        dva::log::kv_int("skipped_processed",
                         static_cast<std::int64_t>(ev.counters.skipped_processed)),
        dva::log::kv_int("baseline", static_cast<std::int64_t>(ev.counters.baseline)),
        dva::log::kv_int("admitted", static_cast<std::int64_t>(ev.counters.admitted)),
        dva::log::kv_int("pushed", static_cast<std::int64_t>(ev.counters.pushed)),
        dva::log::kv_int("pending_admission",
                         static_cast<std::int64_t>(ev.counters.pending_admission)),
    };
    dva::log::write(dva::log::level::info, "io", "monitor.scan.heartbeat",
                    "监控心跳：扫描仍在继续（跳过/准入的累计数）", fields,
                    sizeof(fields) / sizeof(fields[0]));
}

void PipelineHost::note_error(const std::string &code, const std::string &detail)
{
    std::lock_guard<std::mutex> lock(mu_);
    last_error_code_ = code;
    last_error_detail_ = detail;
}

std::string PipelineHost::row_id_of(const application::DiscoveryKey &key) const
{
    return key.str();
}

} // namespace app
} // namespace dva
