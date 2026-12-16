// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 监控会话实现（P5-S6-01）。
//
// 三处刻意的实现选择，都在对应位置写了理由：
//   1. 时间窗对**所有**策略都算（`kOnlyNew` 用 `[MIN, MAX]`），而不是只在
//      `kBackfill` 分支里用——v2.0 的伪代码 bug 让 SC-01 必红；
//   2. 队列满时把 attempts 记进 `seen`（借 `mark_admission_rejected(kQuotaExceeded)`），
//      而不是记在候选上——候选是值对象，丢一次计数就没了；
//   3. `max_rounds > 0` 视为测试模式，不按真实时间等待：`ManualClock` 不会
//      自己前进，按真实时间等下去就是死锁。

#include "dva/application/MonitorSession.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <utility>

namespace dva {
namespace application {

const char *to_string(SessionStartPolicy policy) noexcept
{
    switch (policy) {
    case SessionStartPolicy::kOnlyNew:
        return "only_new";
    case SessionStartPolicy::kBackfill:
        return "backfill";
    case SessionStartPolicy::kManual:
        return "manual";
    }
    return "unknown";
}

const char *to_string(SessionState state) noexcept
{
    switch (state) {
    case SessionState::kIdle:
        return "idle";
    case SessionState::kStarting:
        return "starting";
    case SessionState::kRunning:
        return "running";
    case SessionState::kPaused:
        return "paused";
    case SessionState::kStopped:
        return "stopped";
    case SessionState::kFailed:
        return "failed";
    }
    return "unknown";
}

const char *to_string(SessionEventKind kind) noexcept
{
    switch (kind) {
    case SessionEventKind::kStarted:
        return "session_started";
    case SessionEventKind::kStartFailed:
        return "session_start_failed";
    case SessionEventKind::kResumed:
        return "session_resumed";
    case SessionEventKind::kPaused:
        return "session_paused";
    case SessionEventKind::kScanned:
        return "session_scanned";
    case SessionEventKind::kStopped:
        return "session_stopped";
    case SessionEventKind::kError:
        return "session_error";
    case SessionEventKind::kDegraded:
        return "monitor_degraded";
    case SessionEventKind::kRecovered:
        return "monitor_recovered";
    case SessionEventKind::kSkipped:
        return "skipped";
    }
    return "unknown";
}

// ------------------------------------------------------------ InMemoryAdmissionQueue

InMemoryAdmissionQueue::InMemoryAdmissionQueue(std::size_t capacity) : capacity_(capacity) { }

bool InMemoryAdmissionQueue::try_push(const FileCandidate &cand)
{
    Consumer consumer;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (consumer_) {
            // 同步消费者的语义是"入队即被取走"，队列深度恒为 0、容量不生效。
            // **刻意不在锁内调消费者**：它会去 `FileAdmission::decide()` 并回写
            // seen，那里面有自己的锁；在锁内调它就是两把锁嵌套。
            consumer = consumer_;
        } else {
            if (items_.size() >= capacity_) {
                ++rejected_full_;
                return false;
            }
            items_.push_back(cand);
            return true;
        }
    }
    if (consumer)
        consumer(cand);
    return true;
}

std::size_t InMemoryAdmissionQueue::depth() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return items_.size();
}

std::size_t InMemoryAdmissionQueue::capacity() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return capacity_;
}

bool InMemoryAdmissionQueue::pop(FileCandidate *out)
{
    std::lock_guard<std::mutex> lock(mu_);
    if (items_.empty())
        return false;
    if (out != nullptr)
        *out = items_.front();
    items_.erase(items_.begin());
    return true;
}

std::uint64_t InMemoryAdmissionQueue::rejected_full() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return rejected_full_;
}

void InMemoryAdmissionQueue::set_consumer(Consumer consumer)
{
    std::lock_guard<std::mutex> lock(mu_);
    consumer_ = std::move(consumer);
}

void InMemoryAdmissionQueue::set_capacity(std::size_t capacity)
{
    std::lock_guard<std::mutex> lock(mu_);
    capacity_ = capacity;
}

