// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 监控会话（P5-S6-01，对应 P5 详细设计 §10.1 / §10.1.1 / §3.1 / ADR-P5-J / ADR-P5-O / ADR-P5-P）
//
// ## 这个模块存在的唯一理由
//
// 旧系统**有两个窗体各自扫描同一目录**（`FormSourceData` 与 `FormRTA`），
// 而且"启动即回补"是隐含副作用：`FormSourceData.cs:455` 写 `-28` 天、
// `FormRTA.cs:1984` 写 `-90` 天作为 createTime 下限。用户点一次启动，
// 程序就开始处理几十天前的历史文件，界面上没有任何"将回补 N 个文件"的提示。
//
// 新系统把它拆成两件事：
//   * **唯一发现者**（本类）——目录只被扫描一次，不重复；
//   * **显式策略**——`kOnlyNew`（默认）/ `kBackfill(window)`（显式动作）/ `kManual`。
//
// ## "新文件"的定义不是"mtime 晚于启动时刻"
//
// 这是 ADR-P5-O 的核心。复制进目录的文件**常保留旧 mtime**（`cp -p`、
// 解压、从网络共享拷），按时间比较会**静默漏掉**它们——而"漏掉"与"还没到"
// 在界面上长得一模一样。所以判据是 `seen` 里有没有出现过（按 L1 `DiscoveryKey`），
// `mtime` 只承担**一个**职责：`kBackfill` 的时间窗过滤。
//
// ## 入队顺序必须是 pending → enqueued
//
// v2.1 的写法是 `mark_seen()` 之后 `try_push()`。队列满 + 同一轮到达停止信号时，
// 这个文件**既不在队列也不在待处理集**，重启后 `mark_baseline` 还会把它登记成
// "启动前已存在"——于是永久跳过。这是 R1 的唯一真实丢失窗口（SC-12 的靶子）。
//
// 本实现的三步不可调换：
//   ① `seen.mark_pending_admission(key)`
//   ② `journal.append(key)`          ← 先落盘，崩溃也不丢
//   ③ `try_push()` → 成功才 `seen.mark_enqueued(key)` + `journal.remove(key)`
//
// ## 停止 ≠ 取消
//
// 会话停止后不再产生**新的**候选，但已入队的候选不受影响（§7.2）；
// 停在 `kPendingAdmission` 的键**留在 journal 里**，下次启动 `resume_pending()`
// 先消费它们，再登记基线——顺序颠倒会让"上次没入队成功的文件"被当成
// "启动前就存在"而永久跳过。

#pragma once

