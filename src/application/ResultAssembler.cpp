// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// M11 结果组装实现（P5-S2-06）。

#include "dva/application/ResultAssembler.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <utility>

namespace dva {
namespace application {

const char *to_string(NanInfPolicy policy) noexcept
{
    switch (policy) {
    case NanInfPolicy::kReject:
        return "reject";
    case NanInfPolicy::kAllow:
        return "allow";
    }
    return "reject";
}

const char *to_string(AssembleStage stage) noexcept
{
    switch (stage) {
    case AssembleStage::kExec:
        return "exec";
    case AssembleStage::kValidate:
        return "validate";
    case AssembleStage::kStage:
        return "stage";
    case AssembleStage::kCommit:
        return "commit";
    }
    return "exec";
}

namespace {

/// `CommitOutcome` → 稳定短码。
///
/// 为什么不能统一成 `commit_rejected`：`CommitOutcome` 的四个值对应四种
/// **完全不同的**处置。`kAlreadyTerminal` 是"别人先到终态了"（正常的仲裁，
/// 不是缺陷）；`kIllegalTransition` 里最常见的一种是**调用方忘了把任务推到
/// Running**（`Queued --kExecutionSucceeded-->` 不合法）；`kNotValidated` 是
/// "stage 的产物没通过校验"。把三者压成一句话，排查时只能靠重跑加打印——
/// 这与 F-55 反对的"六种原因不可区分"是同一类问题。
const char *commit_reason(CommitOutcome kind) noexcept
{
    switch (kind) {
    case CommitOutcome::kCommitted:
        return "ok";
    case CommitOutcome::kAlreadyTerminal:
        return "commit_already_terminal";
    case CommitOutcome::kIllegalTransition:
        return "commit_illegal_transition";
    case CommitOutcome::kNotValidated:
        return "commit_not_validated";
    }
    return "commit_rejected";
}

} // namespace

std::uint8_t quality_rank(QualityLevel level) noexcept
{
    switch (level) {
    case QualityLevel::kExact:
        return 0;
    case QualityLevel::kTolerated:
        return 1;
    case QualityLevel::kDegraded:
        return 2;
    case QualityLevel::kExperimental:
        return 3;
    }
    return 3;
}

QualityLevel weaker(QualityLevel a, QualityLevel b) noexcept
{
    return (quality_rank(a) >= quality_rank(b)) ? a : b;
}

namespace {

/// 由**事实**推导质量上限（F-19）。引擎声明多少都不算数：
/// 声明 EXACT 而实际降采样 2× 时，结果必须是 DEGRADED。
QualityLevel quality_from_facts(const ValidationContext &ctx)
{
    QualityLevel q = QualityLevel::kExact;
    if (ctx.downsample_factor > 1) {
        // 降采样丢掉了原始采样点，"精确"不再成立；但它仍然是**确定性**的
        // 重采样，不是"实验性"，所以封顶 DEGRADED 而不是 EXPERIMENTAL。
        q = weaker(q, QualityLevel::kDegraded);
    }
    if (ctx.truncated) {
        // 只分析了一部分：数值本身可信，但"这次分析代表整段数据"不成立。
        q = weaker(q, QualityLevel::kDegraded);
    }
    if (ctx.backend_degraded) {
        q = weaker(q, QualityLevel::kDegraded);
    }
    return q;
}

/// `dims` 乘积，溢出即失败（§10.11 第 ③ 项）。
bool dims_product(const std::vector<std::uint64_t> &dims, std::uint64_t *out)
{
    std::uint64_t p = 1;
    for (std::uint64_t d : dims) {
        if (d != 0 && p > std::numeric_limits<std::uint64_t>::max() / d) {
            return false;
        }
        p *= d;
    }
    *out = p;
    return true;
}

bool axis_kind_valid(const domain::AxisSpec &axis)
{
    switch (axis.kind) {
    case domain::AxisSpec::Kind::none:
        return true;
    case domain::AxisSpec::Kind::uniform_time:
        // fs <= 0 或非有限值会让 `index / fs` 变成 Inf/NaN——旧系统"阶次轴 Inf"
        // 就是这一类静默错误，所以"kind 对了"不等于"轴有效"。
        return std::isfinite(axis.uniform.sample_rate_hz) && axis.uniform.sample_rate_hz > 0.0;
    case domain::AxisSpec::Kind::timestamped:
    case domain::AxisSpec::Kind::order:
    case domain::AxisSpec::Kind::angle:
        return true;
    case domain::AxisSpec::Kind::frequency:
        // Δf 与 bins **不互为冗余**（单边谱只取一半 bins，Δf 恒为 fs/n_fft），
        // 所以两个都要各自合法：bins == 0 表示"一个点都没有"，Δf <= 0 表示
        // "刻度不可计算"——后者会让横坐标除零。
        // `f_max >= f_min`（不是 `>`）：只有 DC 一个 bin 的谱是合法输出。
        return std::isfinite(axis.freq.f_min_hz) && std::isfinite(axis.freq.f_max_hz)
                && axis.freq.f_max_hz >= axis.freq.f_min_hz && axis.freq.bins >= 1
                && std::isfinite(axis.freq.resolution_hz) && axis.freq.resolution_hz > 0.0;
    case domain::AxisSpec::Kind::rpm:
        // `rpm_max >= rpm_min`：定转速族（`timefreq.order_rpm`）的转速轴只有
        // 一个值，min == max 是正常形态，不能用 `>` 把它判成非法。
        // 但 `rpm_max > 0` 必须成立：转速全 0 正是旧系统"变转速窗体转速填充循环
        // 被注释"的症状，那种图上有一条压在横轴上的曲线却"看起来有数据"。
        return std::isfinite(axis.rpm.rpm_min) && std::isfinite(axis.rpm.rpm_max)
                && axis.rpm.rpm_max >= axis.rpm.rpm_min && axis.rpm.bins >= 1
                && axis.rpm.rpm_max > 0.0;
    }
    // 枚举值越界（例如反序列化出来的 99）：不认识就当非法，不猜。
    return false;
}

std::size_t count_nan(const std::vector<double> &data)
{
    std::size_t n = 0;
    for (double v : data) {
        if (std::isnan(v)) {
            ++n;
        }
    }
    return n;
}

std::size_t count_inf(const std::vector<double> &data)
{
    std::size_t n = 0;
    for (double v : data) {
        if (std::isinf(v)) {
            ++n;
        }
    }
    return n;
}

OutputInvalid invalid(const char *reason, std::string detail)
{
    OutputInvalid v;
    v.reason = reason;
    v.detail = std::move(detail);
    return v;
}

} // namespace

ResultAssembler::ResultAssembler(ExecutionBackend &backend, TaskManager &tasks, IClock &clock,
                                 IResultIdSource &ids, IDiagnosticsSink *diag)
    : backend_(backend), tasks_(tasks), clock_(clock), ids_(ids), diag_(diag)
{
}

// ---------------------------------------------------------------- G12 接线

bool apply_catalog_units(ValidationContext &ctx, const std::vector<OutputUnit> &outputs)
{
    if (outputs.size() != ctx.expected_output_count) {
        return false;
    }
    ctx.output_units.assign(outputs.size(), std::string());
    ctx.unit_unknown.assign(outputs.size(), std::uint8_t{ 0 });
    for (std::size_t i = 0; i < outputs.size(); ++i) {
        if (outputs[i].unknown) {
            // 目录承认"量纲未定"：单位留空，但打上标志，装配时放行 + 留诊断。
            ctx.unit_unknown[i] = 1;
        } else {
            ctx.output_units[i] = outputs[i].unit;
        }
    }
    return true;
}

// ---------------------------------------------------------------- M11 本体

ValidationOutcome ResultAssembler::validate(const Candidate &cand,
                                            const ValidationContext &ctx) const
{
    ValidationOutcome out;

    // ---- ① 输出个数 ----
    if (cand.outputs.size() != ctx.expected_output_count) {
        out.invalid =
                invalid("output_count",
                        "目录要求 " + std::to_string(ctx.expected_output_count) + " 路输出，实际 "
                                + std::to_string(cand.outputs.size()) + " 路");
        return out;
    }

    // 事实推导的质量上限。⑥ 与 ⑧ 都用它，所以只算一次。
    const QualityLevel fact_cap = quality_from_facts(ctx);

    // 结果级质量：从"最精确"开始，逐个与每路输出取更弱者。
    QualityLevel result_quality = QualityLevel::kExact;

    // 输出的单位/轴以**目录契约**为准（ABI 没有单位通道，见头文件）。
    // 拷一份再盖，`cand` 是 const——而且结果里必须带盖章后的值，
    // 否则"校验通过了"与"发布出去的东西"不是同一份数据。
    std::vector<OutputDesc> stamped = cand.outputs;

    for (std::size_t i = 0; i < stamped.size(); ++i) {
        OutputDesc &o = stamped[i];
        const std::string where = "output[" + std::to_string(i) + "]";

        // 目录声明优先；目录没声明时退回候选自带的值（M10 一般不带）。
        //
        // 三种状态分开处理（G12）：声明了单位 / **声明为无量纲**（空串）/
        // **声明为量纲未定**（`unit_unknown`，放行但必须留痕）。
        const bool declared = i < ctx.output_units.size();
        const bool unknown = i < ctx.unit_unknown.size() && ctx.unit_unknown[i] != 0;
        if (unknown) {
            o.unit.clear();
            o.unit_unknown = true; // 让下游能区分"无量纲"与"未定"，不必猜
            if (diag_ != nullptr) {
                diag_->note(ctx.op_id.c_str(), "unit_unknown",
                            (where + " 目录声明量纲未定，图上不得显示单位").c_str(), 0,
                            DiagLevel::kWarn);
            }
        } else if (declared) {
            o.unit_unknown = false;
            const std::string &unit = ctx.output_units[i];
            if (!unit.empty() && !o.unit.empty() && o.unit != unit) {
                // 引擎与目录说的不一样。不失败（引擎本就不该说），但要留痕。
                if (diag_ != nullptr) {
                    diag_->note(ctx.op_id.c_str(), "unit_overridden",
                                (where + " 引擎说 " + o.unit + "，目录说 " + unit).c_str(), 0,
                                DiagLevel::kWarn);
                }
            }
            o.unit = unit; // 空串也照盖：那是"目录声明为无量纲"，不是"没说"
        }
        if (i < ctx.output_axes.size()) {
            o.axis = ctx.output_axes[i];
        }
    }

    // ---- 形状回填（T-APP-043，兑现 ExecutionBackend 注释里欠着的"由 M11 对账"）----
    //
    // M10 只有"写了多少"这一维事实（`dims = {written}`）。矩阵输出的真形状在引擎
    // 按目录契约写的 `<name>_rows` / `<name>_cols` 标量里（add_matrix 一槽数据 +
    // 两槽标量，与目录输出顺序一致）。不回填的后果：`PlotSpecBuilder` 的
    // `expand:"rows"`（decomp 三算子）把 k×n 扁平矩阵当 1 条序列，横轴长度不符，
    // 离线 EMD/EEMD/VMD 每个面板都是"数据长度不一致，无法绘制"。
    //
    // 回填之后，下面 ③ 的 `dims_product == count` 才从"恒真自证"变成真校验：
    // 引擎标量与载荷不一致的结果在这里被 `count_dims` 拒掉。
    //
    // `ctx.output_names` 未填（长度不符，如直接构造 ctx 的测试 fixture）时整体
    // 跳过——按名字配对是唯一的判别依据，没有名字就不能猜形状。
    if (stamped.size() == ctx.output_names.size()) {
        std::map<std::string, std::size_t> by_name;
        for (std::size_t i = 0; i < ctx.output_names.size(); ++i) {
            by_name[ctx.output_names[i]] = i;
        }
        for (std::size_t i = 0; i < stamped.size(); ++i) {
            OutputDesc &o = stamped[i];
            if (o.dims.size() != 1) {
                continue; // 已是二维（外部构造的候选）不动；回填只针对 M10 的一维事实
            }
            const auto rows_it = by_name.find(ctx.output_names[i] + "_rows");
            const auto cols_it = by_name.find(ctx.output_names[i] + "_cols");
            if (rows_it == by_name.end() || cols_it == by_name.end()) {
                continue; // 不是矩阵输出（向量/标量/文本没有配对标量）
            }
            const OutputDesc &rows_out = stamped[rows_it->second];
            const OutputDesc &cols_out = stamped[cols_it->second];
            if (rows_out.data.size() != 1 || cols_out.data.size() != 1) {
                continue; // 引擎没写形状标量：无从回填，保持一维（诚实于既有事实）
            }
            const double rv = rows_out.data[0];
            const double cv = cols_out.data[0];
            const bool integral = std::isfinite(rv) && std::isfinite(cv) && rv == std::floor(rv)
                    && cv == std::floor(cv) && rv >= 0.0 && cv >= 0.0;
            if (!integral) {
                out.invalid = invalid("count_dims",
                                      "output[" + std::to_string(i) + "] 的形状标量 "
                                              + ctx.output_names[i] + "_rows/_cols = ("
                                              + std::to_string(rv) + ", " + std::to_string(cv)
                                              + ") 不是合法的维数");
                return out;
            }
            o.dims = { static_cast<std::uint64_t>(rv), static_cast<std::uint64_t>(cv) };
        }
    }

    for (std::size_t i = 0; i < stamped.size(); ++i) {
        const OutputDesc &o = stamped[i];
        const std::string where = "output[" + std::to_string(i) + "]";

        // ---- ② 形状与元素数一致 ----
        //
        // **载荷长度才是事实**（`data.size()`），不是 `element_count()`——
        // 后者本身就是 dims 的乘积，拿它去比 dims 等于自己比自己（第一版就是
        // 这么写的，变异测试显示那条断言永远绿）。三个独立事实：
        //   `data.size()`（后端真写了多少） / `dims`（形状怎么说） / `plan`（目录预测多少）。
        const std::uint64_t expect =
                (i < ctx.plan_elements.size()) ? ctx.plan_elements[i] : std::uint64_t{ 0 };
        const std::uint64_t count = static_cast<std::uint64_t>(o.data.size());
        if (expect != 0 && count != expect) {
            out.invalid = invalid("shape_mismatch",
                                  where + " 计划 " + std::to_string(expect) + " 点，实际 "
                                          + std::to_string(count) + " 点");
            return out;
        }

        // ---- ③ 乘法溢出 + 形状与载荷自洽 ----
        std::uint64_t product = 0;
        if (!dims_product(o.dims, &product)) {
            out.invalid = invalid("dims_overflow", where + " 的 dims 乘积溢出 uint64");
            return out;
        }
        if (product != count) {
            out.invalid = invalid("count_dims",
                                  where + " 的 dims 乘积 " + std::to_string(product)
                                          + " 与载荷长度 " + std::to_string(count) + " 不一致");
            return out;
        }

        // ---- ④ 单位与轴 ----
        // 判据是"**目录有没有声明**"，不是"单位字符串空不空"（G12 的核心修正）：
        // 无量纲输出声明的是空串，合法；量纲未定的项带 `unit_unknown` 标志，也合法
        // （前面已留诊断）。只有**下标越界**才是"没声明"。
        // 旧写法 `o.unit.empty()` 会把 `_rows`/`_cols` 这类输出判成 unit_missing，
        // 而把真正的"没声明"与"无量纲"混成同一件事。
        const bool unit_declared = (i < ctx.output_units.size())
                || (i < ctx.unit_unknown.size() && ctx.unit_unknown[i] != 0);
        if (!unit_declared) {
            out.invalid = invalid("unit_missing", where + " 目录没有声明单位");
            return out;
        }
        if (!axis_kind_valid(o.axis)) {
            out.invalid = invalid("axis_kind", where + " 的轴类型非法");
            return out;
        }
        if (o.axis.kind == domain::AxisSpec::Kind::none && diag_ != nullptr) {
            // T-APP-025 未落地时的降级：不是失败，但必须留痕（§10.11 第 ④ 项）。
            // detail 带 where（输出名/序号）：否则三路输出同码时无法区分是哪一路缺轴；
            // 常态降级，级别由 warn 降为 info（`empty_output` 的 detail 本来就有 where）。
            const std::string detail = where + " 没有轴信息";
            diag_->note(ctx.op_id.c_str(), "axis_spec_incomplete", detail.c_str(), 0,
                        DiagLevel::kInfo);
        }

        // ---- ⑤ NaN/Inf 策略 ----
        const std::size_t nan_n = count_nan(o.data);
        const std::size_t inf_n = count_inf(o.data);
        if (ctx.nan_policy == NanInfPolicy::kReject && (nan_n > 0 || inf_n > 0)) {
            out.invalid = invalid("nan_inf",
                                  where + " 含 " + std::to_string(nan_n) + " 个 NaN、"
                                          + std::to_string(inf_n) + " 个 Inf");
            return out;
        }
        if (ctx.nan_policy == NanInfPolicy::kAllow && (nan_n > 0 || inf_n > 0)
            && diag_ != nullptr) {
            diag_->note(ctx.op_id.c_str(), "nan_inf_present",
                        (where + " 含 NaN/Inf（策略允许）").c_str(),
                        static_cast<std::int64_t>(nan_n), DiagLevel::kWarn);
        }

        // ---- ⑥ 质量不高于声明 ----
        //
        // 两个**不同**的问题，别混：
        //   * 这里判的是"**某路输出**有没有吹得比引擎自己的声明还高" → 拒绝；
        //   * 事实（降采样/截断）**不**导致拒绝，它只把**结果级**质量往下压
        //     （见下面 `weaker(result_quality, fact_cap)`）。F-19 要的正是后者：
        //     引擎说 EXACT、实际降采样了，结果必须照常产出，但标成 DEGRADED。
        //     若把 fact_cap 也塞进这条判据，F-19 会变成"降采样就直接失败"——
        //     那是另一种静默：用户拿不到任何结果，还不知道为什么。
        //
        // 符号方向：`quality_rank` **越大越不可信**。所以"声明高于允许"= 声明的
        // 秩**更小**。设计伪代码写的是 `quality_rank(o) > quality_rank(declared)`，
        // 那是因为它假设秩越大越好；本仓的秩定义相反，照抄那个大于号会把
        // "抬高"和"下调"整个反过来（第一版就是这么错的，用例直接抓到）。
        const QualityLevel declared = o.quality.value_or(ctx.engine_declared_quality);
        if (quality_rank(declared) < quality_rank(ctx.engine_declared_quality)) {
            out.invalid = invalid("quality_inflated",
                                  where + " 声明 " + to_string(declared) + "，引擎声明上限 "
                                          + to_string(ctx.engine_declared_quality));
            return out;
        }
        // ★ ⑧（F-55）：取**所有输出**里最弱的那一个，不是最后一个。
        result_quality = weaker(result_quality, declared);

        // ---- ⑦ 诊断截断标志保留 ----
        if (o.data.empty() && diag_ != nullptr) {
            // 常态降级：部分算子的第 4 路 diagnostics 文本输出本就为空（DEV-019），
            // 不是异常。detail 已带 where，无需再改。
            diag_->note(ctx.op_id.c_str(), "empty_output", (where + " 载荷为空").c_str(), 0,
                        DiagLevel::kInfo);
        }
    }

    // 结果质量还要与事实推导取更弱者：引擎声明 EXACT、每路也声明 EXACT，
    // 但降采样了 2× —— F-19 说的正是这个组合。
    result_quality = weaker(result_quality, fact_cap);

    // ---- ⑧ 区间一致性：声明分析点数 == 实际喂入点数 ----
    //
    // ★ 喂入点数只能来自 M10 的实测（FIX-13c）。这里若改成 `ctx.ranges[i].analysed_count`
    //   与自己比，就永远相等——F-20 要防的"静默截断"就此失去唯一防线。
    if (cand.fed_counts.size() != ctx.ranges.size()) {
        out.invalid = invalid("input_range_mismatch",
                              "输入区间 " + std::to_string(ctx.ranges.size()) + " 段，实测喂入 "
                                      + std::to_string(cand.fed_counts.size()) + " 段");
        return out;
    }
    for (std::size_t i = 0; i < ctx.ranges.size(); ++i) {
        const InputRange &r = ctx.ranges[i];
        if (r.analysed_count != cand.fed_counts[i]) {
            out.invalid = invalid("input_range_mismatch",
                                  "第 " + std::to_string(i) + " 段声明分析 "
                                          + std::to_string(r.analysed_count) + " 点，实际喂入 "
                                          + std::to_string(cand.fed_counts[i]) + " 点");
            return out;
        }
        // 内部自洽：`as_requested` 意味着"按请求来"，那 analysed 必须等于 requested_span。
        // 与上一条不重复——这条连"没有 fed_counts 的场景"（例如离线复算）也守得住。
        if (r.decision == "as_requested" && r.analysed_count != r.requested_span) {
            out.invalid = invalid("input_range_mismatch",
                                  "第 " + std::to_string(i) + " 段决策 as_requested，但 analysed "
                                          + std::to_string(r.analysed_count) + " != requested "
                                          + std::to_string(r.requested_span));
            return out;
        }
    }

    // ---- 组装 ----
    AnalysisResult &res = out.result;
    res.result_id = 0; // 由 `run()` 分配；纯校验阶段不占用 id
    res.task_id = ctx.tid;
    res.test_run_id = ctx.test_run_id;
    res.channel_id = ctx.channel_id;
    res.input_source = ctx.input_source;
    res.input_fingerprint = ctx.input_fingerprint;
    res.test_item_id = ctx.test_item_id;
    res.test_item_name = ctx.test_item_name;
    res.test_item_snapshot_id = ctx.test_item_snapshot_id;
    res.actor_id = ctx.actor_id;
    res.input_ranges = ctx.ranges;
    res.op_id = ctx.op_id;
    res.op_version = ctx.op_version;
    res.parameters = ctx.parameters;
    res.engine_id = ctx.engine_id;
    res.engine_version = ctx.engine_version;
    res.cache_key = ctx.cache_key;
    res.app_version = ctx.app_version;
    res.platform = ctx.platform;
    res.arch = ctx.arch;
    res.outputs = std::move(stamped);
    res.quality = result_quality;
    if (ctx.downsample_factor > 1) {
        res.quality_note = "downgraded: 降采样 " + std::to_string(ctx.downsample_factor) + "×";
    } else if (ctx.truncated) {
        res.quality_note = "downgraded: 区间被截断";
    } else if (quality_rank(result_quality) > quality_rank(ctx.engine_declared_quality)) {
        // 不会发生（result 只会更弱或相等），留这条是为了让"质量被抬高"永远不可能。
        res.quality_note = "downgraded: 事实推导";
    }
    res.diagnostics = ctx.diagnostics;
    for (const Diagnostic &d : cand.diagnostics) {
        res.diagnostics.push_back(d);
    }
    res.started_unix_ms = ctx.started_unix_ms;
    res.finished_unix_ms = ctx.finished_unix_ms;
    res.elapsed_ms = cand.elapsed_ms;
    res.plan_peak_bytes = ctx.plan_peak_bytes;
    res.rss_peak_bytes = ctx.rss_peak_bytes;
    res.terminal_state = TaskState::kSucceeded;

    out.ok = true;
    return out;
}

// ---------------------------------------------------------------- 四段

AssembleOutcome ResultAssembler::run(const ExecutionTask &task, const domain::OpSpecView &spec,
                                     ValidationContext ctx,
                                     const std::vector<std::uint64_t> &output_elements)
{
    AssembleOutcome out;

    // ---- 段 1：M10 执行 ----
    // 时间用注入的墙上时钟，在真正执行的前后取；耗时由 ExecutionBackend 的
    // 单调时钟另算，两者不互换（ports/Clock.h）。ctx 按值传，不改调用方。
    ctx.started_unix_ms = clock_.wallclock_unix_ms();
    ExecutionOutcome exec = backend_.execute(task, spec, output_elements, &ctx.output_names);
    ctx.finished_unix_ms = clock_.wallclock_unix_ms();
    if (!exec.ok) {
        out.reached = AssembleStage::kExec;
        out.exec_failure = exec.failure;
        out.reason = exec.failure.code;
        const CommitResult cr =
                tasks_.commit_terminal(task.tid,
                                       TerminalCandidate{ TaskState::kFailed, std::nullopt,
                                                          exec.failure.code, std::string{} });
        out.terminal = cr.committed_state;
        return out;
    }

    // ---- 段 2：M11 校验 + 组装 ----
    ValidationOutcome valid = validate(exec.candidate, ctx);
    if (!valid.ok) {
        out.reached = AssembleStage::kValidate;
        out.invalid = valid.invalid;
        out.reason = valid.invalid.reason;
        if (diag_ != nullptr) {
            diag_->note(ctx.op_id.c_str(), "output_invalid", valid.invalid.detail.c_str(), -1,
                        DiagLevel::kError);
        }
        // **不 stage**：任何一项校验失败都不得产生可发布结果（F-55 ⑦）。
        const CommitResult cr =
                tasks_.commit_terminal(task.tid,
                                       TerminalCandidate{ TaskState::kFailed, std::nullopt,
                                                          valid.invalid.reason, std::string{} });
        out.terminal = cr.committed_state;
        return out;
    }

    // ---- 段 3：stage ----
    AnalysisResult result = std::move(valid.result);
    // 号在 **stage 之前**取：`commit` 的幂等键就是 `ResultId`，所以号必须早于
    // 任何一次提交尝试就定下来，重试才能被识别成"同一次提交"（Q-14 的 A 方案）。
    // 分配即消耗：stage 失败也不会把这个号还回去。
    result.result_id = ids_.next_result();
    const StageResult staged = tasks_.stage(task.tid, result);
    if (!staged) {
        out.reached = AssembleStage::kStage;
        out.stage_error = staged.reject_reason;
        out.reason = staged.reject_reason;
        // 暂存被拒（额度不足/任务已终态）→ 结果从未可见，按失败收尾。
        const CommitResult cr =
                tasks_.commit_terminal(task.tid,
                                       TerminalCandidate{ TaskState::kFailed, std::nullopt,
                                                          staged.reject_reason, std::string{} });
        out.terminal = cr.committed_state;
        return out;
    }

    // ---- 段 4：commit_terminal（仲裁 + 发布） ----
    //
    // 前置条件：任务此时必须是 `Running`。这不是本函数去推的——推进 Running 是
    // worker 的职责（`Scheduler::execute` → `tasks_.start`），因为"开始跑"发生
    // 在拿到执行权的那一刻，而不是在装配结果的时候。忘记推会让
    // `Queued --kExecutionSucceeded-->` 非法，这里如实报
    // `commit_illegal_transition`（**不**悄悄替调用方补一次 start：那会把
    // "任务从未真正开始"这件事抹掉，账本上就看不出调度器漏派发）。
    out.reached = AssembleStage::kCommit;
    const CommitResult committed = tasks_.commit_terminal(
            task.tid,
            TerminalCandidate{ TaskState::kSucceeded, result.result_id, "ok", std::string{} });
    out.terminal = committed.committed_state;
    out.result_id = committed.is_committed() ? result.result_id : 0;
    out.ok = committed.is_committed() && committed.committed_state == TaskState::kSucceeded;
    out.reason = commit_reason(committed.kind);
    return out;
}

} // namespace application
} // namespace dva