void InMemoryAdmissionQueue::clear()
{
    std::lock_guard<std::mutex> lock(mu_);
    items_.clear();
}

// ---------------------------------------------------------------- MonitorSession

MonitorSession::MonitorSession(SessionConfig config, IClock &clock, IDirectoryProbe &probe,
                               IAdmissionQueue &queue, ISeenSet &seen, ILedgerSink *ledger,
                               IAdmissionJournal *journal)
    : config_(std::move(config)),
      clock_(clock),
      probe_(probe),
      queue_(queue),
      seen_(seen),
      ledger_(ledger),
      journal_(journal)
{
}

bool MonitorSession::start(std::string *err)
{
    const auto fail = [&](const char *code, const std::string &detail) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            state_ = SessionState::kFailed;
        }
        emit(SessionEventKind::kStartFailed, code, detail);
        if (err != nullptr)
            *err = code;
        return false;
    };

    if (config_.directory.empty()) {
        return fail("directory_unreadable", "监控目录为空");
    }
    std::string probe_err;
    if (!probe_.exists(config_.directory, &probe_err)) {
        return fail("directory_unreadable", probe_err.empty() ? "目录不存在或不可访问" : probe_err);
    }
    if (journal_ != nullptr) {
        const JournalStatus st = journal_->open();
        if (st != JournalStatus::kOk) {
            // **不得**降级成"能跑但会丢"（F-41 ②）。用户看到"监控中"而实际会丢，
            // 比直接失败危险得多：失败会被修，静默丢失不会。
            return fail("journal_unavailable",
                        std::string("待处理清单不可用（") + to_string(st) + "）："
                                + (st == JournalStatus::kUnavailable ? "只读介质或无权限"
                                                                     : "清单文件损坏"));
        }
    }

    session_start_unix_ns_ = clock_.wallclock_unix_ms() * 1000000LL;
    {
        std::lock_guard<std::mutex> lock(mu_);
        // 时间窗对**所有**策略都算。`kOnlyNew` 用全域，`kBackfill` 用窗口。
        // v2.0 只在 `kOnlyNew` 分支里用 cursor、`kBackfill` 完全没过滤 →
        // SC-01 断言 ①（入队 151 而不是 200）必红。
        if (config_.start_policy == SessionStartPolicy::kBackfill) {
            window_start_unix_ns_ = session_start_unix_ns_ - config_.backfill_window_ms * 1000000LL;
            // **窗口是下界，不是区间**（2026-10-31 修正，DEV-027）。
            //
            // P5 §3.1 的措辞是"处理 mtime 落在 [start-window, start] 的文件"，
            // 于是这里曾把上界钉在 `session_start`。但 M1 是**常驻循环**：钉死
            // 上界意味着"启动那一刻之后出现的文件永远落在窗口外"，被
            // `skipped_in_window` 静默跳过——一个用 `kBackfill` 启动的会话
            // 从此再也不处理新文件。
            //
            // 这不是理论问题：`PipelineHost::resume()` 用 `kBackfill` 把"暂停
            // 期间出现的文件"捡回来，恢复之后投的新文件就全被吞掉了
            // （`p9.pipeline_host` 的失败路径用例第一次把它抓出来）。
            //
            // 上界保留为 `max` 而不是删掉字段：`SessionEvent` 仍要报出"回补范围"
            // 给界面显示，而"上界 = 现在"是那件事的事实，不是过滤条件。
            window_end_unix_ns_ = std::numeric_limits<std::int64_t>::max();
        } else {
            window_start_unix_ns_ = std::numeric_limits<std::int64_t>::min();
            window_end_unix_ns_ = std::numeric_limits<std::int64_t>::max();
        }
        state_ = SessionState::kStarting;
    }
    return true;
}

void MonitorSession::request_stop()
{
    stop_.store(true, std::memory_order_release);
    cv_.notify_all();
}

void MonitorSession::reset_stop()
{
    stop_.store(false, std::memory_order_release);
}