#include "dva/application/FileAdmission.h"
#include "dva/application/Identity.h"
#include "dva/application/Journal.h"
#include "dva/application/Types.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DirectoryProbe.h"
#include "dva/application/ports/LedgerSink.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace dva {
namespace application {

/// 启动策略三态（ADR-P5-J）。默认 `kOnlyNew`。
///
/// **为什么默认不是 `kBackfill`**：隐式回补会让首次启动变成"处理几千个历史文件"
/// （旧系统的真实行为，用户以为程序卡死）。回补必须是显式动作，且窗口由用户指定。
enum class SessionStartPolicy {
    kOnlyNew = 0, // 只处理会话启动后**新出现**的文件（按 seen，不按 mtime）
    kBackfill = 1, // 显式回补：处理 mtime 落在 [start-window, start] 的文件
    kManual = 2, // 只由 scan_once() 触发；主循环不产出候选
};

const char *to_string(SessionStartPolicy policy) noexcept;

/// 会话状态。与 `AdmissionStage` **不是**一回事：那个是"单个文件在哪一步"，
/// 这个是"扫描器自己在干什么"。
enum class SessionState {
    kIdle = 0,
    kStarting = 1,
    kRunning = 2,
    kPaused = 3, // 队列满导致暂停扫描（背压），不是错误
    kStopped = 4,
    kFailed = 5,
};

const char *to_string(SessionState state) noexcept;

/// 会话配置（§3.1 的 `SessionConfig`）。
struct SessionConfig
{
    std::string directory;
    /// 稳定来源标识（`DiscoveryKey::stable_source_id`）。**不含用户名等敏感段**。
    std::string stable_source_id = "monitor";
    /// 文件名过滤（后缀匹配，空 = 全部）。旧系统按 `*.dxd` 硬编码。
    std::vector<std::string> patterns;
    /// 递归子目录。**必须与 `mark_baseline` 的枚举参数完全一致**，否则
    /// "基线覆盖范围"与"扫描范围"不同，启动前已存在的文件会被当成新文件处理。
    bool recursive = false;
    std::int64_t scan_period_ms = 2000;
    SessionStartPolicy start_policy = SessionStartPolicy::kOnlyNew;
    /// `kBackfill` 的窗口宽度。默认 90 天——与旧系统 `FormRTA.cs:1984` 的
    /// `-90` 天对齐，但现在是**显式参数**而不是写死的隐含行为。
    std::int64_t backfill_window_ms = 90LL * 24 * 3600 * 1000;
    std::uint32_t max_admission_retries = 8;
    /// 枚举失败后的退避上限（1s, 2s, 4s … 封顶）。
    std::int64_t retry_backoff_max_ms = 30000;
    /// 主循环最多跑几轮。**0 = 不限**（生产）。
    ///
    /// 测试用它把"跑到收敛"变成确定性的：`sleep` 等一个周期既慢又不稳
    /// （CI 上 2 s 的用例没人愿意跑，于是被标 skip——那比没有用例更糟）。
    std::uint32_t max_rounds = 0;
};

/// 会话计数（§10.1 的 `SessionStopped` 字段）。**全部显式初始化**：
/// v2.2 的计数器只在 `SessionStopped` 里用到却从未赋值，报出来永远是 0。
struct SessionCounters
{
    std::uint64_t rounds = 0;
    std::uint64_t enumerated = 0; // 累计枚举到的条目数（含重复）
    std::uint64_t pushed = 0; // 成功入队的**次数**（含同一文件的多轮重入）
    /// 进入流水线的**文件数**（按 `DiscoveryKey` 去重）。与 `pushed` 是两个口径：
    /// 首次观察必然被稳定性门拒绝 → 同一个文件会 push 两次（F-51 写死了这件事）。
    /// 界面上的"发现 N 个文件"必须用这个，用 `pushed` 就是 1 个文件显示成 2。
    std::uint64_t admitted = 0;
    /// 本次启动登记为基线的文件数（`kOnlyNew` + 启动前已存在）。
    /// 旧实现只累加 `skipped_seen`，且没有事件、没有界面——"被跳过"与
    /// "根本没扫到"在现场无法区分（2026-11-06 事故）。
    std::uint64_t baseline = 0;
    std::uint64_t skipped_in_window = 0; // 落在 kBackfill 时间窗之外
    std::uint64_t skipped_seen = 0; // 已在 seen 里且不需要重试
    std::uint64_t skipped_processed = 0; // 台账幂等命中
    std::uint64_t abandoned = 0; // 重试超限后显式放弃
    std::uint64_t paused_events = 0; // 因队列满而暂停的次数
    std::uint64_t pending_admission = 0; // 停止时仍留在 journal 里的条数
    std::uint64_t resumed = 0; // 本次启动从 journal 恢复的条数
    std::int64_t paused_ms = 0; // 背压总时长
};

enum class SessionEventKind {
    kStarted = 0,
    kStartFailed = 1,
    kResumed = 2,
    kPaused = 3,
    kScanned = 4,
    kStopped = 5,
    kError = 6,
    kDegraded = 7, // 目录不可达（F-01）
    kRecovered = 8, // 目录恢复
    /// 文件被**策略**跳过（不是故障，也不是"还没轮到"）：目前只有
    /// `baseline_skipped`（`kOnlyNew` + 启动前已存在）。逐文件一条，带 path；
    /// 日志侧映射到 debug 级（大目录一次几千条，info 会淹掉日志），
    /// 而**总数**进 `kStarted` / 会话计数的 kv，默认级别也看得见。
    kSkipped = 9,
};

const char *to_string(SessionEventKind kind) noexcept;

struct SessionEvent
{
    SessionEventKind kind = SessionEventKind::kStarted;
    SessionState state = SessionState::kIdle;
    /// 稳定码（不是自由文本）：`journal_unavailable` / `admission_starved` /
    /// `directory_unreadable` / `enumerate_failed` …
    std::string code;
    std::string detail_zh;
    std::string path;
    std::uint32_t attempts = 0;
    std::int64_t window_start_unix_ns = 0;
    std::int64_t window_end_unix_ns = 0;
    SessionStartPolicy policy = SessionStartPolicy::kOnlyNew;
    SessionCounters counters;
};

/// 事件出口。**不用端口**：它只有一个方法、无状态、无失败语义，
/// 为它新增端口会让冻结的 10 个端口清单变成 11 个（ADR-0018 v2）。
using SessionEventSink = std::function<void(const SessionEvent &)>;

/// `scan_once()` 的回报（UI 必须能显示"扫到 N、入队 M"）。
struct ScanReport
{
    bool ok = false;
    std::string error_code; // 非空 = 这次扫描没做（例如策略不是 kManual）
    std::uint64_t enumerated = 0;
    std::uint64_t pushed = 0;
    std::uint64_t skipped_in_window = 0;
    std::uint64_t skipped_seen = 0;
    std::uint64_t skipped_processed = 0;
    std::uint64_t deferred = 0; // 队列满，进了重试表
    std::uint64_t abandoned = 0;
};

/// 准入队列端口（M1 的输出端）。
///
/// 为什么是端口而不是直接用 `Scheduler`：M1 只关心"能不能塞进去"与"现在多深"，
/// 而 `Scheduler` 有三个类、两道具、反饥饿——把那些拖进 M1 会让"队列满"
/// 这个判据变成"三个类里有几个满"。测试要压容量时也不必构造整个调度器。
struct IAdmissionQueue
{
    virtual ~IAdmissionQueue() = default;

