// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 离线闭环的工作流接口（S4a-I3，规格见 `docs/status/P9-S4a-PLAN.md` 的 D1/D2）
//
// ## 为什么是接口而不是直接调服务
//
// `dva_ui_shell` 只允许 include `dva/application` 与 `dva/domain`（分层规则）。
// 而"解析文件 → 提交 → 执行 → 组装 → 取结果"要碰 `IngestionService`、
// `ExecutionBackend`、`ResultAssembler`，还要碰 app 层的两个适配器。
// 把这些塞进 `src/ui/shell` 会让 `ui` 层依赖 app 层——`arch_check` 会红，
// 而且那正是"UI 直接调服务"的反面教材。
//
// 所以：**接口在 ui 层（只用 application/domain 的类型），实现在 apps/dva**。
// 页面只认这个接口，测试可以注入一个脚本化实现（A1/A2/A6/A7 就是这么测的）。

#pragma once

#include "dva/application/Result.h"

#include <QString>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

class QObject;

namespace dva {
namespace ui {
namespace shell {

/// 一个参数的形态声明（`ui` 层自己的中性结构，由 app 层从目录填）。
///
/// 为什么不直接用 `app::ParamDecl`：那是 `apps/dva/adapters/op_catalog.h` 的类型，
/// `ui` 层 include 它就是跨层依赖。
struct ParamSpec
{
    std::string name;
    std::string type; ///< "f64" / "f64_vec" / "utf8"
    bool required = true;
    bool has_default = false;
    double default_value = 0.0;
    bool has_gt = false;
    double gt = 0.0;
    bool finite = false;
    int min_len = 0;
    /// 界面上显示的中文标签。空 = 没有登记，界面回退到 `name`（**不猜**）。
    /// 由 `ui/shell` 的布局对照表填，不是目录契约的一部分。
    std::string label;
    /// 单位（"Hz" / "r/min" / "点" …）。空 = 无量纲。
    std::string unit;
};

/// 一个通道的**事实**（来自解析结果，不是猜的）。
///
/// `id` 是 `domain::ChannelId`（会话内稳定下标 0..N-1），**不是厂商原生索引**
/// ——`my_data_zhongjian.dxd` 的转速通道原生索引是 4，而它的 id 是 3（索引 3
/// 那一路被解析器判为无效，不出现）。提交分析必须用 `id`；界面显示什么编号
/// 由界面决定。
struct ChannelInfo
{
    int id = 0;
    QString name; ///< 解析器给的通道名（可能为空）
    QString unit; ///< 空串表示无量纲
    std::int64_t sample_count = 0;
    double sample_rate_hz = 0.0;
    /// 解析器算出的统计量（来自 `ChannelStats`，不是界面自己算的）。
    double mean = 0.0;
    double min = 0.0;
    double max = 0.0;
    /// 有可用样本。`false` 时分析必然失败（解析器已把该通道标为无效）。
    bool analysable = false;
};

/// 一个**可见特征**的事实（T-UI-022：`FormRTA` 特征参数列表的数据源）。
/// `label_zh` 逐字取自 `feature_registry()`（FeatureItems.ini 的互证迁移件）；
/// 可见性来自该文件项目的 `FeaturePolicy::feature_ids`（旧 TestItems.ini 可见列）。
struct FeatureInfo
{
    int id = 0; ///< `FeatureId`（1..35），提交 `run_feature_analysis` 用它
    QString label_zh;
    QString unit; ///< 空串 = 无量纲
};

/// 载入一个文件后的**事实**（页面只展示，不自己算）。
struct FileInfo
{
    bool ok = false;
    QString display_name;
    QString path;
    /// 本文件归属的试验项目（设计 §3.5）。`test_item_index < 0` = 未选择项目；
    /// 名称/ID 是**载入时点的快照**（页面显示它，不读"当前下拉值"——旧
    /// `FormOffline.cs` 用当前 ComboBox 重画所有行正是反面教材）。
    int test_item_index = -1;
    QString test_item_id;
    QString test_item_name;
    int channel_count = 0;
    std::int64_t sample_count = 0; ///< 通道 0 的点数（没有通道时为 0）
    double sample_rate_hz = 0.0;
    QString error; ///< `ok == false` 时的中文原因（可直接上屏）
    /// 通道清单（按解析器给的顺序）。`channel_count` 是元数据里的通道数，
    /// 与这里的条目数可能不同（无效通道没有样本，但仍是元数据里的通道）。
    std::vector<ChannelInfo> channels;
    /// 该文件项目的**可见特征**（旧 `LoadFeatureItems`：FeatureItems.ini 全集 ∩
    /// TestItems.ini 可见列，`FormRTA.cs:189-220`）。`load_file` 未拿到项目号
    /// （test_item_index < 0 或越界）时为空——调用方回退到注册表全集，不猜。
    std::vector<FeatureInfo> visible_features;
    /// 转速提示：数据集里**转速通道**（unit 为 rpm）的均值，0 = 没有转速通道。
    ///
    /// 用途：阶次类算子的 `rpm`（定转速）默认值。这是**文件里的事实**，
    /// 不是旧系统写死的演示常量（`FormOfflineOrderPlot.cs:39` 的 `CurrentVel = 1797`）。
    /// 拿不到转速通道时保持 0，界面就不预填——**不猜**。
    double rpm_hint = 0.0;

