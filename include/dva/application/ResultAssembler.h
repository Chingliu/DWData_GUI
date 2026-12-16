// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// M11 结果组装（P5-S2-06，对应 §10.11、F-18/F-19/F-20/F-55、AUDIT-B2）
//
// ## 它为什么存在（AUDIT-B2）
//
// v2.2 的派发路径是"M10 的**未验证** `Candidate` 直接 `stage`"。八项校验
// （形状 / 单位 / 轴 / NaN / 质量 / 区间一致性）是"结果元数据不撒谎"的唯一
// 机器保证；跳过它，F-18/F-19/F-20/F-55 四条断言**全部失去被测对象**——
// 它们会照常通过，因为没有任何东西产生"被拒"的样本。
// 所以 S2 的派发路径固定为四段：
//
//     M10 执行  →  M11 校验组装  →  stage（暂存）  →  commit_terminal（仲裁+发布）
//
// 四段各自失败的表现不同，混在一起就分不清"算错了"和"记账错了"。
//
// ## 两条"自己校自己"的假账
//
// ⑧ 区间一致性：`analysed_count` 必须等于**实际喂入点数**，而喂入点数只能来自
//    M10 的实测（`Candidate.fed_counts`，FIX-13c）。v2.2 两边都取请求值 →
//    永远相等 → 断言永远通过。F-20 就是拿这个当靶子。
//
// ⑥ 质量：引擎**声明**的等级不可信（F-19：引擎说 EXACT，实际降采样了 2×）。
//    结果质量 = min(声明, 事实推导, 各输出声明)，**只能被下调，不能抬高**。
//    v2.2 的 `quality: o.quality` 还多一个 bug：`o` 是循环变量，出循环后
//    只剩最后一路——多输出时"最弱"变成"最后一个"。
//
// ## 为什么 `validate()` 是纯函数
//
// F-55 要逐个构造 6 种非法输出并断言 `reason` **逐值可区分**。若校验与
// stage/commit 揉在一起，每个用例都得先把任务推到 Running、算好账本、
// 再检查"没发布"——环境噪声比被测行为还大。纯函数版本让 6 个用例各 3 行。

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "dva/application/ExecutionBackend.h"
#include "dva/application/Result.h"
#include "dva/application/TaskManager.h"
#include "dva/application/Types.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DiagnosticsSink.h"
#include "dva/application/ports/IdSource.h"
#include "dva/application/ports/OpCatalog.h"
#include "dva/domain/AnalysisTask.h"

namespace dva {
namespace application {

/// NaN/Inf 处置策略（§10.11 第 ⑤ 项）。
///
/// P4 的 `OpSpecView` **没有**这个字段（全仓 grep 零命中），所以按 A.7.9
/// 由 P5 定义——"P4 缺的类型 P5 可以定义，P4 有的不许重定义"。
///
/// 默认 `kReject`：把含 NaN 的结果当成功发布出去，用户看到的是"算完了"，
/// 而数值全是空洞——这是"静默错误"里最难自查的一类。要放行必须在目录里
/// **显式**声明，那时会留一条 `nan_inf_present` 诊断。
enum class NanInfPolicy : std::uint8_t {
    kReject = 0,
    kAllow = 1,
};

const char *to_string(NanInfPolicy policy) noexcept;

/// M11 的拒绝（§10.11 的 `OutputInvalid{reason}`）。`reason` 是稳定短码，
/// F-55 要求逐值可区分：`output_count` / `shape_mismatch` / `dims_overflow` /
/// `count_dims` / `unit_missing` / `axis_kind` / `nan_inf` / `quality_inflated` /
/// `input_range_mismatch`。
struct OutputInvalid
{
    std::string reason;
    std::string detail;
};

/// 组装上下文（§10.11 的 `ctx`）。**只装事实，不装判断**：
/// 质量推导的输入是"降采样了几倍 / 有没有截断"，不是"所以应该是什么等级"。
struct ValidationContext
{
    // 身份
    TaskId tid = 0;
    TestRunId test_run_id = 0;
    ChannelId channel_id = 0;
    std::string input_source;
    std::string input_fingerprint = "nohash";