    /// 非阻塞入队。**返回 false 表示"现在满了"**，不是错误。
    virtual bool try_push(const FileCandidate &cand) = 0;
    virtual std::size_t depth() const = 0;
    virtual std::size_t capacity() const = 0;
};

/// 有界内存队列。生产装配时由 `Scheduler` 适配，测试直接用它压容量。
///
/// `consumer` 可选：给了就在 `try_push` 内部**同步**调用（模拟"M2 就在队列另一头
/// 立刻判决"）。没有它时只入队，由调用方 `pop()` 消费。
class InMemoryAdmissionQueue final : public IAdmissionQueue
{
public:
    using Consumer = std::function<void(const FileCandidate &)>;

    explicit InMemoryAdmissionQueue(std::size_t capacity = 256);

    bool try_push(const FileCandidate &cand) override;
    std::size_t depth() const override;
    std::size_t capacity() const override;

    /// 取出一个候选。空队列返回 false。
    bool pop(FileCandidate *out);
    /// 队列满导致的拒绝次数（诊断用：它是"背压发生过"的唯一证据）。
    std::uint64_t rejected_full() const;
    void set_consumer(Consumer consumer);
    void set_capacity(std::size_t capacity);
    void clear();

private:
    mutable std::mutex mu_;
    std::vector<FileCandidate> items_;
    std::size_t capacity_ = 256;
    std::uint64_t rejected_full_ = 0;
    Consumer consumer_;
};

/// 监控会话（M1）。
///
/// 线程模型：`run()` 在调用方线程里同步跑完（不自己开线程）。这样"谁停它"
/// 只有一个答案——调用方持 `StopSource` 并调 `request_stop()`。
/// 内部用条件变量等下一轮，**不用 `Sleep` 轮询**：停止请求可立即唤醒
/// （旧系统 `Thread.Sleep(1)` + `while(true)`，见附录 B 表 B-6）。
class MonitorSession
{
public:
    /// `journal` / `ledger` 可空：
    ///   * `journal` 为空 → `kPendingAdmission` 不落盘，**丢失窗口重新打开**
    ///     （仅用于"我只想扫一遍"的单元测试；生产装配必须给）；
    ///   * `ledger` 为空 → 没有跨进程幂等（`kProcessed` 不会命中）。
    MonitorSession(SessionConfig config, IClock &clock, IDirectoryProbe &probe,
                   IAdmissionQueue &queue, ISeenSet &seen, ILedgerSink *ledger,
                   IAdmissionJournal *journal);