void MonitorSession::set_event_sink(SessionEventSink sink)
{
    std::lock_guard<std::mutex> lock(mu_);
    sink_ = std::move(sink);
}

void MonitorSession::set_skip_journal_for_mutation(bool skip)
{
    skip_journal_for_mutation_ = skip;
}

SessionState MonitorSession::state() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return state_;
}

SessionCounters MonitorSession::counters() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return counters_;
}

std::int64_t MonitorSession::window_start_unix_ns() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return window_start_unix_ns_;
}

std::int64_t MonitorSession::window_end_unix_ns() const
{
    std::lock_guard<std::mutex> lock(mu_);
    // 与 `emit()` 同口径：`kBackfill` 的过滤上界是 `max`（下界语义），
    // 但对外的"回补范围"上界是会话启动时刻。
    return window_end_unix_ns_ == std::numeric_limits<std::int64_t>::max() ? session_start_unix_ns_
                                                                           : window_end_unix_ns_;
}

std::uint32_t MonitorSession::deferred_attempts(const DiscoveryKey &key) const
{
    const auto it = deferred_attempts_.find(key.str());
    return it == deferred_attempts_.end() ? 0 : it->second;
}

void MonitorSession::emit(SessionEventKind kind, const std::string &code,
                          const std::string &detail_zh, const std::string &path,
                          std::uint32_t attempts)
{
    SessionEventSink sink;
    SessionEvent event;
    {
        std::lock_guard<std::mutex> lock(mu_);
        sink = sink_;
        event.kind = kind;
        event.state = state_;
        event.code = code;
        event.detail_zh = detail_zh;
        event.path = path;
        event.attempts = attempts;
        event.window_start_unix_ns = window_start_unix_ns_;
        // 过滤用的上界对 `kBackfill` 已放开成 `max`（见 `start()` 的注释），
        // 但**报告给界面**的"回补范围"仍以会话启动时刻为界：那是事实，
        // 不是过滤条件。两者混用会让 UI 显示一个 292 亿年的日期。
        event.window_end_unix_ns = window_end_unix_ns_ == std::numeric_limits<std::int64_t>::max()
                ? session_start_unix_ns_
                : window_end_unix_ns_;
        event.policy = config_.start_policy;
        event.counters = counters_;
    }
    // 锁外调用：订阅者可能回头调 `counters()`（UI 就是这么写的），
    // 在锁内调它就是自死锁。
    if (sink)
        sink(event);
}

bool MonitorSession::in_window(std::int64_t mtime_unix_ns) const
{
    // 读窗口不加锁：只在 `start()` 里写一次，之后 `run()` 同线程读。
    return mtime_unix_ns >= window_start_unix_ns_ && mtime_unix_ns <= window_end_unix_ns_;
}

