// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 采集流水线的**唯一装配点**（S1，见 `docs/design/INGEST-PIPELINE-DESIGN.md` §13.2）
//
// ## 它解决什么
//
// 在它之前，M1/M2/M3/M4 全都写完了、单测也全绿，但 `apps/dva/main.cpp` 里
// **一个都没构造**——所以"监听目录 → 发现 → 准入 → 复制 → 解析"这条链在
// 产品里根本不存在。这个类把四个模块接成一条常驻流水线，并只暴露窄接口给页面。
//
// ## 顺序是 D-10 定的，不是随意排的
//
//     M2 准入 → M4 复制到本地 → M3 解析副本 → （S2 起）批量分析
//
// 先复制再解析：解析路径只剩本地 I/O，"读放大 / 链路抖动 / SDK 打开耗时"
// 不再混成同一个 `open_failed`。归档失败**不回退直读网络**（DEV-024）：
// 停在 `kArchiveFailed` 可重试，比"悄悄变慢且原因不可分辨"诚实。
//
// ## 线程与所有权
//
//   * 监控线程：`MonitorSession::run()` 阻塞循环，由本类持有；
//   * 工作线程：从准入队列取候选，串行做"复制 → 解析"（复制与解析同线程，
//     见设计 §3.2 的理由）；
//   * 队列的 `consumer` 只做"塞进本地 deque + notify"——它在**监控线程**里被
//     同步调用，任何 I/O 都会拖慢扫描周期。
//
// ## 失败怎么回写
//
// `MonitorSession` 只在"入队成功"后把 seen 标成 `kEnqueued`，而 `kEnqueued`
// 下一轮会被跳过。所以工作线程**必须**在结束时回写：
//   * 成功 → `mark_processed`（配合台账，跨进程幂等）；
//   * 失败 → `mark_admission_rejected`（回到可重试的 `kRejected`，次数有上界）。
// 忘了回写 → 这个文件永远停在 `kEnqueued`，界面上"什么都不发生"。

#pragma once

#include "adapters/file_query.h"
#include "channel_preview_store.h"
#include "daily_stats.h"
#include "recent_files.h"

#include "dva/application/Archive.h"
#include "dva/application/BatchCoordinator.h"
#include "dva/application/Feature.h"
#include "dva/application/FileAdmission.h"
#include "dva/application/Identity.h"
#include "dva/application/IngestionService.h"
#include "dva/application/Journal.h"
#include "dva/application/MonitorSession.h"
#include "dva/application/RunRepository.h"
#include "dva/application/Types.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DirectoryProbe.h"
#include "dva/application/ports/LedgerSink.h"
#include "dva/application/ports/TestItemContextSink.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace dva {
namespace app {

/// 装配所需的**引用**（生命周期由 `main.cpp` 持有，长于所有页面）。
/// 全部可空指针检查：缺哪个就降级，而不是崩。
struct PipelineDeps
{
    application::IClock *clock = nullptr;
    application::IDirectoryProbe *probe = nullptr;
    application::ISeenSet *seen = nullptr;
    application::IAdmissionJournal *journal = nullptr;
    application::ILedgerSink *ledger = nullptr;
    application::IngestionService *ingestion = nullptr;
    application::ArchiveService *archive = nullptr;
    FileQueryAdapter *files = nullptr;