    /// 预检：目录可读 + journal 可写。**失败即不进入循环**（§10.1 前置）。
    ///
    /// 返回 false 时 `err` 带稳定码：
    ///   * `directory_unreadable` —— 目录不存在/无权限；
    ///   * `journal_unavailable` —— 只读介质/建不出文件（F-41 ②）。
    ///     **不得**降级成"能跑但会丢"：那比直接失败危险得多，因为用户
    ///     看到的是"监控中"而实际会丢文件。
    bool start(std::string *err);

    /// 主循环。返回时的计数与 `SessionStopped` 事件里的一致。
    SessionCounters run(const StopToken &stop);

    /// 手动扫描一次（`kManual` 的唯一入口）。
    ///
    /// §10.1 的 v2.2 伪代码在**主循环里** `if (policy == kManual) break`，
    /// 于是"手动模式"永远产出 0 个候选，而 SC-02 的步骤要求"再触发一次扫描"。
    /// 这里把"谁来触发"与"过滤/入队逻辑"分开：两者共用 `process_entry()`。
    ScanReport scan_once();

    /// 停止请求。可被 `run()` 的等待唤醒。
    void request_stop();
    /// 清掉停止标志（同一个对象复用）。
    void reset_stop();

    /// 让下一次 `try_push` 失败后**不**记 journal（仅用于验证"顺序颠倒会丢"的
    /// 变异用例）。默认关闭；打开它等于把实现退回 v2.1。
    void set_skip_journal_for_mutation(bool skip);

    SessionState state() const;
    const SessionConfig &config() const noexcept { return config_; }
    /// **按值返回**，不是 `const&`：计数在 `run()` 里被持续改写，返回引用会让
    /// 调用方读到一个正在变的量（而且它跨线程）。快照的代价是 11 个整数。
    SessionCounters counters() const;
    /// 本次会话算出的时间窗（`kBackfill` 的边界，测试断言用）。
    std::int64_t window_start_unix_ns() const;
    std::int64_t window_end_unix_ns() const;

    /// 某个键因队列满而失败过几次。诊断与 F-41 的"重试有上界"断言用。
    /// 与 `ISeenSet::admission_attempts` 是**两个不同的计数**：
    /// 那个数 M2 的拒绝次数，这个数 M1 自己没送进队列的次数。
    std::uint32_t deferred_attempts(const DiscoveryKey &key) const;

    void set_event_sink(SessionEventSink sink);

private:
    /// 一轮的公共处理：过滤 → 入队。返回 true 表示"处理完了"（无论入队与否）。
    ///
    /// **只有这一处**实现"时间窗 → seen 七态 → 台账 → 三步入队"的顺序。
    /// 主循环与 `scan_once()` 都调它，避免两条路径的过滤规则漂移——
    /// SC-02 的"再触发一次扫描"必须与主循环**行为一致**，否则它验证的是
    /// 另一套逻辑。
    enum class EntryOutcome {
        kEnqueued,
        kDeferred, // 队列满，进重试表
        kSkippedWindow,
        kSkippedSeen,
        kSkippedProcessed,
        kAbandoned,
    };
    EntryOutcome process_entry(const std::string &path, std::uint64_t size,
                               std::int64_t mtime_unix_ns, std::int64_t creation_unix_ns,
                               ScanReport *report);

    /// 重试表补推（队列满导致的，**不是** M2 拒绝导致的）。
    void retry_pending(ScanReport *report);