    /// 转速采样率提示：数据集里**转速通道**（unit 为 rpm）的采样率，0 = 拿不到。
    ///
    /// 用途：阶次类算子的 `fs_speed` 在引擎里是**必填的物理量**——它决定转速序列
    /// 每个点之间的时间间隔，进而决定角度重采样的时间轴。转速通道有统一采样率时
    /// 这就是文件里的事实；异步通道（逐点时间戳、没有统一采样率）时为 0，界面退回
    /// 旧系统的写死值，不在这里编造。
    double speed_rate_hz = 0.0;
};

/// 一次运行的结果。
struct RunOutcome
{
    bool ok = false;
    std::string result_id; ///< 空 = 没有结果
    QString error;
    /// 结果句柄（成功时非空）。页面拿去 `build_plot_spec`。
    std::shared_ptr<const application::AnalysisResult> result;
};

/// 时域显示点数预算（min/max 桶降采样，峰值保真）。
///
/// **放在接口层而不是各自定义**：异步路径由工作流在内部算时域包络，界面不再
/// 传这个参数；两处各写一个 4096 迟早漂移成"同步看 4096 点、异步看别的点数"。
constexpr std::size_t kSourcePreviewPoints = 4096;

/// 整通道源波形的**显示序列**（min/max 桶降采样；T-UI-022，旧 `ShowSourceDataPlot`
/// 的对应物——取样数据页与时域图的数据源）。显示专用，**不进分析链路**（T-VIEW-010）。
struct SourceSeries
{
    bool ok = false;
    QString error; ///< 稳定码 + 中文原因（可直接上屏）
    std::vector<double> x_s; ///< 秒（uniform_time）；非等间隔通道为点号（T-UI-021 同口径）
    std::vector<double> y;
    std::uint64_t sample_count = 0; ///< 源点数（"约 N 点"脚注）
    QString axis_note; ///< 非空时上屏（非等间隔/无采样率说明）
};

/// `feature.analysis` 的一次运行。四个输出在 **app 层**拆成显示向量（页面不碰
/// `OutputDesc`，INGEST D-11 的方向）；与旧 `PlotMethod.featureAnalysis` 的返回
/// 一一对应（`FormRTA.cs:983-1028`）。
struct FeatureAnalysisSeries
{
    bool ok = false;
    QString error;
    std::vector<double> time_series, feature; ///< 特征参数图 (X, Y)
    std::vector<double> time_trends, feature_trends; ///< 特征参数预测图 (X, Y)
    std::uint64_t n = 0; ///< 实际参与分析的点数（≤ 50000，上屏脚注）
    double l_used = 0; ///< 守卫后的分段长度（可能与输入不同——如实回显）
};

/// `spectrum.bode` 的一次运行（频域图；旧 `plotfft_f` 的对应物——见设计 §8.1
/// 的差异登记：不逐位一致，属展示用途）。
struct SpectrumSeries
{
    bool ok = false;
    QString error;
    std::vector<double> freq_hz, mag_db;
};

/// 一次异步作业的句柄。`token == 0` = 无效句柄（也是"没有在飞作业"）。
///
/// 为什么用单调 token 而不是裸 `TaskId`：一次"打开详情"包含**解析 + 两路引擎**
/// 三段，`TaskId` 只覆盖引擎那两段，而窗口需要的是"这一整次打开"的身份。
/// 窗口切通道/连点会产生多次打开，旧 token 的回调必须能被识别并丢弃。
struct JobHandle
{
    quint64 token = 0;