bool MonitorSession::enumerate(std::vector<FsEntry> *out, std::string *err)
{
    out->clear();
    if (config_.directory.empty()) {
        if (err != nullptr)
            *err = "监控目录为空";
        return false;
    }
    std::string list_err;
    const std::vector<std::string> names = probe_.list(config_.directory, &list_err);
    if (!list_err.empty()) {
        if (err != nullptr)
            *err = list_err;
        return false;
    }
    for (const std::string &name : names) {
        // 后缀过滤。旧系统硬编码 `*.dxd`；这里按配置，空 = 全收
        // （`R-07` 的损坏文件必须能被枚举到，否则"拒绝它"的断言永远不触发）。
        if (!config_.patterns.empty()) {
            bool hit = false;
            for (const std::string &suffix : config_.patterns) {
                if (name.size() >= suffix.size()
                    && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0) {
                    hit = true;
                    break;
                }
            }
            if (!hit)
                continue;
        }
        // 条目可能是**完整路径**（`NativeDirectoryProbe` 就是这么给的：
        // `directory_iterator::path()` 自带目录前缀），也可能是**裸文件名**
        // （`tests/p5/fake_fs.h` 等早期假实现）。两者都要接：
        // 按"条目里有没有分隔符"判，不猜。
        //
        // 为什么不能只支持一种：2026-10-31 之前 M1 只按"裸名字"拼，而真实
        // probe 给的是完整路径 → 拼成 `dir/dir/name` → `stat` 失败 → **一个
        // 文件都发现不了**。所有 M1 单测都用假 probe（返回裸名字），所以这条
        // 一直绿着；`p9.pipeline_host` 是第一次用真 probe 跑 M1，立刻就红了。
        const bool has_separator =
                name.find('/') != std::string::npos || name.find('\\') != std::string::npos;
        const std::string full = has_separator
                ? name
                : config_.directory + (config_.directory.back() == '/' ? "" : "/") + name;
        FileStat st;
        std::string stat_err;
        if (!probe_.stat_file(full, &st, &stat_err))
            continue; // 枚举与 stat 之间被删：跳过
        if (!st.exists)
            continue;
        out->push_back(FsEntry{ full, st.size, st.mtime_unix_ns, st.creation_unix_ns });
    }
    // 按 mtime 升序。**只为可复现**（同一目录两次扫描的候选顺序相同），
    // 不参与任何判定——旧系统正是让"排序位置"参与了判定（`i == last` 豁免）。
    std::sort(out->begin(), out->end(), [](const FsEntry &a, const FsEntry &b) {
        if (a.mtime_unix_ns != b.mtime_unix_ns)
            return a.mtime_unix_ns < b.mtime_unix_ns;
        return a.path < b.path;
    });
    return true;
}

void MonitorSession::resume_pending()
{
    if (journal_ == nullptr)
        return;
    const JournalLoadResult loaded = journal_->load();
    if (loaded.status != JournalStatus::kOk)
        return;

    std::uint64_t resumed = 0;
    for (const DiscoveryKey &key : loaded.entries) {
        // ★ 顺序关键：先 `mark_pending_admission`，再放进重试表。
        //   这样 `mark_baseline()` 的 `stage_of(key) != kDiscovered` 会跳过它，
        //   否则上次没入队成功的文件会被登记成"启动前就存在"而永久跳过（R1）。
        seen_.mark_pending_admission(key);
        retry_[key.str()] = FileCandidate::from_key(key);
        ++resumed;
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        counters_.resumed = resumed;
    }
    if (resumed > 0) {
        emit(SessionEventKind::kResumed, {},
             "从待处理清单恢复 " + std::to_string(resumed) + " 个文件");
    }
}

void MonitorSession::mark_baseline()
{
    std::vector<FsEntry> entries;
    std::string err;
    if (!enumerate(&entries, &err)) {
        emit(SessionEventKind::kError, "enumerate_failed", err);
        return;
    }
    for (const FsEntry &e : entries) {
        const DiscoveryKey key = make_discovery_key(
                config_.stable_source_id, canonicalize_path(e.path), e.size, e.mtime_unix_ns);
        // 已在重试表里（journal 恢复的）不得被基线覆盖。
        if (seen_.stage_of(key) != AdmissionStage::kDiscovered)
            continue;
        // 台账里已完成的文件也不进基线：它既不是"待处理的新文件"，也不是
        // "故意跳过的历史文件"，而是**已经处理过**。把它算进 `kBaseline` 会让
        // SC-12 的"`kBaseline` 计数 == 0"永远达不到（重启后磁盘上确实还有
        // 那些文件），也会让 UI 的"本次跳过 N 个历史文件"多报。
        if (ledger_ != nullptr) {
            ArchiveRecord rec;
            if (ledger_->find(key, &rec) && rec.ledger_state == LedgerState::kCommitted) {
                seen_.mark_processed(key);
                continue;
            }
        }
        seen_.mark_baseline(key);
        {
            std::lock_guard<std::mutex> lock(mu_);
            ++counters_.baseline;
        }
        // 逐文件一条 `baseline_skipped`：**跳过是策略行为，必须可查**。
        // 事故现场 205 轮扫描、205 次跳过、日志 0 条——"被跳过"与"没看见"同形。
        // 事件带 path（界面/日志两处都按原样给出；日志侧再做 basename 脱敏）。
        emit(SessionEventKind::kSkipped, "baseline_skipped",
             "启动前已存在的文件（策略 only_new，本会话不处理）；如需处理请在设置里改为回补",
             e.path);
    }
}