    // ---- S2：解析之后的批量特征分析 ----
    //
    // 三个都可以为空，**空 = 只解析不分析**（S1 的行为）。这不是"降级"而是
    // 明确的能力边界：源数据页在缺 `io.dxd` 时本来就显示"未装配"，同理
    // 缺特征配置时"只采集不分析"也必须是个能被说出来的状态。
    /// 数据集仓库（解析结果入仓，执行器按 `TestRunId` 取样本）。
    ///
    /// 具体类型而不是 `IRunRepository&`：入仓（`add`）与释放（`release`）都只有
    /// 内存实现支持，而端口故意是只读的（M5/M10/M11 只查不写）。与
    /// `OfflineServices::repo` 同一条口径——**装配层认识具体仓库**，应用层不认识。
    application::InMemoryRunRepository *runs = nullptr;
    /// 批次协调器。`SubmitFn` 里已经绑好 `AnalysisService`，所以这里不再收它。
    application::BatchCoordinator *batches = nullptr;
    /// `TestItems.ini` 的解析结果（项目 → 特征子集）。**解析期加载一次**，
    /// 运行期不改——改了要让用户重启，与"项目号在发现时冻结"同一条纪律。
    const application::TestItemsCatalog *test_items = nullptr;
    /// 试验项目上下文持久化（设计 §7）。可空 = 不落库（快照/Occurrence 跳过，
    /// 项目上下文仍会写进 Run/Result——持久化缺失不得让链路静默变假）。
    application::ITestItemContextSink *contexts = nullptr;
};

struct PipelineConfig
{
    /// 监控目录（UTF-8，可以是 UNC）。空 = 未配置，`start()` 直接失败。
    std::string directory;
    /// 稳定来源标识，进 `DiscoveryKey`。**不含用户名等敏感段**。
    std::string stable_source_id = "monitor";
    /// 文件名后缀（不区分大小写）。
    std::vector<std::string> patterns{ ".dxd", ".dxz" };
    std::int64_t scan_period_ms = 2000;
    /// 稳定性窗口（M2 的 `quiet_ms`）。生产 2000；测试用小值把"等文件写完"变快。
    /// **不允许 0**：0 等于"第一次看见就认为写完了"，正是旧系统"最后一个文件豁免"的形态。
    std::int64_t stability_quiet_ms = 2000;
    /// 启动策略。默认 `kOnlyNew`（ADR-P5-J）——**启动时目录里已有的文件不处理**。
    /// 由 `config/dva-settings.json` 的 `data.start_policy` 决定（系统设置页可改）；
    /// 现场第一次接入历史数据时必须改成 `backfill`，否则一个文件都不会被分析。
    application::SessionStartPolicy start_policy = application::SessionStartPolicy::kOnlyNew;
    /// `kBackfill` 的回补窗口（毫秒）。`settings.data_backfill_days` 换算而来；
    /// 0 = 不限（从最早的文件开始）。
    std::int64_t backfill_window_ms = 90LL * 24 * 3600 * 1000;
    std::size_t queue_capacity = 64;
    /// 每个文件归属的试验项目索引（发现时冻结；监控运行中改项目不影响已入队文件）。
    std::uint32_t test_item_index = 0;
    /// 归档根目录（UTF-8）。空 = 归档未配置 → 流水线**不启动**（D-10：归档是解析前置）。
    std::string archive_root;

    // ---- 在线特征分析的窗口（S2）----
    //
    // 旧系统对"通道 × 特征"固定取**前 50 000 点**（`FormRTA.cs:501`
    // `jqDatas = jqDatas.Take(50000)`），并把分段长度 `l` 收到"至少约 20 段"
    // （`:517-520`）。这两条是**产品行为**，不是优化：换成整条 7.68 M 点会让
    // 单批从秒级变成十分钟级，而结果还会因为分段数暴涨而变样。
    //
    // 之所以写成配置而不是常量：截断改变结果，必须是一个**能被看见的选择**。
    // 被截掉的长度会落进结果的 `InputRange::original_count`，所以"这次只算了
    // 前 5 万点"是可查的事实。
    /// 0 = 不截断（整通道）。默认 50 000（与旧系统一致）。
    std::uint64_t analysis_max_points = 50000;
    /// 分段长度 `l`（旧系统 `nud_L` 默认 500）。
    std::uint64_t feature_segment = 500;
    /// 批次终态后释放数据集（否则长驻进程会按"每文件 184 MB"增长）。
    bool release_run_after_batch = true;
    /// 在线批量用哪个引擎（插件 manifest id）。空 = 不指定，由任务默认值兜底——
    /// 但那个默认值（`engine.m2c`）不是 manifest id，门面会以 `no_lease` 失败。
    /// 装配层应当从 `EngineRouter` 解析 `EngineScope::kOnline` 后填进来。
    std::string engine_id;
};

/// 页面用的只读快照。**按值返回**：它跨线程，返回引用会让页面读到正在变的量。
struct PipelineSnapshot
{
    bool running = false;
    application::SessionState session_state = application::SessionState::kIdle;
    application::SessionCounters counters;
    std::size_t queue_depth = 0;
    std::size_t queue_capacity = 0;
    std::uint64_t archived = 0; ///< 复制并校验通过的文件数
    std::uint64_t parsed = 0; ///< 解析成功的文件数
    std::uint64_t parse_failed = 0;
    std::uint64_t archive_failed = 0;
    /// 在线批量分析是否装配（`runs` / `batches` / 特征子集三者齐备）。
    bool analysis_ready = false;
    std::uint64_t batches_started = 0; ///< 成功建立的批次数
    std::uint64_t batch_failed = 0; ///< `start()` 被拒的批次数（空批次/无特征子集…）
    std::size_t runs_resident = 0; ///< 当前驻留在仓库里的数据集数（长驻进程看它）
    /// 通道曲线快照代数（T-UI-021）。0 = 本会话尚无捕获。页面按它变化才拉
    /// `channel_preview()`——500ms 轮询不该每拍都拷贝显示序列。
    std::uint64_t curves_generation = 0;
    std::string last_error_code; ///< 稳定码（不写自由文本）
    std::string last_error_detail;
};

class PipelineHost
{
public:
    PipelineHost(PipelineDeps deps, PipelineConfig cfg);
    ~PipelineHost();

