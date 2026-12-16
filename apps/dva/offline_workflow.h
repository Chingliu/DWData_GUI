// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `IOfflineWorkflow` 的生产实现（S4a-I3）
//
// 这一层是 **app 层**：它同时认识 `ui/shell` 的接口与 `application`/`adapters` 的服务。
// 把 S1 `tests/p9/vertical_slice.cpp` 里那段装配搬成可复用的类——**同步执行**（D1），
// 不启动 `Scheduler` 的线程（`ITaskRunner` 拿不到 run/channel，构造不出
// `ValidationContext`，见方案 D1）。

#pragma once

#include "OfflineWorkflow.h"

#include "adapters/engine_facade.h"
#include "engine_router.h"
#include "adapters/op_catalog.h"

#include "dva/application/AnalysisService.h"
#include "dva/application/EventBus.h"
#include "dva/application/Feature.h"
#include "dva/application/IngestionService.h"
#include "dva/application/ResultAssembler.h"
#include "dva/application/RunRepository.h"
#include "dva/application/TaskManager.h"
#include "dva/application/ports/TestItemContextSink.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DirectoryProbe.h"
#include "dva/application/ports/ResultStore.h"
#include "dva/domain/Channel.h"

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace dva {
namespace app {

class EngineCapabilities;

/// 装配所需的服务**引用**（生命周期由 `main.cpp` 持有，长于所有页面）。
struct OfflineServices
{
    OpCatalogAdapter *catalog = nullptr;
    application::IngestionService *ingestion = nullptr;
    application::AnalysisService *analysis = nullptr;
    application::TaskManager *tasks = nullptr;
    /// 结果存储。执行/组装在 `PipelineRunner` 里，本类只负责取回已发布的结果。
    application::IResultStore *store = nullptr;
    application::InMemoryRunRepository *repo = nullptr;
    application::IClock *clock = nullptr;
    /// 引擎路由（T-UI-020）。为空时退回 m2c 的固定 id —— 只有"没装配"才会为空。
    EngineRouter *router = nullptr;
    /// 项目特征子集（T-UI-022）：`load_file` 按它填 `FileInfo::visible_features`。
    /// 可空（缺配置时 `visible_features` 为空，界面回退到注册表全集——不猜）。
    const application::TestItemsCatalog *test_items = nullptr;
    /// 试验项目上下文持久化（设计 §7 / G-1）。可空 = 结果库整体未装配：
    /// 快照/批次/Occurrence 不落库，Run 也**不声明归属**（D-16：没有凭据
    /// 就不声称可追溯，结果层如实显示 `Legacy/Unknown`）。
    application::ITestItemContextSink *contexts = nullptr;
    /// 终态总线（S1 异步）。为空时异步方法退化成"同步算完再投递"——
    /// 结果一样，但计算仍在调用线程上，用于没有总线的测试装配。
    application::EventBus *bus = nullptr;
    /// 引擎能力（S2 缓存键要 `engine_version`）。与 `PipelineRunner` 用的是**同一份**
    /// 来源，这样"键里记的版本"与"结果里记的版本"必然一致。
    EngineCapabilities *caps = nullptr;
};

class OfflineWorkflow final : public ui::shell::IOfflineWorkflow,
                              private application::IEventSubscriber
{
public:
    explicit OfflineWorkflow(OfflineServices services);
    /// 停止所有在飞作业并 `join` 线程。**绝不 `detach`**（与 `EventBus` 同一条纪律）。
    ~OfflineWorkflow() override;

    OfflineWorkflow(const OfflineWorkflow &) = delete;
    OfflineWorkflow &operator=(const OfflineWorkflow &) = delete;

    ui::shell::FileInfo load_file(const QString &path, int test_item_index = -1) override;

    /// 只读打开（2026-11-09）：解析但不写账本。见 `ui/shell/OfflineWorkflow.h`。
    ui::shell::FileInfo view_file(const QString &path, int test_item_index = -1) override;

    /// 绑定一份**已经解析好**的运行（不经 io 插件再解析一次）。
    /// 生产交互路径仍走 `load_file`；这条给"数据已在内存里"的入口用，
    /// 也让不依赖 `.dxd` 二进制的用例能验输入绑定。
    bool attach_parsed_run(application::ParsedRun run);
    std::vector<ui::shell::ParamSpec> params_of(const std::string &op_id) const override;
    ui::shell::RunOutcome run(const std::string &op_id, const std::map<std::string, double> &params,
                              int channel) override;
    /// 轴心轨迹的两路输入：`x_channel` → inputs[0]（x），`y_channel` → inputs[1]（y）。
    ui::shell::RunOutcome run_pair(const std::string &op_id,
                                   const std::map<std::string, double> &params, int x_channel,
                                   int y_channel) override;
    bool has_file() const override;

    ui::shell::SourceSeries source_series(int channel, std::size_t max_points) override;
    ui::shell::FeatureAnalysisSeries run_feature_analysis(int channel, double l, int feature_id,
                                                          double start_ratio,
                                                          double stop_ratio) override;
    ui::shell::SpectrumSeries run_spectrum(int channel, double start_ratio,
                                           double stop_ratio) override;

    // ---- 异步形态（S1）----
    ui::shell::JobHandle open_async(const QString &path, int test_item_index, QObject *ctx,
                                    std::function<void(ui::shell::JobHandle, ui::shell::FileInfo)>
                                            on_file,
                                    std::function<void(ui::shell::JobHandle, double)> on_progress =
                                            nullptr) override;
    ui::shell::JobHandle request_overview(
            int channel, double l, int feature_id, double start_ratio, double stop_ratio,
            QObject *ctx,
            std::function<void(ui::shell::JobHandle, ui::shell::OverviewSeries)> on_ready) override;
    ui::shell::JobHandle request_column(
            int channel, double l, int feature_id, double start_ratio, double stop_ratio,
            QObject *ctx,
            std::function<void(ui::shell::JobHandle, ui::shell::SourceSeries,
                               ui::shell::FeatureAnalysisSeries)> on_ready) override;
    void cancel(ui::shell::JobHandle job) override;

private:
    /// 载入的两种用途。差别只有一处：**写不写账本**。
    ///
    ///   * `kImport`：导入（离线分析页选文件）。批次 + 来源事件 + 终结状态 + Run
    ///     归属，一个不少——这是"这个文件从哪来、归哪个项目"的唯一凭据。
    ///   * `kView`：查看（源数据页"详情"）。解析出样本即可，账本一行都不写。
    enum class LoadMode {
        kImport = 0,
        kView = 1,
    };
    /// 两条路径共用的实现。`mode` 决定是否落批次/来源事件/终结状态。
    ///
    /// `bind_members`：是否把结果写进 `run_id_` / `parsed_` / `identity_key_`。
    /// 异步路径传 `false`——那几个成员是 GUI 线程的，worker 不许写；解析完把
    /// `run_id` 与身份键带回去由 GUI 绑定。
    /// `out_run` / `out_identity` 非空时回填本次解析的 run 号与身份键（两条路径都填）。
    ui::shell::FileInfo load_impl(const QString &path, int test_item_index, LoadMode mode,
                                  bool bind_members = true,
                                  application::TestRunId *out_run = nullptr,
                                  std::string *out_identity = nullptr,
                                  application::StopToken stop = application::StopToken{},
                                  application::IngestProgress progress =
                                          application::IngestProgress{});
    /// 按通道 id 找元数据（`channels` 的下标 ≠ id）。
    const domain::Channel *find_channel(int channel_id) const;
    /// 数据集里的转速通道（单位 rpm、有样本）；没有时返回 nullptr。
    const domain::Channel *find_speed_channel() const;
    /// 通道样本指针。通道不存在 / 没有样本时返回 nullptr 并把原因写进 `error`。
    const std::vector<double> *channel_samples(int channel, QString *error) const;
    /// `run` / `run_pair` 共用的实现。`second_channel < 0` = 原来的单通道路径；
    /// 否则组两个 InputRef（同一 run、同一 count），由引擎门面按目录顺序绑成 x/y。
    /// 服务端再做一遍等长/单位/采样率兜底——界面校验不能代替请求校验。
    ui::shell::RunOutcome run_impl(const std::string &op_id,
                                   const std::map<std::string, double> &params, int channel,
                                   int second_channel);
    /// 区间换算：点数比例 → [start, count]，超过 `kAnalysisCapPoints` 截断前段
    /// （旧 `FormRTA.cs:906-910` 的 `Take(50000)`）。非法区间返回 false。
    bool slice_by_ratio(std::uint64_t total, double start_ratio, double stop_ratio,
                        std::uint64_t *start, std::uint64_t *count, QString *error) const;
    /// `run` 与两个 `run_*` 共用的尾段：提交 → 等终态 → 取结果（`offline_workflow.cpp`
    /// 的步骤 1–3）。失败时返回 nullptr 并写 `error`。
    std::shared_ptr<const application::AnalysisResult>
    submit_and_acquire(const application::AnalysisRequest &req, QString *error);
    /// 引擎由 `EngineRouter` 决定（T-UI-020），选择结果与回退诊断**随请求走**——
    /// `run` 与两个 `run_*` 共用，不在这里写死 m2c。
    void resolve_engine(const std::string &op_id, application::AnalysisRequest *req) const;
    /// 按**目录声明的输出名**找输出并把数据**摊平**成显示向量（矩阵按行主序，与旧
    /// 窗体把 `double[,]` 拆成 List 的行为一致，`FormRTA.cs:993-1027`）。
    /// 引擎给的结果用位置 id（`{op_id}#{i}`），名字 → 位置的映射来自
    /// `OpMeta::output_names`（与 outputs[] 严格同序）。
    static bool flatten_output(const application::AnalysisResult &result,
                               const std::vector<std::string> &output_names,
                               const std::string &output_name, std::vector<double> *out);

    // ---- 异步实现的内部件（S1）----
    //
    // **定义在 .cpp 里**：它们要持有 `QPointer<QObject>`，而 `<QPointer>` 会拉进
    // `qobjectdefs.h` 的 `emit` 宏——本头文件被 `main.cpp` 在 `MonitorSession.h`
    // 之前包含，`emit` 一旦变成宏，`MonitorSession::emit(...)` 就会编译失败。
    // 因此这里只前向声明，成员用 `shared_ptr` 持有（析构在 .cpp 里生成）。
    struct OpenJob;
    struct PendingJob;

    struct WorkerSlot
    {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };

    /// 起一个受管线程并登记。**不 detach**：析构时统一 join。
    void spawn_worker(std::function<void()> fn);
    /// 回收已结束的线程（在 GUI 线程调用，代价是几次 `join`）。
    void reap_workers();

    /// 两个算子的"建请求"与"摊平"从同步方法里抽出来：同步与异步共用，
    /// 避免两条路径对参数/输出名的理解分叉。
    bool build_feature_request(int channel, double l, int feature_id, double start_ratio,
                               double stop_ratio, application::AnalysisRequest *req,
                               QString *error, double *l_used, std::uint64_t *n);
    bool build_spectrum_request(int channel, double start_ratio, double stop_ratio,
                                application::AnalysisRequest *req, QString *error);
    /// 摊平需要目录里的输出名，因此不是静态的。
    bool flatten_feature(const application::AnalysisResult &result,
                         ui::shell::FeatureAnalysisSeries *out);
    bool flatten_spectrum(const application::AnalysisResult &result,
                          ui::shell::SpectrumSeries *out);

    // ---- 结果缓存（S2）----

    /// 引擎版本（键的一段）。来源与 `PipelineRunner` 相同（`EngineCapabilities`），
    /// 这样"键里记的版本"与"结果里记的版本"不会分叉。
    std::string engine_version_of(const std::string &engine_id) const;
    /// 请求的 `engine_id` / 参数 / 区间都就位之后，算并写入 `req->cache_key`。
    /// 身份键为空（无文件来源）时写空串 = 这一路不参与缓存。
    void fill_cache_key(application::AnalysisRequest *req, std::uint64_t start,
                        std::uint64_t count) const;
    /// 查缓存并取回结果。命中返回结果；未命中、载荷缺失、输出形状不符都返回空
    /// （形状不符**必须当 miss**，否则旧版结果会被画成"分析失败"）。
    std::shared_ptr<const application::AnalysisResult> try_cache_hit(
            const application::AnalysisRequest &req, const char *op_tag);
    /// 结构校验：目录声明的每一路**数据**输出都在、且非空（不拷贝）。
    /// 判据与 `flatten_output` 同源（按位置匹配、空载荷算缺失），只是不做拷贝。
    bool has_declared_outputs(const application::AnalysisResult &result,
                              const std::string &op_id) const;

    /// 终态到齐后的收尾：取结果 → 摊平 → 投递（在 worker 线程执行，不占 GUI）。
    void finish_pending(std::shared_ptr<PendingJob> job);
    /// 提交一批请求并挂到 `job` 上等终态。`!subscriber_registered_` 时退化为同步。
    void start_pending(std::shared_ptr<PendingJob> job,
                       std::vector<application::AnalysisRequest> requests);
    /// 单路终态的记账（幂等：同一 tid 只记一次）。
    void on_terminal(application::TaskId tid, application::TaskState state,
                     const std::string &reason, std::optional<application::ResultId> result_id);

    // ---- IEventSubscriber（私有继承：总线回调，不是对外契约）----
    void on_event(const application::TerminalEvent &ev) override;
    std::vector<application::TerminalEvent> query_terminal_since(std::uint64_t seq) override;
    application::SubscriberId id() const override;

    OfflineServices s_;
    /// `IngestionService` 不暴露它的 probe，而载入文件要 stat——
    /// 自己持一个（它无状态、只是文件系统调用的薄封装）。
    application::NativeDirectoryProbe probe_;
    application::TestRunId run_id_ = 0;
    const application::ParsedRun *parsed_ = nullptr;
    /// 当前数据集的身份键（`v1|path|size|mtime`）。缓存键的第一段，缺它就没法
    /// 回答"这条结果算的是不是这个文件"。
    std::string identity_key_;
    /// 查看路径的缓存：身份键 → (run_id, FileInfo)。
    ///
    /// 为什么缓存而不是每次都重新解析：`ParsedRun` 已经常驻在 `repo` 里（`repo.add`
    /// 之后不会自己释放），重新解析只是把同一份 184 MiB 数据再算一遍。缓存让
    /// "同一个文件反复点详情"变成 O(1)，也不再多写一条 `runs` 行。
    ///
    /// 命中前必须 `find_parsed` 复核：`repo` 允许释放数据集（在线流水线会这么做），
    /// 释放后 `run_id` 仍然存在但样本没了——那时要退回重新解析，不能拿悬空指针。
    struct ViewedEntry
    {
        application::TestRunId run_id = 0;
        ui::shell::FileInfo info;
    };
    /// `viewed_` 从"只在 GUI 线程碰"变成"解析 worker 也写"，必须加锁。
    /// 锁内只做 map 操作，不做 `find_parsed`（那是 repo 的锁）。
    mutable std::mutex viewed_mu_;
    std::map<std::string, ViewedEntry> viewed_;

    // ---- 异步作业登记 ----
    std::atomic<quint64> next_token_{ 1 };

    std::mutex open_mu_;
    std::map<quint64, std::shared_ptr<OpenJob>> open_jobs_;

    std::mutex pending_mu_;
    std::map<application::TaskId, std::shared_ptr<PendingJob>> pending_by_tid_;
    std::map<quint64, std::shared_ptr<PendingJob>> pending_by_token_;

    std::mutex workers_mu_;
    std::vector<WorkerSlot> workers_;

    /// 总线订阅是否注册成功。注册失败不影响解析（那条路不经过总线），
    /// 但计算会退化成同步——必须留痕，否则用户看到的是"点了一直转圈"。
    bool subscriber_registered_ = false;
};

} // namespace app
} // namespace dva