MonitorSession::EntryOutcome MonitorSession::process_entry(const std::string &path,
                                                           std::uint64_t size,
                                                           std::int64_t mtime_unix_ns,
                                                           std::int64_t creation_unix_ns,
                                                           ScanReport *report)
{
    const DiscoveryKey key = make_discovery_key(config_.stable_source_id, canonicalize_path(path),
                                                size, mtime_unix_ns);
    const std::string ks = key.str();

    // ---- 1 时间窗（kBackfill 的唯一边界；kOnlyNew 是全域，永不过滤）----
    if (!in_window(mtime_unix_ns)) {
        ++report->skipped_in_window;
        return EntryOutcome::kSkippedWindow;
    }

    // ---- 2 重试表成员：本会话内已登记，由 `retry_pending()` 统一补推 ----
    //
    // 不在这里再入队一次：那样同一个文件会在同一轮里被 push 两次，
    // 而"队列里有两份同键候选"正是"重复处理"的起点。
    if (retry_.find(ks) != retry_.end()) {
        ++report->deferred;
        return EntryOutcome::kDeferred;
    }

    // ---- 3 seen 七态 ----
    const AdmissionStage stage = seen_.stage_of(key);
    if (stage == AdmissionStage::kRejected) {
        // `kRejected` **可重试**（§10.1.1）。v2.2 只放行 `kDiscovered`，
        // 于是 M2 的第一次 `WaitingForStability` 就把文件永久钉死。
        const std::uint32_t attempts = seen_.admission_attempts(key);
        if (attempts >= config_.max_admission_retries) {
            emit(SessionEventKind::kError, "admission_starved",
                 "准入重试 " + std::to_string(attempts) + " 次仍失败，已放弃", path, attempts);
            seen_.mark_abandoned(key);
            if (journal_ != nullptr)
                journal_->remove(key);
            ++report->abandoned;
            {
                std::lock_guard<std::mutex> lock(mu_);
                ++counters_.abandoned;
            }
            return EntryOutcome::kAbandoned;
        }
    } else if (stage != AdmissionStage::kDiscovered) {
        ++report->skipped_seen;
        return EntryOutcome::kSkippedSeen;
    }

    // ---- 4 台账幂等（跨进程）----
    //
    // **`kRejected` 也要过这一关**（§10.1.1 硬规则 3）：一个被拒的文件可能在
    // 重试间隙被别人处理完了，不过台账就会重复解析。
    if (ledger_ != nullptr) {
        ArchiveRecord rec;
        if (ledger_->find(key, &rec) && rec.ledger_state == LedgerState::kCommitted) {
            seen_.mark_processed(key);
            ++report->skipped_processed;
            {
                std::lock_guard<std::mutex> lock(mu_);
                ++counters_.skipped_processed;
            }
            return EntryOutcome::kSkippedProcessed;
        }
    }

    // ---- 5 三步入队：pending → journal → try_push → enqueued ----
    seen_.mark_pending_admission(key);
    if (!skip_journal_for_mutation_ && journal_ != nullptr) {
        journal_->append(key); // 先落盘：`kill -9` 发生在 try_push 之前也不丢
    }
    FileCandidate cand;
    cand.path = path;
    cand.size = size;
    cand.mtime_unix_ns = mtime_unix_ns;
    cand.creation_unix_ns = creation_unix_ns;
    cand.key = key;

    if (queue_.try_push(cand)) {
        // 只有**还停在** `kPendingAdmission` 才升为 `kEnqueued`。
        //
        // 异步模式下 M2 还没跑，此时阶段必然是 pending，所以这条判断不改变
        // 生产行为；但它挡住了一类真实缺陷：同步消费者（或将来某个在
        // `try_push` 内部就判决的实现）已经写回了 M2 的结论，这里再无条件写
        // `kEnqueued` 就把"被拒"改写成"已入队"——于是下一轮不再重试，
        // 文件被永久钉死（AUDIT-B1 的另一种入口）。
        if (seen_.stage_of(cand.key) == AdmissionStage::kPendingAdmission) {
            seen_.mark_enqueued(cand.key);
        }
        if (journal_ != nullptr)
            journal_->remove(cand.key);
        deferred_attempts_.erase(ks);
        ++report->pushed;
        {
            std::lock_guard<std::mutex> lock(mu_);
            ++counters_.pushed;
            // `admitted` 按 L1 键去重：同一个文件的多轮重推只算一个。
            if (admitted_keys_.insert(ks).second)
                ++counters_.admitted;
        }
        return EntryOutcome::kEnqueued;
    }

    // 队列满：进重试表。**状态保持 `kPendingAdmission`**（F-40 的判据：
    // 它既不在队列里，也必须在待处理集里，journal 有记录），
    // 尝试次数记在 `deferred_attempts_`（理由见头文件里的字段注释）。
    const std::uint32_t deferred = ++deferred_attempts_[ks];
    retry_[ks] = cand;
    ++report->deferred;
    {
        std::lock_guard<std::mutex> lock(mu_);
        ++counters_.paused_events;
        state_ = SessionState::kPaused;
    }
    emit(SessionEventKind::kPaused, "queue_full",
         "准入队列已满（" + std::to_string(queue_.depth()) + "/" + std::to_string(queue_.capacity())
                 + "），第 " + std::to_string(deferred) + " 次重试",
         path);
    return EntryOutcome::kDeferred;
}