    PipelineHost(const PipelineHost &) = delete;
    PipelineHost &operator=(const PipelineHost &) = delete;

    /// 预检 + 起两个线程。返回 false 时 `err` 带稳定码：
    ///   `not_configured` / `directory_unreadable` / `journal_unavailable` /
    ///   `ingestion_unavailable` / `archive_unavailable`
    bool start(std::string *err);

    /// 暂停 = **停止接收新文件**，不等于停止正在跑的解析（`DESIGN-NOTES` §4.2）。
    void pause();

    /// 恢复。**用 `kBackfill` + 窗口 [暂停时刻, 现在]**，否则暂停期间出现的文件
    /// 会被 `kOnlyNew` 的基线登记当成"启动前就存在"而永久跳过。
    bool resume(std::string *err);

    /// 停两个线程并等它们退出。幂等；可重复调用。
    void shutdown();

    bool running() const { return running_.load(std::memory_order_acquire); }
    PipelineSnapshot snapshot() const;

    /// 预览捕获挂钩（T-UI-021，签名见 `channel_preview.h`）。实现在 UI 门内的
    /// `dva_pipeline_view`（要 `ui::sample`），走注入而不是直接依赖——
    /// 本库必须保持 Qt-free（无头 CI 与 tests/p9 的非 Qt 用例链接它）。
    /// 未注入 = 不捕获：generation 恒 0，无 Qt 宿主的行为与 T-UI-021 之前一致。
    /// 只在 `start()` 之前或之后任意时刻可设；worker 调用点对它无同步需求
    /// （注入发生在装配期，早于任何文件处理）。
    using PreviewCaptureFn = std::function<ChannelPreviewData(const application::IngestOutcome &io,
                                                              const std::string &display_name,
                                                              std::string *skip_reason)>;
    void set_preview_capture(PreviewCaptureFn fn);

    /// 最新解析完成文件的通道曲线快照（锁内值拷贝）。**没有加载态**：
    /// generation == 0 表示尚无捕获；否则内容完整。
    ChannelPreviewData channel_preview() const;

    /// 手动扫一次（页面"刷新状态"）。返回 `ScanReport` 便于显示"扫到 N、入队 M"。
    application::ScanReport scan_once();

    /// 文件清单（页面表格）。指针在本对象生命周期内有效。
    application::IFileQuery *file_query();

    /// 当前配置（页面显示目录/项目用）。
    const PipelineConfig &config() const noexcept { return cfg_; }

    /// 统计卡的数据源注入（持久域）。空 = 只有本次运行的计数（`kSession`）。
    ///
    /// 由装配层在打开结果库之后注入；注入对象必须在 `PipelineHost` 之前析构
    /// （`main.cpp` 里两者都是栈/`unique_ptr`，顺序已保证）。
    void set_daily_stats_source(IDailyStatsSource *source);

    /// 四张统计卡的数据。**线程**：装配层 500 ms 轮询，可能与 worker 并发，
    /// 所以来源实现必须自己是线程安全的（SQLite 连接开 FULLMUTEX，见 store 层）。
    DailyStats daily_stats() const;

