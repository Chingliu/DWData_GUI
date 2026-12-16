// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 领域层：图谱规格 `PlotSpec`（P6-S1，设计 §3，ADR-0029）
//
// ## 为什么在 domain
//
// P7 的 `store` 要持久化 `PlotSpecHeader`，而 `store.may_include` 只有
// `domain/store/third_party/std`——Header 的类型不在 domain，P7 就存不了它
// （ADR-0029）。而 `PlotTrace` 要携带 `QualityLevel`/`Diagnostic`/`DiagLevel`，
// 所以那三个类型先在 ADR-0034 里下沉到了 domain。
//
// ## 这个头只依赖 domain 与 std
//
// 没有 Qt、没有 Qwt、没有 IO、没有 json。`PlotPayload` 里的 `keep_alive` 是
// **不透明令牌**（`shared_ptr<const void>`）——domain 不可能写
// `shared_ptr<const AnalysisResult>`，那样就得 include application。
// "谁负责保活"留在调用方，domain 只保证"令牌活着，指针就有效"。
//
// ## Header 分三区（设计 §3.1，审查 P6-R04）
//
//   A 图谱定义   kind/form/title/panels/layout/series  → 进 spec_digest，进 P7
//   B 结果追溯   trace                                  → 进 spec_digest，进 P7
//   C 运行时事实 runtime（display_facts）/theme_id       → **不进** spec_digest
//
// 分区的理由只有一个但很硬：`display_facts` 随视口变化（每次缩放都重采样），
// 若它进摘要，同一张逻辑图缩放一次就产生新摘要，P7 重载必然判
// `spec_digest_mismatch` —— 重建功能在第一次交互后永久失效。
//
// ## 校验是纯函数
//
// `validate_spec(header, payload)` 返回 `vector<PlotDiagnostic>`，不抛异常、
// 不碰全局状态。照 P5 `ResultAssembler::validate()` 的做法：纯函数才测得动
// （F-55 的六种非法输出就是靠这一点逐条构造的）。
//
// **不校验 `spec_id` 非空**：设计 §3.2 把它定为"编程错误，`kInvalidSpec`"，
// 那是 Builder 的断言（S2），不是可降级的运行时诊断；为它编一个新诊断码
// 会破坏 §4.3 的"码表 − 情形 = 5 条子码"恒等式。

#pragma once