void MonitorSession::retry_pending(ScanReport *report)
{
    if (retry_.empty())
        return;
    // 快照：`try_push` 可能触发同步消费者，而消费者会回写 seen（不改 retry_，
    // 但把"遍历中修改容器"的口子留着迟早出事）。
    std::vector<std::pair<std::string, FileCandidate>> snapshot;
    snapshot.reserve(retry_.size());
    for (const auto &kv : retry_)
        snapshot.emplace_back(kv.first, kv.second);

    for (const auto &kv : snapshot) {
        const std::string &ks = kv.first;
        const FileCandidate &cand = kv.second;
        if (queue_.try_push(cand)) {
            if (seen_.stage_of(cand.key) == AdmissionStage::kPendingAdmission) {
                seen_.mark_enqueued(cand.key);
            }
            if (journal_ != nullptr)
                journal_->remove(cand.key);
            retry_.erase(ks);
            deferred_attempts_.erase(ks);
            ++report->pushed;
            std::lock_guard<std::mutex> lock(mu_);
            ++counters_.pushed;
            if (admitted_keys_.insert(ks).second)
                ++counters_.admitted;
            if (retry_.empty())
                state_ = SessionState::kRunning;
            continue;
        }
        const std::uint32_t attempts = ++deferred_attempts_[ks];
        if (attempts >= config_.max_admission_retries) {
            emit(SessionEventKind::kError, "admission_starved",
                 "入队重试 " + std::to_string(attempts) + " 次仍失败，已放弃", cand.path, attempts);
            seen_.mark_abandoned(cand.key);
            if (journal_ != nullptr)
                journal_->remove(cand.key);
            retry_.erase(ks);
            // **不清 `deferred_attempts_`**：它是"试了几次才放弃"的唯一证据，
            // 清掉之后诊断与 F-41 的"重试有上界"断言都失去对象。
            ++report->abandoned;
            std::lock_guard<std::mutex> lock(mu_);
            ++counters_.abandoned;
        }
    }
}

bool MonitorSession::wait_next_tick()
{
    std::unique_lock<std::mutex> lock(mu_);
    if (config_.max_rounds > 0) {
        // 测试模式：`ManualClock` 不会自己前进，按真实时间等下去就是死锁
        // （而且 CI 上 2 s 的用例会被标 skip，那比没有用例更糟）。
        // 只做一次零超时等待，让 `request_stop()` 有机会插进来。
        cv_.wait_for(lock, std::chrono::milliseconds(0), [this] { return stop_.load(); });
        return !stop_.load();
    }
    while (!stop_.load()) {
        const std::int64_t remaining = next_tick_monotonic_ms_ - clock_.monotonic_ms();
        if (remaining <= 0)
            return true;
        cv_.wait_for(lock, std::chrono::milliseconds(std::min<std::int64_t>(remaining, 200)),
                     [this] { return stop_.load(); });
    }
    return false;
}