    /// `kOnlyNew` 的基线登记。**必须在 `resume_pending()` 之后**。
    void mark_baseline();

    /// 从 journal 恢复上次会话的待入队清单。
    void resume_pending();

    /// 目录里的一项（`stat` 已取好）。
    struct FsEntry
    {
        std::string path;
        std::uint64_t size = 0;
        std::int64_t mtime_unix_ns = 0;
        std::int64_t creation_unix_ns = 0;
    };

    /// 枚举目录并按 mtime 升序排序（旧系统按名字排序，与"最新文件在末尾"的
    /// 豁免规则耦合；这里排序只为可复现，不参与任何判定）。
    bool enumerate(std::vector<FsEntry> *out, std::string *err);

    bool in_window(std::int64_t mtime_unix_ns) const;
    bool wait_next_tick();
    /// 枚举/入队失败后的退避（1s, 2s, 4s … 封顶）。可被 `request_stop()` 唤醒。
    void backoff(std::uint32_t attempt);
    void emit(SessionEventKind kind, const std::string &code, const std::string &detail_zh,
              const std::string &path = {}, std::uint32_t attempts = 0);

    SessionConfig config_;
    IClock &clock_;
    IDirectoryProbe &probe_;
    IAdmissionQueue &queue_;
    ISeenSet &seen_;
    ILedgerSink *ledger_ = nullptr;
    IAdmissionJournal *journal_ = nullptr;

    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::atomic<bool> stop_{ false };
    SessionState state_ = SessionState::kIdle;
    SessionCounters counters_;
    std::int64_t window_start_unix_ns_ = 0;
    std::int64_t window_end_unix_ns_ = 0;
    std::int64_t session_start_unix_ns_ = 0;
    std::int64_t next_tick_monotonic_ms_ = 0;
    /// 重试表：**按 `key.str()` 索引**而不是 `std::vector`。
    ///
    /// 用 vector 的话"这个键在不在重试表里"是线性查找，而每轮都要对每个
    /// 枚举到的条目问一次——151 个文件 × 8 个重试键就是 1200 次字符串比较，
    /// 还只是小目录。更关键的是：vector 里可能出现同一个键的两份副本
    /// （第一次入队失败、下一轮又被重新发现），补推时就会**入队两次**。
    std::map<std::string, FileCandidate> retry_;
    /// 队列满导致的入队尝试次数，按 L1 键累计。
    ///
    /// **为什么不借 `ISeenSet::mark_admission_rejected(kQuotaExceeded)` 记账**：
    /// 那个方法会把状态写成 `kRejected`，而 F-40（R1 的丢失窗口，阻断级）
    /// 要求"队列满时该键停在 `kPendingAdmission` 且 journal 有记录"。
    /// §10.1 与 §10.1.1 在这里**互相冲突**：前者要求停在 pending，后者要求
    /// "重试次数只能记在 `ISeenSet` 里"。两条都满足不了，只能选一个并说清。
    ///
    /// 选 F-40 的理由：它是 GATE-P5-18 的判据，且"被拒"与"没挤进去"是两件
    /// 不同的事——`kRejected` 的含义是"M2 判过、现在不行"，而队列满是**M1
    /// 自己**没送出去，M2 根本没看到它。把它们合成一个状态会让"这一轮 M2
    /// 拒了几个"这个统计失真。
    ///
    /// 硬规则 2 的**目的**（"计数不能跟着候选副本丢"）仍然满足：本表按
    /// `key.str()` 索引，候选被丢弃不影响计数。
    std::map<std::string, std::uint32_t> deferred_attempts_;
    /// 已计入 `counters_.admitted` 的 L1 键。**去重账本**，只增不减：
    /// 一个文件在本会话内无论被 push 几次（稳定性门/队列满都会重推），
    /// "发现"都只算一个。没有它，界面的"今日发现"就是入队尝试次数。
    std::set<std::string> admitted_keys_;
    bool degraded_ = false;
    SessionEventSink sink_;
    bool skip_journal_for_mutation_ = false;
};

} // namespace application
} // namespace dva
