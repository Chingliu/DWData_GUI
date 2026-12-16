// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `AnalysisResult` ↔ `ResultRecord` 的翻译（P7-A2 / A2-7）
//
// 规则与取舍见头注释；这里只写实现上的三个要点。
//
// 1. **`axis` 的编解码成对出现、按 kind 全覆盖**。读的时候遇到不认识的 kind 返回
//    `none` 并把整条结果判为坏——而不是"当成 none 继续"。前者能查，后者会让一张
//    频率图画成时间轴。
// 2. **`parameters` 的三态要显式编码**：`f64` / `f64_vec` / `utf8`。压成字符串会丢
//    "这是数字还是文本"这个区别，而重算时 `fs` 必须是数字。
// 3. **`feature_points` 只在 `feature.analysis` 上生成**（§4.12）。它把 `feature`
//    输出（值）与 `time_series` 输出（横轴）按下标配对；两路长度不等就**不写点**
//    并记诊断——截断对齐会造出一条看起来正常、其实错位的趋势。

#include "sqlite_result_store.h"

#include "dva/json/Json.h"
#include "dva/store/ResultRepository.h"

#include <cmath>
#include <map>
#include <optional>
#include <vector>

namespace dva {
namespace app {
namespace {

using application::AnalysisResult;
using application::InputPolicy;
using application::InputRange;
using application::OutputDesc;
using domain::AxisSpec;
using domain::Diagnostic;
using domain::ParamValue;

// ---------------------------------------------------------------- axis

std::string encode_axis(const AxisSpec &axis)
{
    std::string out;
    json::Writer w(out);
    w.begin_object();
    w.key("kind");
    w.value(static_cast<long long>(axis.kind));

    switch (axis.kind) {
    case AxisSpec::Kind::none:
        break;
    case AxisSpec::Kind::uniform_time:
        w.key("sample_rate_hz");
        w.value(axis.uniform.sample_rate_hz);
        w.key("t0_s");
        w.value(axis.uniform.t0_s);
        break;
    case AxisSpec::Kind::timestamped:
        w.key("source");
        w.value(static_cast<long long>(axis.stamped.source));
        w.key("t0_s");
        w.value(axis.stamped.t0_s);
        w.key("t_last_s");
        w.value(axis.stamped.t_last_s);
        break;
    case AxisSpec::Kind::order:
        w.key("max_order");
        w.value(axis.order.max_order);
        w.key("resolution");
        w.value(static_cast<long long>(axis.order.resolution));
        break;
    case AxisSpec::Kind::angle:
        w.key("samples_per_rev");
        w.value(axis.angle.samples_per_rev);
        break;
    case AxisSpec::Kind::frequency:
        w.key("f_min_hz");
        w.value(axis.freq.f_min_hz);
        w.key("f_max_hz");
        w.value(axis.freq.f_max_hz);
        w.key("bins");
        w.value(static_cast<long long>(axis.freq.bins));
        break;
    case AxisSpec::Kind::rpm:
        w.key("rpm_min");
        w.value(axis.rpm.rpm_min);
        w.key("rpm_max");
        w.value(axis.rpm.rpm_max);
        w.key("bins");
        w.value(static_cast<long long>(axis.rpm.bins));
        break;
    }
    w.end_object();
    return out;
}

AxisSpec decode_axis(const std::string &text)
{
    AxisSpec axis; // 默认 kind = none
    json::Document doc;
    if (!doc.parse(text, nullptr) || !doc.root().is_object()) {
        return axis;
    }
    const json::Value root = doc.root();
    const auto kind = static_cast<AxisSpec::Kind>(root.member("kind").integer(0));
    axis.kind = kind;

    switch (kind) {
    case AxisSpec::Kind::none:
        break;
    case AxisSpec::Kind::uniform_time:
        axis.uniform.sample_rate_hz = root.member("sample_rate_hz").number();
        axis.uniform.t0_s = root.member("t0_s").number();
        break;
    case AxisSpec::Kind::timestamped:
        axis.stamped.source =
                static_cast<domain::TimestampedAxis::Source>(root.member("source").integer(0));
        axis.stamped.t0_s = root.member("t0_s").number();
        axis.stamped.t_last_s = root.member("t_last_s").number();
        break;
    case AxisSpec::Kind::order:
        axis.order.max_order = root.member("max_order").number();
        axis.order.resolution = static_cast<std::uint32_t>(root.member("resolution").integer(0));
        break;
    case AxisSpec::Kind::angle:
        axis.angle.samples_per_rev = root.member("samples_per_rev").number();
        break;
    case AxisSpec::Kind::frequency:
        axis.freq.f_min_hz = root.member("f_min_hz").number();
        axis.freq.f_max_hz = root.member("f_max_hz").number();
        axis.freq.bins = static_cast<std::uint32_t>(root.member("bins").integer(0));
        break;
    case AxisSpec::Kind::rpm:
        axis.rpm.rpm_min = root.member("rpm_min").number();
        axis.rpm.rpm_max = root.member("rpm_max").number();
        axis.rpm.bins = static_cast<std::uint32_t>(root.member("bins").integer(0));
        break;
    default:
        // 不认识的 kind：退回 none 而不是猜一个。调用方会把这条结果判为不可信。
        axis.kind = AxisSpec::Kind::none;
        break;
    }
    return axis;
}

// ---------------------------------------------------------------- dims / labels

std::string encode_dims(const std::vector<std::uint64_t> &dims)
{
    std::string out;
    json::Writer w(out);
    w.begin_array();
    for (std::uint64_t d : dims) {
        w.value(static_cast<long long>(d));
    }
    w.end_array();
    return out;
}

std::vector<std::uint64_t> decode_dims(const std::string &text)
{
    std::vector<std::uint64_t> dims;
    json::Document doc;
    if (!doc.parse(text, nullptr) || !doc.root().is_array()) {
        return dims;
    }
    const json::Value root = doc.root();
    for (std::size_t i = 0; i < root.size(); ++i) {
        dims.push_back(static_cast<std::uint64_t>(root.at(i).integer(0)));
    }
    return dims;
}

std::string encode_labels(const std::vector<std::string> &labels)
{
    std::string out;
    json::Writer w(out);
    w.begin_array();
    for (const std::string &s : labels) {
        w.value(s);
    }
    w.end_array();
    return out;
}

std::vector<std::string> decode_labels(const std::string &text)
{
    std::vector<std::string> labels;
    json::Document doc;
    if (!doc.parse(text, nullptr) || !doc.root().is_array()) {
        return labels;
    }
    const json::Value root = doc.root();
    for (std::size_t i = 0; i < root.size(); ++i) {
        labels.emplace_back(root.at(i).string());
    }
    return labels;
}

// ---------------------------------------------------------------- parameters

std::string encode_parameters(const application::ParameterSet &params)
{
    std::string out;
    json::Writer w(out);
    w.begin_object();
    for (const auto &[name, value] : params) {
        w.key(name);
        switch (value.kind) {
        case ParamValue::Kind::f64:
            w.value(value.scalar);
            break;
        case ParamValue::Kind::f64_vec: {
            w.begin_array();
            for (double v : value.vec) {
                w.value(v);
            }
            w.end_array();
            break;
        }
        case ParamValue::Kind::utf8:
            w.value(value.text);
            break;
        }
    }
    w.end_object();
    return out;
}

application::ParameterSet decode_parameters(const std::string &text)
{
    application::ParameterSet params;
    json::Document doc;
    if (!doc.parse(text, nullptr) || !doc.root().is_object()) {
        return params;
    }
    const json::Value root = doc.root();
    for (std::size_t i = 0; i < root.size(); ++i) {
        const std::string key(root.key_at(i));
        const json::Value v = root.member_at(i);
        switch (v.kind()) {
        case json::Kind::number:
            params[key] = ParamValue::make_f64(v.number());
            break;
        case json::Kind::string:
            params[key] = ParamValue::make_text(std::string(v.string()));
            break;
        case json::Kind::array: {
            std::vector<double> vec;
            for (std::size_t k = 0; k < v.size(); ++k) {
                vec.push_back(v.at(k).number());
            }
            params[key] = ParamValue::make_vec(std::move(vec));
            break;
        }
        default:
            // null / bool / object：P5 的参数类型只有三种，遇到别的**跳过**而不是
            // 猜一个默认值——重算时一个凭空出现的 0 会让结果与原来不同且无人知晓。
            break;
        }
    }
    return params;
}

// ---------------------------------------------------------------- diagnostics

std::string encode_diagnostics(const std::vector<Diagnostic> &items)
{
    std::string out;
    json::Writer w(out);
    w.begin_array();
    for (const Diagnostic &d : items) {
        w.begin_object();
        w.key("code");
        w.value(d.code);
        w.key("message");
        w.value(d.message);
        w.key("truncated");
        w.value(d.truncated);
        w.key("missing");
        w.value(d.missing);
        w.end_object();
    }
    w.end_array();
    return out;
}

std::vector<Diagnostic> decode_diagnostics(const std::string &text)
{
    std::vector<Diagnostic> items;
    json::Document doc;
    if (!doc.parse(text, nullptr) || !doc.root().is_array()) {
        return items;
    }
    const json::Value root = doc.root();
    for (std::size_t i = 0; i < root.size(); ++i) {
        const json::Value item = root.at(i);
        Diagnostic d;
        d.code = std::string(item.member("code").string());
        d.message = std::string(item.member("message").string());
        d.truncated = item.member("truncated").boolean(false);
        d.missing = item.member("missing").boolean(false);
        items.push_back(std::move(d));
    }
    return items;
}

// ---------------------------------------------------------------- input ranges

std::string encode_ranges(const std::vector<InputRange> &ranges)
{
    std::string out;
    json::Writer w(out);
    w.begin_array();
    for (const InputRange &r : ranges) {
        w.begin_object();
        w.key("start");
        w.value(static_cast<long long>(r.start));
        w.key("count");
        w.value(static_cast<long long>(r.count));
        w.key("requested_span");
        w.value(static_cast<long long>(r.requested_span));
        w.key("original_count");
        w.value(static_cast<long long>(r.original_count));
        w.key("analysed_count");
        w.value(static_cast<long long>(r.analysed_count));
        w.key("policy");
        w.value(static_cast<long long>(r.policy));
        w.key("cap_samples");
        w.value(static_cast<long long>(r.cap_samples));
        w.key("policy_source");
        w.value(r.policy_source);
        w.key("decision");
        w.value(r.decision);
        w.end_object();
    }
    w.end_array();
    return out;
}

std::vector<InputRange> decode_ranges(const std::string &text)
{
    std::vector<InputRange> ranges;
    json::Document doc;
    if (!doc.parse(text, nullptr) || !doc.root().is_array()) {
        return ranges;
    }
    const json::Value root = doc.root();
    for (std::size_t i = 0; i < root.size(); ++i) {
        const json::Value item = root.at(i);
        InputRange r;
        r.start = static_cast<std::uint64_t>(item.member("start").integer(0));
        r.count = static_cast<std::uint64_t>(item.member("count").integer(0));
        r.requested_span = static_cast<std::uint64_t>(item.member("requested_span").integer(0));
        r.original_count = static_cast<std::uint64_t>(item.member("original_count").integer(0));
        r.analysed_count = static_cast<std::uint64_t>(item.member("analysed_count").integer(0));
        r.policy = static_cast<InputPolicy>(item.member("policy").integer(0));
        r.cap_samples = static_cast<std::uint64_t>(item.member("cap_samples").integer(0));
        r.policy_source = std::string(item.member("policy_source").string());
        r.decision = std::string(item.member("decision").string());
        ranges.push_back(std::move(r));
    }
    return ranges;
}

// ---------------------------------------------------------------- 特征点

/// `feature.analysis` 的两路输出按下标配对（§4.12）。
///
/// 长度不等时**不写点**：截断对齐会得到一条"点都在、时间错位"的趋势，
/// 而它看起来完全正常。
bool collect_points(const AnalysisResult &result, std::vector<store::FeaturePoint> *points)
{
    if (result.op_id != "feature.analysis") {
        return true; // 不是特征算子：没有点，正常
    }

    const OutputDesc *series = nullptr;
    const OutputDesc *times = nullptr;
    for (const OutputDesc &o : result.outputs) {
        // 生产路径里 `output_id` 是 `op#index`，语义名在 `semantic_id`
        // （目录声明）。旧结果/直接构造的 fixture 没有语义名，退回 output_id。
        const std::string &name = o.semantic_id.empty() ? o.output_id : o.semantic_id;
        if (name == "feature") {
            series = &o;
        } else if (name == "time_series") {
            times = &o;
        }
    }
    if (series == nullptr || times == nullptr) {
        return false;
    }
    if (series->data.size() != times->data.size()) {
        return false;
    }

    points->clear();
    points->reserve(series->data.size());
    for (std::size_t i = 0; i < series->data.size(); ++i) {
        points->push_back(store::FeaturePoint{ static_cast<std::int64_t>(i), times->data[i],
                                               series->data[i] });
    }
    return true;
}

/// `parameters["feature_id"]` → `results.feature_id`（§4.12）。
std::optional<int> feature_id_of(const application::ParameterSet &params)
{
    const auto it = params.find("feature_id");
    if (it == params.end() || it->second.kind != ParamValue::Kind::f64) {
        return std::nullopt;
    }
    const double v = it->second.scalar;
    if (!(v >= 1.0 && v <= 35.0)) {
        return std::nullopt;
    }
    return static_cast<int>(v);
}

store::ResultRecord to_record(const AnalysisResult &r, std::int64_t operator_id,
                              const std::string &operator_name)
{
    store::ResultRecord rec;
    rec.result_id = static_cast<std::int64_t>(r.result_id);
    rec.task_id = static_cast<std::int64_t>(r.task_id);
    rec.request_id = static_cast<std::int64_t>(r.request_id);
    if (r.batch_id.has_value()) {
        rec.batch_id = static_cast<std::int64_t>(*r.batch_id);
    }
    rec.batch_index = static_cast<std::int64_t>(r.batch_index);
    rec.batch_total = static_cast<std::int64_t>(r.batch_total);
    if (r.test_run_id != 0) {
        rec.run_id = static_cast<std::int64_t>(r.test_run_id);
    }
    rec.channel_id = static_cast<std::int64_t>(r.channel_id);
    rec.input_source = r.input_source;
    rec.input_fingerprint = r.input_fingerprint;
    rec.input_ranges_json = encode_ranges(r.input_ranges);
    rec.op_id = r.op_id;
    rec.op_version = r.op_version;
    rec.parameters_json = encode_parameters(r.parameters);
    rec.engine_id = r.engine_id;
    rec.engine_version = r.engine_version;
    rec.cache_key = r.cache_key;
    rec.app_version = r.app_version;
    rec.platform = r.platform;
    rec.arch = r.arch;
    rec.quality = static_cast<int>(r.quality);
    rec.quality_note = r.quality_note;
    rec.terminal_state = static_cast<int>(r.terminal_state);
    rec.terminal_reason = r.terminal_reason;
    rec.persistence = static_cast<int>(r.persistence);
    rec.archive_state = static_cast<int>(r.archive_state);
    if (r.recomputed_of.has_value()) {
        rec.recomputed_of = static_cast<std::int64_t>(*r.recomputed_of);
    }
    rec.started_unix_ms = r.started_unix_ms;
    rec.finished_unix_ms = r.finished_unix_ms;
    rec.elapsed_ms = static_cast<std::int64_t>(r.elapsed_ms);
    rec.plan_peak_bytes = r.plan_peak_bytes;
    rec.rss_peak_bytes = r.rss_peak_bytes;
    rec.feature_id = feature_id_of(r.parameters);
    rec.diagnostics_json = encode_diagnostics(r.diagnostics);
    if (operator_id != 0) {
        rec.user_id = operator_id;
    }
    rec.operator_name = operator_name;
    // 项目归属（设计 §6.2 / D-15）：全部来自提交时冻结的 `AnalysisResult` 字段，
    // **不从 Store 的"当前项目"或 UI 取值**。`test_item_index` 是 v1 兼容列，
    // 未知写 -1（不是 0）；稳定 ID 与快照是 v2 列。
    rec.test_item_name = r.test_item_name;
    rec.test_item_id = r.test_item_id;
    rec.test_item_snapshot_id = r.test_item_snapshot_id;

    for (const OutputDesc &o : r.outputs) {
        store::OutputRecord out;
        out.output_id = o.output_id;
        out.dims_json = encode_dims(o.dims);
        out.unit = o.unit;
        out.unit_unknown = o.unit_unknown;
        out.axis_json = encode_axis(o.axis);
        out.dim_labels_json = encode_labels(o.dim_labels);
        if (o.quality.has_value()) {
            out.quality = static_cast<int>(*o.quality);
        }
        out.element_count = static_cast<std::uint64_t>(o.data.size());
        out.data = o.data;
        rec.outputs.push_back(std::move(out));
    }

    std::vector<store::FeaturePoint> points;
    if (collect_points(r, &points)) {
        rec.points = std::move(points);
    }
    return rec;
}

AnalysisResult from_record(const store::ResultRecord &rec)
{
    AnalysisResult r;
    r.test_item_id = rec.test_item_id;
    r.test_item_name = rec.test_item_name;
    r.test_item_snapshot_id = rec.test_item_snapshot_id;
    r.result_id = static_cast<application::ResultId>(rec.result_id);
    r.task_id = static_cast<application::TaskId>(rec.task_id);
    r.request_id = static_cast<application::RequestId>(rec.request_id);
    if (rec.batch_id.has_value()) {
        r.batch_id = static_cast<application::BatchId>(*rec.batch_id);
    }
    r.batch_index = static_cast<std::uint32_t>(rec.batch_index);
    r.batch_total = static_cast<std::uint32_t>(rec.batch_total);
    r.test_run_id = rec.run_id.has_value() ? static_cast<application::TestRunId>(*rec.run_id) : 0;
    r.channel_id = static_cast<domain::ChannelId>(rec.channel_id);
    r.input_source = rec.input_source;
    r.input_fingerprint = rec.input_fingerprint;
    r.input_ranges = decode_ranges(rec.input_ranges_json);
    r.op_id = rec.op_id;
    r.op_version = rec.op_version;
    r.parameters = decode_parameters(rec.parameters_json);
    r.engine_id = rec.engine_id;
    r.engine_version = rec.engine_version;
    r.cache_key = rec.cache_key;
    r.app_version = rec.app_version;
    r.platform = rec.platform;
    r.arch = rec.arch;
    r.quality = static_cast<domain::QualityLevel>(rec.quality);
    r.quality_note = rec.quality_note;
    r.terminal_state = static_cast<application::TaskState>(rec.terminal_state);
    r.terminal_reason = rec.terminal_reason;
    r.persistence = static_cast<application::PersistenceState>(rec.persistence);
    r.archive_state = static_cast<application::ArchiveState>(rec.archive_state);
    if (rec.recomputed_of.has_value()) {
        r.recomputed_of = static_cast<application::ResultId>(*rec.recomputed_of);
    }
    r.started_unix_ms = rec.started_unix_ms;
    r.finished_unix_ms = rec.finished_unix_ms;
    r.elapsed_ms = static_cast<std::uint64_t>(rec.elapsed_ms);
    r.plan_peak_bytes = rec.plan_peak_bytes;
    r.rss_peak_bytes = rec.rss_peak_bytes;
    r.diagnostics = decode_diagnostics(rec.diagnostics_json);

    for (const store::OutputRecord &o : rec.outputs) {
        OutputDesc out;
        out.output_id = o.output_id;
        out.dims = decode_dims(o.dims_json);
        out.unit = o.unit;
        out.unit_unknown = o.unit_unknown;
        out.axis = decode_axis(o.axis_json);
        out.dim_labels = decode_labels(o.dim_labels_json);
        if (o.quality.has_value()) {
            out.quality = static_cast<domain::QualityLevel>(*o.quality);
        }
        out.data = o.data;
        r.outputs.push_back(std::move(out));
    }
    return r;
}

} // namespace

SqliteResultStore::SqliteResultStore(store::Database &db, std::string result_dir_utf8,
                                     application::IDiagnosticsSink *diag)
    : db_(db), result_dir_(std::move(result_dir_utf8)), diag_(diag)
{
}

void SqliteResultStore::set_operator(std::int64_t user_id, std::string name)
{
    operator_id_ = user_id;
    operator_name_ = std::move(name);
}

bool SqliteResultStore::commit(const AnalysisResult &result, std::string *err,
                               application::ResultId *canonical)
{
    store::ResultRecord rec = to_record(result, operator_id_, operator_name_);
    const auto report_failure = [&](const char *code, const std::string &detail) {
        if (err != nullptr)
            *err = code + std::string(": ") + detail;
        if (diag_ != nullptr) {
            const std::string context = "result_id=" + std::to_string(result.result_id)
                    + " run_id=" + std::to_string(result.test_run_id)
                    + " operator_id=" + std::to_string(operator_id_) + " operator=" + operator_name_
                    + " code=" + code + " detail=" + detail;
            diag_->note("store", "result_commit_failed", context.c_str(),
                        static_cast<std::int64_t>(result.result_id), domain::DiagLevel::kError);
        }
        return false;
    };

    // §4.12：库里没有这条 run 时写 NULL，**不伪造 run 行**。
    // 不判的话 `results.run_id` 的复合外键会直接拒绝整条结果——而错误码是
    // `constraint`，看起来像"数据坏了"，实际只是"run 还没登记"（A3 才写 runs）。
    //
    // 设计 D-16：**分析链写入不许降级**。降级（清空 run_id 仍成功）会让一条
    // "不可追溯"的结果看起来和可追溯的一模一样。所以这里按**是否声称有归属**
    // 区分：声称了项目的结果（`test_item_id` 非空）缺 run → 拒绝；没有归属的
    // 历史/导入行才允许写 NULL（那本来就是 `Legacy`）。
    // 结果归属的**文件**由 Run 兜底（2026-12-01）：`runs.file_pk` 是"这批样本
    // 来自哪个文件"的既有事实，Run 入仓时就写好了。以前只在 Occurrence 反查时
    // 才填 `results.file_pk`，于是**没有来源事件的 Run**（详情窗口的只读解析）
    // 产出的结果全是 `file_pk = NULL`，结果页"文件"列显示"未记录"——而那个文件
    // 恰恰是用户点进来的那一个。
    //
    // 只搬既有事实，不新增任何声称：Occurrence 给了就以 Occurrence 为准（它带着
    // 快照，能追来源）；没给才回落到 Run。回落放在一致性校验**之后**，避免
    // "Run 的文件 ≠ Occurrence 的文件"从"没有值"变成"值不一致"而误拒。
    std::optional<std::int64_t> run_file_pk;

    if (rec.run_id.has_value()) {
        store::StoreError probe_err;
        auto stmt = db_.prepare("SELECT file_pk FROM runs WHERE run_id = ?", &probe_err);
        bool exists = false;
        if (stmt) {
            stmt->bind_int64(1, *rec.run_id);
            store::StoreError step_err;
            exists = stmt->step(&step_err);
            if (exists && !stmt->column_is_null(0)) {
                run_file_pk = stmt->column_int64(0);
            }
        }
        if (!exists) {
            if (!rec.test_item_id.empty()) {
                return report_failure("run_missing",
                                      "test_item=" + rec.test_item_id + " run_id="
                                              + std::to_string(*rec.run_id) + " run absent");
            }
            rec.run_id.reset();
            run_file_pk.reset();
        }
    }

    // §7.4 事务内一致性校验（M-03）：声称可追溯的结果，Run 必须能追到 Occurrence，
    // 且 Occurrence 的快照与结果声明一致。校验不过 → 整体拒绝（insert 都不会发生，
    // 等价于回滚），错误可观察。缺 run 的结果因此**不可能伪装成已追溯**：
    //   * `run_missing`   —— 声明了项目但 run 行不存在；
    //   * `run_untraced`  —— run 行存在但没挂 source_occurrence_id（来源登记
    //                        失败/被跳过的 Run 不许出可追溯结果）；
    //   * `snapshot_mismatch` —— Occurrence 指向的快照 ≠ 结果声称的快照
    //                        （两个来源被张冠李戴）。
    // 历史/导入行（`test_item_id` 为空）不走这套校验——它们本来就显示 Legacy。
    if (!rec.test_item_id.empty()) {
        if (!rec.run_id.has_value()) {
            return report_failure("run_missing", "test_item=" + rec.test_item_id + " no run_id");
        }
        store::StoreError probe_err;
        auto stmt = db_.prepare(
                "SELECT so.test_item_snapshot_id, so.file_pk FROM runs ru"
                " JOIN source_occurrences so ON so.occurrence_id = ru.source_occurrence_id"
                " WHERE ru.run_id = ?",
                &probe_err);
        std::string occurrence_snapshot;
        std::optional<std::int64_t> occurrence_file_pk;
        bool traced = false;
        if (stmt) {
            stmt->bind_int64(1, *rec.run_id);
            store::StoreError step_err;
            if (stmt->step(&step_err) && !stmt->column_is_null(0)) {
                // JOIN 出了行才算"追到来源"：run 行存在但没挂 Occurrence 的，
                // step 返回 false（DONE）而 err 是 ok——不能把它当 traced。
                occurrence_snapshot = stmt->column_text(0);
                if (!stmt->column_is_null(1)) {
                    occurrence_file_pk = stmt->column_int64(1);
                }
                traced = true;
            }
            if (!step_err.ok()) {
                if (err != nullptr) {
                    *err = step_err.code + ": " + step_err.detail;
                }
                return false;
            }
        } else {
            return report_failure(probe_err.code.c_str(), probe_err.detail);
        }
        if (!traced) {
            return report_failure("run_untraced", "run_id=" + std::to_string(*rec.run_id));
        }
        if (occurrence_snapshot != rec.test_item_snapshot_id) {
            return report_failure("snapshot_mismatch",
                                  "result_snapshot=" + rec.test_item_snapshot_id
                                          + " occurrence_snapshot=" + occurrence_snapshot);
        }
        // §7.4 校验 4：file_pk 与 Occurrence 一致。调用方没给 file_pk 时由
        // Occurrence 反查填入（"由 Occurrence 反查填入"的设计原文）；两边都给了
        // 且不一致 → 拒绝——那说明同一结果被安到了两个文件版本上。
        if (rec.file_pk.has_value() && occurrence_file_pk.has_value()
            && *rec.file_pk != *occurrence_file_pk) {
            return report_failure("file_mismatch",
                                  "result_file_pk=" + std::to_string(*rec.file_pk)
                                          + " occurrence_file_pk="
                                          + std::to_string(*occurrence_file_pk));
        }
        if (!rec.file_pk.has_value() && occurrence_file_pk.has_value()) {
            rec.file_pk = occurrence_file_pk;
        }
    }

    // Occurrence 没给文件 → 用 Run 的（只搬既有事实，见上方 `run_file_pk` 的说明）。
    if (!rec.file_pk.has_value() && run_file_pk.has_value()) {
        rec.file_pk = run_file_pk;
    }

    // `existing_result_id` 只有一种情况会填：cache_key 撞上已有行（同样的输入
    // 算过）。那时新行没写进去，必须把**已有行**的 id 交回给仲裁者改写，
    // 否则随后 `acquire(新 id)` 查不到——"分析成功但结果取不回来"。
    std::int64_t existing_result_id = 0;
    const store::StoreError e = store::insert(db_, rec, result_dir_, store::CrashPoint::kNone,
                                              &existing_result_id);
    if (e.ok() && existing_result_id != 0) {
        if (canonical != nullptr) {
            *canonical = static_cast<application::ResultId>(existing_result_id);
        }
        if (diag_ != nullptr) {
            const std::string context = "new_id=" + std::to_string(result.result_id)
                    + " canonical_id=" + std::to_string(existing_result_id);
            diag_->note("store", "result_cache_duplicate", context.c_str(),
                        static_cast<std::int64_t>(existing_result_id),
                        domain::DiagLevel::kWarn);
        }
    } else if (e.ok() && canonical != nullptr) {
        *canonical = result.result_id;
    }
    if (!e.ok()) {
        return report_failure(e.code.c_str(), e.detail);
    }
    return true;
}

std::optional<application::ResultId> SqliteResultStore::find_by_cache_key(std::string_view key)
{
    if (key.empty()) {
        return std::nullopt;
    }
    store::StoreError probe_err;
    const std::optional<std::int64_t> id =
            store::find_by_cache_key(db_, std::string(key),
                                     static_cast<int>(application::TaskState::kSucceeded),
                                     &probe_err);
    if (!probe_err.ok()) {
        // 查询失败**不能**当成 miss 悄悄放过：那会让"库坏了"表现成"每次都重算"，
        // 而重算又写不进去（还是坏）。留痕，让用户/日志看得到。
        if (diag_ != nullptr) {
            const std::string context = "code=" + probe_err.code + " detail=" + probe_err.detail;
            diag_->note("store", "result_cache_lookup_failed", context.c_str(), 0,
                        domain::DiagLevel::kError);
        }
        return std::nullopt;
    }
    if (!id.has_value()) {
        return std::nullopt;
    }
    return static_cast<application::ResultId>(*id);
}

bool SqliteResultStore::query(application::ResultId id, AnalysisResult *out)
{
    if (out == nullptr) {
        return false;
    }
    store::StoreError e;
    auto rec = store::find(db_, static_cast<std::int64_t>(id), result_dir_, true, &e);
    if (!rec) {
        return false;
    }
    *out = from_record(*rec);
    return true;
}

std::shared_ptr<const AnalysisResult> SqliteResultStore::acquire(application::ResultId id)
{
    AnalysisResult value;
    if (!query(id, &value)) {
        return nullptr;
    }
    return std::make_shared<const AnalysisResult>(std::move(value));
}

bool SqliteResultStore::erase(application::ResultId id, std::string *err)
{
    const store::StoreError e = store::erase(db_, static_cast<std::int64_t>(id), result_dir_);
    if (!e.ok()) {
        if (err != nullptr) {
            *err = e.code + ": " + e.detail;
        }
        return false;
    }
    return true;
}

std::size_t SqliteResultStore::size() const
{
    store::StoreError e;
    const std::int64_t n = store::count(db_, &e);
    return n < 0 ? 0 : static_cast<std::size_t>(n);
}

} // namespace app
} // namespace dva