#include "dva/domain/Axis.h"
#include "dva/domain/Diagnostic.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace dva {
namespace domain {

// ---------------------------------------------------------------- 枚举

/// 业务身份（16 + 兜底）。**不决定用哪个渲染器**——那是 `RenderForm` 的事。
enum class PlotKind : std::uint8_t {
    kTimeSeries = 0,
    kBode,
    kEnvelope,
    kOrderSpectrum,
    kOrderTrack,
    kOrderRpm,
    kFreqRpm,
    kFreqTime,
    kWaterfall,
    kPolar,
    kOrbit,
    kDecomposition,
    kMorphology,
    kLttb,
    kFeature,
    kTrend,
    kOther,
};

/// 渲染形态（6 种）。渲染器按它注册，不按 `PlotKind`。
enum class RenderForm : std::uint8_t {
    kLine = 0,
    kMultiPanelLine,
    kHeatmap,
    kPolar,
    kParametric,
    kBar,
};

/// 系列角色（7 值）。与 `RenderForm` 的兼容矩阵见 `role_allowed()`。
enum class SeriesRole : std::uint8_t {
    kLine = 0,
    kBand,
    kHeat,
    kMatrix,
    kBar,
    kParametric,
    kPhase, ///< 相位：值域必须整体落在 [-180,180] 或 [0,360] 之一（I-7）
};

/// Y 轴的**物理量种类**（仅 Y 轴用）。X 轴填 `kDimensionless`（不使用）。
///
/// 为什么 Y 轴不用 `AxisSpec`：`AxisSpec` 回答"坐标怎么生成"，而 Y 轴的坐标
/// 就是数据本身。它需要的是"这是什么物理量"（审查 P6-R02）。
enum class AxisValueKind : std::uint8_t {
    kAmplitude = 0,
    kPhase,
    kScalar,
    kRpm,
    kDimensionless,
};

/// 诊断发生阶段（设计 §4.3 的"阶段"列）。
enum class DiagStage : std::uint8_t { kBuild = 0, kSample, kRender, kExport };

/// 显示采样策略（请求）。
enum class DisplayMode : std::uint8_t { kFull = 0, kMinMaxBucket, kLttb, kStride };

/// 标记类型。`kCursor` 刻意不在这里——它每帧都变，属于交互状态，不进 Header。
enum class MarkerType : std::uint8_t { kThresholdH = 0, kThresholdV, kPoint, kBand };

// ---------------------------------------------------------------- 值对象

struct GridLayout
{
    std::uint8_t rows = 1;
    std::uint8_t cols = 1;
};

/// 视口（数据坐标）。**定义在 domain 而不是 ui**：`DisplayFacts`（C 区）要用它，
/// 而 C 区在 domain。S2 的 `IPlotHost.h` 用 `using domain::PlotViewport;` 引入，
/// 不复制第二份（那是 R3 知识重复）。
struct PlotViewport
{
    double x_min = 0.0;
    double x_max = 0.0;
    double y_min = 0.0;
    double y_max = 0.0;
    bool valid = false;
};

struct AxisPresentation
{
    std::string label; ///< "频率" / "幅值" / "相位"
    std::string unit; ///< "Hz" / "dB" / "deg" / "g" / ""（无量纲）
    AxisValueKind value_kind = AxisValueKind::kAmplitude; ///< X 轴填 kDimensionless
    bool log_scale = false; ///< **只允许 X 轴的 frequency 打开**
    std::uint32_t decimals = 0; ///< 0 = 自动
};

struct SeriesStyle
{
    std::uint8_t color_slot = 0; ///< 0…7
    std::uint8_t line_width = 1; ///< 1 = 常规
    bool symbol_auto = false; ///< >2000 点时渲染器必须忽略它
};

struct DisplayPolicy
{
    DisplayMode mode = DisplayMode::kFull; ///< 采样策略**请求**（不是事实）
};

struct SeriesSpec
{
    std::string label;
    SeriesRole role = SeriesRole::kLine;
    /// 该系列自己的单位。**必须等于所属 `y_axes[y_axis].unit`**（I-9）。
    std::string unit;
    std::uint8_t y_axis = 0; ///< 0 = 左，1 = 右（首批只有 1 个 y 轴）
    SeriesStyle style;
    DisplayPolicy display;
};

struct MarkerSpec
{
    MarkerType type = MarkerType::kThresholdH;
    double value = 0.0; ///< 阈值位置；`kBand` 时是起点
    double value_end = 0.0; ///< `kBand` 的终点，其余类型忽略
    std::string label;
};

struct PanelSpec
{
    std::string title;
    /// **直接复用 domain 的 `AxisSpec`**，不复制字段（设计 §2.4 禁令）。
    AxisSpec x_axis;
    AxisPresentation x_pres;
    /// 1 个（左）或 2 个（左右）。首批没有 2 个 y 轴的用例（Q1 裁决后伯德图改双面板）。
    std::vector<AxisPresentation> y_axes;
    /// 指向 `PlotPayload::series` 的下标；面板不拥有系列。
    std::vector<std::size_t> series_index;
    std::vector<MarkerSpec> markers;
    bool legend = true;
};

/// P6 自己的诊断（与上游 `Diagnostic` **分开**，不合并、不改写上游的）。
///
/// 上游 `Diagnostic` 只有 `code/message/truncated/missing`，**没有级别**；
/// 而 §4.3 有一列"可降级（是/否）"——那是产品行为契约，没有级别就无从机验。
struct PlotDiagnostic
{
    std::string code; ///< 稳定码（§4.3 表）
    DiagLevel level = DiagLevel::kWarn;
    DiagStage stage = DiagStage::kBuild;
    std::string subject; ///< 关联对象："series[3]" / "panel[0]" / "output:phase_deg"
    std::string detail; ///< 自由文本，**不参与任何判据**
};

/// 输入区间引用（与 `application::InputRange` 同形但**不同层**，不合并）。
struct PlotRangeRef
{
    double start = 0.0;
    double length = 0.0;
    std::string unit;
};

/// 追溯块——「图能解释自己」的唯一载体（设计 §3.6）。
struct PlotTrace
{
    /// 分析结果的追溯锚点。**`result_id == 0` 只在 `channel_ref` 有效时允许**（I-11）。
    std::uint64_t result_id = 0;

    /// 源信号图的追溯（Q7）：没有分析结果时，锚点是「通道 + 文件指纹」。
    struct ChannelAnchor
    {
        std::uint64_t test_run_id = 0;
        std::uint64_t channel_id = 0;
        std::string input_fingerprint; ///< 与 `AnalysisResult` 同一算法
        bool valid() const { return test_run_id != 0 && !input_fingerprint.empty(); }
    } channel_ref;