    // 业务归属（设计 §6.2 / D-15 / D-16）
    //
    // **提交时冻结**，不从 UI 或 Store 的"当前项目"读。三个字段一起才成立：
    // 稳定 ID 是身份，名称快照让改名后的历史仍显示旧名，快照主键指向不可变配置。
    // 全空 = 历史/导入行（结果里如实留空，显示 `Legacy/Unknown`）。
    std::string test_item_id;
    std::string test_item_name;
    std::string test_item_snapshot_id;
    std::string actor_id;

    // 输入区间（来自 M5）
    std::vector<InputRange> ranges;

    // 算子与引擎
    OperatorId op_id;
    std::string op_version;
    ParameterSet parameters;
    std::string engine_id;
    std::string engine_version;

    /// 结果缓存键（S2）：从 `AnalysisRequest` 一路搬过来，组装时写进结果。
    std::string cache_key;

    // 环境
    std::string app_version;
    std::string platform;
    std::string arch;

    // 输出契约
    std::uint32_t expected_output_count = 0;
    /// `engine.plan` 给出的每路元素数。`0` = 未声明（此时不查形状，但留诊断）。
    std::vector<std::uint64_t> plan_elements;
    /// 每路输出的**单位**，来自目录（G12 落地后由 `apply_catalog_units()` 填）。
    ///
    /// 为什么单位不由 M10 填：ABI 的 `dva_value` **没有单位通道**（P4 只传连续
    /// F64 数组），引擎根本不"说"单位。所以单位只能来自目录，而 M11 校验的
    /// 对象也就只能是"**目录有没有声明**"——不能假装在校验"引擎有没有撒谎"。
    ///
    /// 三种合法状态（与 `ports/OpCatalog.h` 的 `OutputUnit` 一一对应）：
    /// - 非空串 = 有单位；空串 = **声明为无量纲/不适用**；
    /// - `unit_unknown[i] == 1` = 目录明确说"量纲未定"（放行 + 留诊断）；
    /// - **下标越界 = 目录没声明** → `unit_missing`（不是猜一个默认值）。
    ///
    /// 判据从"字符串非空"改成"下标存在"是 G12 的核心修正：旧写法把
    /// "无量纲"和"没声明"压成同一个空串，于是 `_rows`/`_cols` 这类输出
    /// 永远过不了校验，而真正的"没声明"又没人能识别。
    std::vector<std::string> output_units;
    /// 每路输出的**名字**，来自目录（T-APP-043）。与 `output_units` 同长、同序。
    ///
    /// 为什么需要名字：`ExecutionBackend` 只有"写了多少"这一维事实
    /// （`dims = {written}`），矩阵输出的真形状在引擎按目录契约写的
    /// `<name>_rows` / `<name>_cols` 标量里——按名字才能配对。**不填**（空、或
    /// 与输出数不等）时形状回填整体跳过，行为与 T-APP-043 之前一致：
    /// 既有测试 fixture 直接构造 ctx、不带名字，语义不变。
    std::vector<std::string> output_names;
    /// 与 `output_units` 等长的"量纲未定"标志（1 = 目录声明未定）。
    std::vector<std::uint8_t> unit_unknown;
    std::vector<domain::AxisSpec> output_axes;
    NanInfPolicy nan_policy = NanInfPolicy::kReject;

    // 质量事实（F-19 的判据来源）
    QualityLevel engine_declared_quality = QualityLevel::kExperimental;
    std::uint32_t downsample_factor = 1;
    bool truncated = false;
    bool backend_degraded = false;

    // 诊断与时间
    std::vector<Diagnostic> diagnostics;
    std::int64_t started_unix_ms = 0;
    std::int64_t finished_unix_ms = 0;
    std::uint64_t plan_peak_bytes = 0;
    std::uint64_t rss_peak_bytes = 0;
};

/// 把目录的输出单位声明填进 `ctx`（**G12 的接线点**，T-APP-011）。
///
/// 返回 false 表示"目录声明的路数与 `ctx.expected_output_count` 不一致"——
/// 调用方必须**拒绝这个任务**，不能带着半套单位去装配：那会让 `unit_missing`
/// 在运行期随机出现在某一路输出上，而根因在目录与任务的契约不匹配。
///
/// 为什么单独一个函数而不是让调用方自己拷：三件事必须同时发生，漏一件就出错——
/// ①`output_units` 与 `unit_unknown` 等长（否则下标对不齐）；
/// ②`unknown` 的项把 unit 清空（不能把 note 当单位）；
/// ③路数校验（见上）。把它写成一处，测试只需构造一个 `CatalogEntry`。
bool apply_catalog_units(ValidationContext &ctx, const std::vector<OutputUnit> &outputs);

struct ValidationOutcome
{
    bool ok = false;
    AnalysisResult result;
    OutputInvalid invalid;
};

/// 四段走到哪一段（F-55 ⑦ 的断言对象："任何一项失败都不得产生可发布结果"）。
enum class AssembleStage : std::uint8_t {
    kExec = 0, // 停在 M10
    kValidate = 1, // 停在 M11
    kStage = 2, // 停在 stage
    kCommit = 3, // 走完 commit
};

const char *to_string(AssembleStage stage) noexcept;

struct AssembleOutcome
{
    bool ok = false;
    AssembleStage reached = AssembleStage::kExec;
    ResultId result_id = 0;
    TaskState terminal = TaskState::kCreated;
    std::string reason; // 终态原因（稳定码）