    bool valid() const { return token != 0; }
    bool operator==(const JobHandle &other) const { return token == other.token; }
    bool operator!=(const JobHandle &other) const { return token != other.token; }
};

/// 首屏三件套：时域（整通道包络）+ 特征四序列 + 频谱。
///
/// 为什么一次给三份而不是三个回调：窗口要**同时**重画四张面板，分批到达会画出
/// "半张图"——用户看到的是"图在闪"，而不是"在计算"。
struct OverviewSeries
{
    SourceSeries source;
    FeatureAnalysisSeries feature;
    SpectrumSeries spectrum;
};

class IOfflineWorkflow
{
public:
    virtual ~IOfflineWorkflow() = default;

    /// 载入并**真解析**文件（`IngestionService`）。同步，S1 实测 109 MB ≈ 0.65 s。
    ///
    /// `test_item_index` ≥ 0 且在目录范围内时，`FileInfo::visible_features` 按
    /// 该项目的特征子集填（T-UI-022）；< 0（默认，既有调用点不变）时不填。
    ///
    /// **这是"导入"**：它会建导入批次、写来源事件、把事件标成已解析——也就是
    /// 源数据页两张统计卡数的东西。只想看结果请用 `view_file`。
    virtual FileInfo load_file(const QString &path, int test_item_index = -1) = 0;

    /// **只读**打开（2026-11-09）：解析文件供查看，但**不写账本**。
    ///
    /// ## 为什么必须和 `load_file` 分开
    ///
    /// 源数据页的"详情"曾经直接走 `load_file`，于是"看一眼"在库里等价于
    /// "这个文件刚被发现、刚被解析"：每点一次多一条 `source_occurrences`
    /// 行、多一个 `offline_import_batches` 行。现场实测一天 18 条事件里 14 条
    /// 是这么来的，"今日发现 7 / 解析完成 15"就是它的产物。
    ///
    /// 查看是读操作：不建批次、不写来源事件、不改事件状态。同一身份键在本进程
    /// 内重复调用直接复用已解析数据集（不重解析、不重复入仓）。
    ///
    /// 它仍会**解析**文件（样本只在内存里，进程重启后无法从库里取回），所以
    /// 首次打开仍是秒级；同一文件第二次打开是缓存命中。
    virtual FileInfo view_file(const QString &path, int test_item_index = -1) = 0;

    /// 某算子的参数声明（表单据此生成控件）。
    virtual std::vector<ParamSpec> params_of(const std::string &op_id) const = 0;

    /// 提交 + 执行 + 组装 + 取结果。**同步**（D1：不启动 Scheduler 的线程）。
    ///
    /// `channel` 是要分析的**通道 id**（`ChannelInfo::id`），不是列表序号。
    /// 默认 0 只为让"只有一个输入通道"的既有调用点不用改签名；界面必须显式传。
    virtual RunOutcome run(const std::string &op_id, const std::map<std::string, double> &params,
                           int channel = 0) = 0;

    /// 两路正交输入（轴心轨迹的 x / y）。**非纯虚**：默认实现如实拒绝，
    /// 只有生产工作流 `app::OfflineWorkflow` 会 override；这样脚本化 stub
    /// （p9 的 3 个用例）不必为一个用不到的能力改代码。
    virtual RunOutcome run_pair(const std::string &, const std::map<std::string, double> &, int,
                                int)
    {
        RunOutcome out;
        out.error = QStringLiteral("当前工作流不支持双通道输入");
        return out;
    }