    std::uint64_t task_id = 0;
    std::string op_id;
    std::string op_version;
    std::string engine_id;
    std::string engine_version;
    std::string parameters_digest;
    std::string input_fingerprint;
    std::vector<PlotRangeRef> ranges;
    QualityLevel quality = QualityLevel::kExperimental;
    std::string quality_note;
    /// 上游诊断，**原样保留、不合并、不改写**。
    std::vector<Diagnostic> diagnostics;
    /// P6 自己产生的。
    std::vector<PlotDiagnostic> plot_diagnostics;
    std::int64_t produced_unix_ms = 0;
};

/// 显示事实（C 区）。**不进 `spec_digest`**。
struct DisplayFacts
{
    /// **源序列总点数**（不是视口内的）——报成视口内会让用户以为数据只有那么点。
    std::uint64_t source_points = 0;
    /// **实际交给绘制引擎的点数**（采样器之后可能还有二次简化，必须回写）。
    std::uint64_t display_points = 0;
    DisplayMode applied = DisplayMode::kFull;
    bool recomputed_for_viewport = false;
    PlotViewport viewport;
};

/// 每系列一项，与 `header.series` 一一对应（C 区）。
struct PlotRuntimeFacts
{
    DisplayFacts display;
    /// 源数据是否完整驻留（缩略图 / 部分释放时为 false）。
    bool source_complete = true;
};

/// 图谱规格的**可序列化部分**（A 区 + B 区 + C 区）。
struct PlotSpecHeader
{
    // ---- A 区：图谱定义 ----
    std::string spec_id; ///< `<result_id>:<output_role>`；空 = 编程错误（Builder 断言）
    PlotKind kind = PlotKind::kOther;
    RenderForm form = RenderForm::kLine;
    std::string title;
    std::string subtitle; ///< 文件/通道/区间摘要（**不是原始路径**）
    std::vector<PanelSpec> panels;
    GridLayout layout;
    std::vector<SeriesSpec> series; ///< 元数据，不含 `display_facts`

    // ---- B 区：结果追溯 ----
    PlotTrace trace;

    // ---- C 区：运行时事实（**不进 spec_digest**）----
    std::vector<PlotRuntimeFacts> runtime; ///< 可空（离屏导出/纯数据测试不需要）
    std::string theme_id;
};

/// 一个系列的**视图**（不拥有数据）。
struct SeriesData
{
    const double *y = nullptr; ///< 非拥有
    std::size_t count = 0;
    const double *x = nullptr; ///< nullptr = 由 `x_axis` 隐式推导（§3.3 规则 2）
    const std::uint64_t *src_index = nullptr; ///< 显示采样时给出源索引；全量时 nullptr
    /// 保活令牌，**不透明**：domain 不认识上层类型，只保证"令牌活着，指针就有效"。
    std::shared_ptr<const void> keep_alive;
};

/// 二维矩阵载荷（热力图，ADR-0035）。
///
/// **为什么必须单独一块**：`PlotPayload` 原来只有一维 `series`，而热力图的
/// z 是一个 `rows × cols` 矩阵。用"每个行当一个 series"去凑会丢掉
/// `row_axis`/`col_axis` 的语义（谁是频率、谁是转速），而这正是旧系统
/// "热力图轴反了"那一类错误的来源。
struct MatrixData
{
    const double *z = nullptr; ///< 行优先，长度 rows*cols
    std::uint32_t rows = 0;
    std::uint32_t cols = 0;
    const double *x = nullptr; ///< 列轴（长度 cols），nullptr = 用下标
    const double *y = nullptr; ///< 行轴（长度 rows），nullptr = 用下标
    std::shared_ptr<const void> keep_alive;
};

struct PlotPayload
{
    /// 与 `header.series` 一一对应（数量必须相等，I-1）。
    std::vector<SeriesData> series;
    /// 热力图的矩阵。`form == kHeatmap` 时**必须**有效（I-12）。
    MatrixData matrix;
    /// 少数需要显式 x 的情形（阶次、转速）——由 Builder 填，视图指过来。
    std::vector<double> owned_x;
    std::vector<std::uint64_t> owned_index;
};

// ---------------------------------------------------------------- 判据

/// `SeriesRole × RenderForm` 兼容矩阵（设计 §3.7.1）。**这是判据，不是说明**。
bool role_allowed(SeriesRole role, RenderForm form);

/// 校验 Header + Payload 的不变量（I-1…I-7、I-9…I-11）。
///
/// 返回的每条诊断都带稳定码（§4.3）与级别；`level == kError` 表示**拒绝渲染**。
/// 合法空序列（I-3a）返回 **info 级** `empty_series`，不是错误——画空坐标系是
/// 有意义的。
///
/// **不含 I-8（`spec_digest`）**：它要规范化序列化，S2 才有。
std::vector<PlotDiagnostic> validate_spec(const PlotSpecHeader &header, const PlotPayload &payload);

} // namespace domain
} // namespace dva