    ExecutionFailure exec_failure; // reached == kExec 时有效
    OutputInvalid invalid; // reached == kValidate 时有效
    std::string stage_error; // reached == kStage 时有效（"resource_exhausted" 等）
};

class ResultAssembler
{
public:
    /// `clock` 用于 `elapsed_ms` 与结果时间戳；`ids` 是 result 号来源（P7-A2.5）；
    /// `diag` 可空。
    ///
    /// `ids` 在 `diag` **之前**、且没有默认值，是有意的：旧签名第 4 个参数是
    /// `IDiagnosticsSink *`，把 id 源插到它前面会让所有旧调用点**编不过**
    /// （`nullptr` 绑不到引用），而不是悄悄把 `nullptr` 当成"没有 id 源"。
    /// 这条改动就是靠编译器把 33 个调用点全部找出来的。
    ResultAssembler(ExecutionBackend &backend, TaskManager &tasks, IClock &clock,
                    IResultIdSource &ids, IDiagnosticsSink *diag = nullptr);

    /// M11 本体：校验 + 组装。**纯函数**（不 stage、不 commit、不碰账本）。
    ValidationOutcome validate(const Candidate &cand, const ValidationContext &ctx) const;

    /// 四段：M10 → M11 → stage → commit_terminal。
    ///
    /// 任一段失败都提交 `kFailed` + 稳定原因，**绝不**产生可发布结果
    /// （F-55 ⑦）。`kFailed` 是合法终态转换：`Running --kExecutionFailed--> Failed`。
    /// `ctx` **按值传**：组装器在 M10 执行前后用注入的墙上时钟补
    /// `started_unix_ms` / `finished_unix_ms`，调用方的上下文保持不变。
    /// 以前用 const 引用又没人写这两个字段，落库结果的时间恒为 0。
    AssembleOutcome run(const ExecutionTask &task, const domain::OpSpecView &spec,
                        ValidationContext ctx,
                        const std::vector<std::uint64_t> &output_elements = {});

    /// result 号由**注入的** `IResultIdSource` 发（P7-A2.5 / Q-14 A 方案）。
    ///
    /// ## 旧前置条件已消失，换成一个新的
    ///
    /// 旧版这里写着"同一进程内只能存在一个装配器"——因为 `next_result_id_` 是
    /// **实例状态**，两个实例各从 1 开始编号，后写的同号结果会在 `IResultStore`
    /// 里静默覆盖先写的（P5-S2-08 的 SC-04a④ 第一次就是被这个绊倒的）。
    ///
    /// 计数器删掉之后，那条前置条件**不再需要**：装配器可以有多个，只要它们
    /// 共用一个 id 源。新的前置条件因此变成——**`ids` 必须是同一个对象**
    /// （生产里是 `SqliteIdSource`，测试里是一个共享的 `InMemoryIdSource`）。
    /// 给两个装配器各造一个 `InMemoryIdSource`，撞号会原样回来：这类错误
    /// 编译器管不了，只能靠装配处只造一份。

private:
    ExecutionBackend &backend_;
    TaskManager &tasks_;
    IClock &clock_;
    IResultIdSource &ids_;
    IDiagnosticsSink *diag_ = nullptr;
};

/// 质量等级排序：数值越大越**不可信**（`kExact` = 0 最好）。
std::uint8_t quality_rank(QualityLevel level) noexcept;

/// 取两个等级里**更弱**的那个（更不可信的那个）。
QualityLevel weaker(QualityLevel a, QualityLevel b) noexcept;

} // namespace application
} // namespace dva