    /// 是否有已载入的文件（未载入时 `run` 必然失败，页面据此禁用提交）。
    virtual bool has_file() const = 0;

    // ---- 以下三个是 T-UI-022 给"数据分析与对比"窗口的**展示形态**窄方法 ----
    //
    // 共同前提：`load_file`（或 `attach_parsed_run`）成功；`channel` 是
    // `ChannelInfo::id`。全部同步在调用线程执行；区间按点数比例切，超 5 万点
    // 截断前 5 万（旧 `FormRTA.cs:906-910` 的 `Take(50000)`，与批次
    // `analysis_max_points` 同源语义）。失败时 `ok=false` + `error` 可上屏。

    /// 整通道源波形的显示序列。`max_points` 是降采样预算（min/max 桶）。
    virtual SourceSeries source_series(int channel, std::size_t max_points) = 0;

    /// 特征分析（`feature.analysis`）。`l` 先过守卫（`l*20 ≥ n → l = n/20`，
    /// 旧 `FormRTA.cs:915-918`），实际值回显在 `l_used`。
    virtual FeatureAnalysisSeries run_feature_analysis(int channel, double l, int feature_id,
                                                       double start_ratio, double stop_ratio) = 0;

    /// 幅值谱（`spectrum.bode`，dB 单边）。
    virtual SpectrumSeries run_spectrum(int channel, double start_ratio, double stop_ratio) = 0;

    // ---- 异步形态（S1：治"Loading 圆环卡住"）----
    //
    // 三条契约，实现方与调用方都必须遵守：
    //
    // 1. **立即返回**。方法体内不许解析文件、不许等终态；调用点通常在点击槽里，
    //    阻塞就等于回到"点了几秒没反应"。
    // 2. **回调永远在 GUI 线程，且永远异步**——即使缓存命中、即使 1 ms 就完成，
    //    也必须排队投递。命中走同步、未命中走异步的两条路径迟早分叉，而且会在
    //    点击回调的调用栈里重入 UI 操作。
    // 3. **每个 `JobHandle` 至多回调一次**；被 `cancel()` 或更新 token 取代的作业
    //    不再回调。`ctx` 用于窗口关闭后的丢弃（`QPointer` 失效即不投递）。

    /// 只读打开 + 首屏计算。解析在 worker 线程，引擎走调度器。
    /// `on_progress` 每解析完一个通道回调一次（0..1），用于"解析 2/4 通道"文案。
    virtual JobHandle open_async(const QString &path, int test_item_index, QObject *ctx,
                                 std::function<void(JobHandle, FileInfo)> on_file,
                                 std::function<void(JobHandle, double)> on_progress = nullptr) = 0;

    /// 首屏三件套（当前通道 × 当前特征 × 区间）。
    virtual JobHandle request_overview(int channel, double l, int feature_id, double start_ratio,
                                       double stop_ratio, QObject *ctx,
                                       std::function<void(JobHandle, OverviewSeries)> on_ready) = 0;

    /// 对比分析的一列（时域 + 特征 + 预测，与 `fill_signal_panels` 的三张图一致）。
    /// 两列各发一个，谁先到先画——两列不共享数据，没有必要强行 join。
    /// `l` / `feature_id` 与首屏同源：对比的是"同一特征、不同通道/时段"。
    virtual JobHandle request_column(
            int channel, double l, int feature_id, double start_ratio, double stop_ratio,
            QObject *ctx,
            std::function<void(JobHandle, SourceSeries, FeatureAnalysisSeries)> on_ready) = 0;

    /// 取消。解析阶段置停止标志（`StopToken`）；引擎阶段 `TaskManager::request_cancel`。
    /// **不保证立即停**：不可取消的算子会被后端拒绝，界面要如实回显而不是假装已停。
    virtual void cancel(JobHandle job) = 0;
};

} // namespace shell
} // namespace ui
} // namespace dva