    /// 最近文件表的持久域注入（今日明细，跨重启可见）。空 = 只有本次运行的行。
    ///
    /// 与 `set_daily_stats_source` 同一生命周期约定：注入对象必须在 `PipelineHost`
    /// 之后析构（`main.cpp` 里两者都是局部 `unique_ptr`，顺序已保证）。
    void set_recent_files_source(IRecentFilesSource *source);

    /// 最近文件表的数据：持久域（今日）与会话行**按 `id` 合并**，会话行覆盖同 id 的
    /// 持久行（本次运行的状态更新鲜）。
    ///
    /// `page.scope` 是界面唯一的依据：`kPersistent` → 表头写"今日 00:00 起"，
    /// `kSession` → 写"仅本次运行"。**不许**在没有持久域时谎称"今日"。
    application::FileQueryPage recent_files(std::size_t limit);

    /// 选择试验项目（设计 D-1/D-2：项目先于 Start）。
    ///
    /// **Running 时拒绝**（返回 false，稳定码 `test_item_locked`）。
    /// **暂停时可以换**：暂停态会话还开着，而一个 session row 不能挂两个项目快照
    /// （§3.4 的禁令），所以这里先**结束**旧会话（会话行标 `stopped`、快照作废），
    /// 再接受新项目——下次 `start()` 按新项目开新会话。结束前做**有界排空**：
    /// 队列里还有待处理或还有文件在处理时拒绝（`test_item_busy`），否则那些文件
    /// 会带着新项目的快照落库（D-16 禁止的静默错归属）。
    /// `index` 越界或该项目 item-fatal 时同样拒绝（`test_item_unavailable`）。
    bool select_test_item(std::uint32_t index, std::string *err);

    /// 等"队列空 + 没有文件在处理"，最多 `timeout_ms`。返回 false = 超时。
    /// 只读等待，不改状态；`select_test_item` 用它守住换项目的归属边界。
    bool drain_in_flight(int timeout_ms) const;

    /// 当前生效的项目上下文（Start 时冻结）。`test_item_id` 空 = 尚未启动过
    /// 或目录缺失（旧路径：只解析不分析）。
    application::TestItemContext active_context() const
    {
        std::lock_guard<std::mutex> lock(mu_);
        return active_context_;
    }

    /// 批次终态（由装配层从 `BatchCoordinator::set_on_terminal` 转发进来）。
    ///
    /// 它做**唯一**一件事：把这一批用过的数据集从仓库里放掉。长驻进程按
    /// "每个文件 184 MB"增长，没有这一处就是必然的泄漏；而"什么时候放"
    /// 只有这里知道（批次所有子任务都已终结，执行器不会再取样本）。
    ///
    /// 线程：`BatchCoordinator` 在**最后一条子任务终结的那个线程**上回调
    /// （通常是 EventBus 的投递线程），所以内部要加锁。
    void on_batch_terminal(application::BatchId id);

private:
    void monitor_loop();
    void worker_loop();
    void handle(const application::FileCandidate &cand);
    /// 解析成功后的预览捕获（T-UI-021）。**必须发生在 `submit_batch` 之前**：
    /// 入仓后 `ParsedRun` 就被搬走了，批次终态还要 release——晚一步就是悬垂。
    /// 这里是全设计与 `ParsedRun` 生命周期唯一赛跑的地方，而它发生在同一线程
    /// 同一函数内，没有竞态（设计 §3.2）。
    void capture_preview(const application::IngestOutcome &io, const std::string &display_name);
    void on_session_event(const application::SessionEvent &ev);
    /// 每分钟一条 info 级扫描心跳（`kScanned` 本身是 debug，默认级别看不见）。
    void maybe_emit_scan_heartbeat(const application::SessionEvent &ev);
    void note_error(const std::string &code, const std::string &detail);
    std::string row_id_of(const application::DiscoveryKey &key) const;