void MonitorSession::backoff(std::uint32_t attempt)
{
    if (config_.max_rounds > 0)
        return; // 测试模式不等真实时间（同上）
    std::int64_t delay = 1000;
    for (std::uint32_t i = 0; i < attempt && delay < config_.retry_backoff_max_ms; ++i) {
        delay *= 2;
    }
    delay = std::min(delay, config_.retry_backoff_max_ms);
    std::unique_lock<std::mutex> lock(mu_);
    cv_.wait_for(lock, std::chrono::milliseconds(delay), [this] { return stop_.load(); });
}

SessionCounters MonitorSession::run(const StopToken &stop)
{
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (state_ != SessionState::kStarting) {
            // `start()` 没跑或已失败。**不静默跑**：返回零计数并报出来，
            // 否则调用方会以为"监控了但没文件"。
            state_ = SessionState::kFailed;
        } else {
            state_ = SessionState::kRunning;
        }
    }
    if (state() == SessionState::kFailed) {
        emit(SessionEventKind::kError, "not_started", "会话未通过 start() 预检");
        return counters();
    }

    // ★ R1 修复：先消费上次会话遗留的待入队清单，再登记基线。
    //
    // 变异实验的结论（`tools/tests/mutate_scenario_s6.py`）：**把这两行交换，
    // 用例一条都不红**。原因是 `resume_pending()` 里的 `mark_pending_admission`
    // 是无条件赋值，会把 `mark_baseline()` 刚写下的 `kBaseline` 覆盖掉。
    // 也就是说真正起保护作用的是 `mark_baseline()` 里那条
    // "`stage_of(key) != kDiscovered` 就跳过"的守卫，**不是**调用顺序。
    // 去掉那条守卫 → SC-12 ④（`kBaseline == 0`）立刻变红。
    // 顺序仍然保持"resume 在前"，因为它让"基线登记看到的 stage 已经是待处理"
    // 这件事成为局部可读的事实；但不要以为顺序本身是判据。
    resume_pending();
    if (config_.start_policy == SessionStartPolicy::kOnlyNew)
        mark_baseline();

    // 启动事件必须带上"登记了几个基线"：用户看到"监控中"却不知道目录里既有
    // 文件被排除了，是 2026-11-06 事故的直接成因（那条日志只说策略与目录）。
    const std::uint64_t baseline = counters().baseline;
    std::string started_msg = std::string("监控启动：策略 ") + to_string(config_.start_policy)
            + "，目录 " + config_.directory;
    if (baseline > 0) {
        started_msg += "；登记基线 " + std::to_string(baseline)
                + " 个（启动前已存在，本会话不处理；需要处理请在设置里改为回补）";
    }
    emit(SessionEventKind::kStarted, {}, started_msg);

    {
        std::lock_guard<std::mutex> lock(mu_);
        next_tick_monotonic_ms_ = clock_.monotonic_ms();
    }

    std::uint32_t consecutive_errors = 0;
    while (!stop_.load() && !stop.stop_requested()) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (config_.max_rounds > 0 && counters_.rounds >= config_.max_rounds)
                break;
            ++counters_.rounds;
        }

        ScanReport report;
        std::vector<FsEntry> entries;
        std::string err;
        if (!enumerate(&entries, &err)) {
            // 目录不可达/权限拒绝：**记事件 + 退避重试，不退出循环**
            // （F-01：网络共享短暂不可达后恢复，窗口内的文件不得丢）。
            {
                std::lock_guard<std::mutex> lock(mu_);
                degraded_ = true;
            }
            emit(SessionEventKind::kDegraded, "directory_unreadable", err);
            backoff(consecutive_errors);
            ++consecutive_errors;
            continue;
        }
        if (degraded_) {
            {
                std::lock_guard<std::mutex> lock(mu_);
                degraded_ = false;
            }
            emit(SessionEventKind::kRecovered, "directory_recovered", "监控目录已恢复");
        }
        consecutive_errors = 0;

        for (const FsEntry &e : entries) {
            // `kManual` 的语义是"只由 scan_once() 触发"。v2.2 的写法是
            // "扫了再 break"，那等于手动模式永远产出 0 个候选。
            if (config_.start_policy == SessionStartPolicy::kManual)
                break;
            ++report.enumerated;
            {
                std::lock_guard<std::mutex> lock(mu_);
                ++counters_.enumerated;
            }
            process_entry(e.path, e.size, e.mtime_unix_ns, e.creation_unix_ns, &report);
        }
        retry_pending(&report);
        {
            std::lock_guard<std::mutex> lock(mu_);
            counters_.skipped_in_window += report.skipped_in_window;
            counters_.skipped_seen += report.skipped_seen;
            if (retry_.empty())
                state_ = SessionState::kRunning;
        }

        // 进度心跳（SC-01 ⑥）：每轮一条，速率上界由 `scan_period_ms` 决定。
        // 只有出错才发事件的设计在监控上不可用——"一切正常"和"线程死了"在事件流里
        // 长得一样。这条事件也是"`progress` 速率 > 0 且 <= 声明上限"的唯一可测来源。
        //
        // `emit()` 内部要取 `mu_`，所以**必须**先把轮次读出来再调它：
        // `std::mutex` 不可重入，持锁调 emit 就是自锁死。
        std::uint64_t round_no = 0;
        {
            std::lock_guard<std::mutex> lock(mu_);
            round_no = counters_.rounds;
        }
        emit(SessionEventKind::kScanned, {}, "第 " + std::to_string(round_no) + " 轮扫描完成");

        if (stop_.load() || stop.stop_requested())
            break;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (config_.max_rounds > 0 && counters_.rounds >= config_.max_rounds)
                break;
            next_tick_monotonic_ms_ += config_.scan_period_ms;
        }
        if (!wait_next_tick())
            break;
    }

    // 停止 ≠ 取消：已入队的候选不受影响；停在 `kPendingAdmission` 的键
    // **留在 journal 里**供下次启动 `resume_pending()`。
    if (journal_ != nullptr)
        journal_->flush();
    std::uint64_t pending = 0;
    if (journal_ != nullptr) {
        // 只能从 journal 重读才知道"落盘了几条"——它是唯一权威。
        pending = journal_->load().entries.size();
    } else {
        pending = retry_.size();
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        state_ = SessionState::kStopped;
        counters_.pending_admission = pending;
    }
    emit(SessionEventKind::kStopped, {}, "监控停止");
    return counters();
}

ScanReport MonitorSession::scan_once()
{
    ScanReport report;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (config_.start_policy != SessionStartPolicy::kManual) {
            report.ok = false;
            report.error_code = "not_manual";
            return report;
        }
    }
    std::vector<FsEntry> entries;
    std::string err;
    if (!enumerate(&entries, &err)) {
        report.ok = false;
        report.error_code = "directory_unreadable";
        emit(SessionEventKind::kError, "directory_unreadable", err);
        return report;
    }
    for (const FsEntry &e : entries) {
        ++report.enumerated;
        {
            std::lock_guard<std::mutex> lock(mu_);
            ++counters_.enumerated;
        }
        process_entry(e.path, e.size, e.mtime_unix_ns, e.creation_unix_ns, &report);
    }
    retry_pending(&report);
    report.ok = true;
    {
        std::lock_guard<std::mutex> lock(mu_);
        counters_.skipped_in_window += report.skipped_in_window;
        counters_.skipped_seen += report.skipped_seen;
    }
    // UI 必须能显示"扫到 N、入队 M"。
    emit(SessionEventKind::kScanned, {}, "手动扫描完成");
    return report;
}

} // namespace application
} // namespace dva