    /// 解析成功之后：入仓 → 组 `BatchPlan` → 提交。**未装配时什么都不做**。
    ///
    /// 参数是**非 const 引用**：`ParsedRun` 是 move-only，入仓要把它搬走。
    /// 早期写成 `const IngestOutcome &` 时，这里只能拷贝——184 MB 拷一次，
    /// 而且拷贝出来的那份没人释放。
    void submit_batch(application::IngestOutcome &io, std::int64_t occurrence_id);
    /// 项目号 → 特征子集。配置缺失或项目号越界返回 nullptr（**不猜默认项目**）。
    const application::FeaturePolicy *policy_of(std::uint32_t test_item_index) const;
    /// 可做特征分析的通道：有效通道 **且** 有均匀时间轴与 `fs > 0`。
    ///
    /// 窗口计算与 `BatchPlan::channels` 必须用**同一个**清单——各挑一次的结果是
    /// "计划里有 4 路、窗口按 3 路算"，而两边都自认为对。
    std::vector<application::ChannelId>
    analysable_channels(const application::ParsedRun &run) const;
    /// 最短可分析通道的分析窗口长度（点）。0 = 没有可分析通道。
    std::uint64_t window_len(const application::ParsedRun &run) const;
    /// 分段长度 `l`：`feature_segment`，窗口不足 20 段时收到 `窗口/20`（旧系统守卫）。
    std::uint64_t segment_for(std::uint64_t window) const;

    PipelineDeps deps_;
    PipelineConfig cfg_;

    // ---- 会话（暂停/恢复会重建：`run()` 要求先 `start()`）----
    std::unique_ptr<application::MonitorSession> session_;
    std::unique_ptr<application::InMemoryAdmissionQueue> queue_;
    std::unique_ptr<application::FileAdmission> admission_;
    application::StabilityPolicy stability_;
    application::InFlightSet in_flight_;

    // ---- 试验项目上下文（设计 §5 / G-1）----
    //
    // `active_context_` 在 start() 里冻结，暂停/恢复**不重建**（恢复只是新开
    // 一个 MonitorSession 对象，项目快照仍是会话开始时那一份）。
    // `session_row_id_` 是 `monitor_sessions` 行；0 = 未持久化（目录缺失）。
    application::TestItemContext active_context_;
    std::int64_t session_row_id_ = 0;

    std::thread monitor_;
    std::thread worker_;
    application::StopSource worker_stop_;
    application::StopSource session_stop_;

    // ---- 工作队列：consumer 在监控线程里只做入 deque + notify ----
    mutable std::mutex q_mu_;
    std::condition_variable q_cv_;
    std::deque<application::FileCandidate> pending_;

    mutable std::mutex mu_; // 保护 snapshot 字段
    std::atomic<bool> running_{ false };
    /// 正在 `handle()` 里处理（含复制/解析）的文件数。`drain_in_flight` 用它判断
    /// "现在换项目会不会把旧项目的文件记到新项目名下"。只由 worker 线程增删，
    /// 其它线程只读。
    std::atomic<int> active_files_{ 0 };
    std::uint64_t archived_ = 0;
    std::uint64_t parsed_ = 0;
    std::uint64_t parse_failed_ = 0;
    std::uint64_t archive_failed_ = 0;
    std::string last_error_code_;
    std::string last_error_detail_;

    // ---- 通道曲线预览（T-UI-021）：解析完成当场捕获，存最新一份 ----
    PreviewCaptureFn preview_capture_;
    ChannelPreviewStore preview_;

    /// 统计卡的持久域来源（可空）。注入发生在装配期，早于页面轮询。
    IDailyStatsSource *daily_stats_source_ = nullptr;
    /// 最近文件的持久域来源（可空）。同一次注入时机。
    IRecentFilesSource *recent_files_source_ = nullptr;
    /// 上次扫描心跳的单调时刻（0 = 还没发过）。由 `mu_` 保护。
    std::int64_t last_heartbeat_ms_ = 0;

    // ---- S2：批次 ↔ 数据集（释放用）----
    //
    // 单独一把锁：`on_batch_terminal` 在总线投递线程上跑，而 `snapshot()`
    // 在 GUI 线程上跑。共用 `mu_` 会让"批次终结"阻塞页面刷新。
    mutable std::mutex batch_mu_;
    std::map<application::TestRunId, application::BatchId> run_of_batch_;
    std::uint64_t batches_started_ = 0;
    std::uint64_t batch_failed_ = 0;
    /// 暂停时刻（`resume()` 的回补窗口起点）。
    std::int64_t paused_at_unix_ns_ = 0;
};

} // namespace app
} // namespace dva
