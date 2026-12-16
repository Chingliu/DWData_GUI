// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// S3 运行侧日志断言（LOG-ANALYSIS-WINDOW-TRACEABILITY-PLAN §4.2 L1/L3/L4）。
//
// 与 `analysis_compare_window.cpp` 的分工：那边用脚本 workflow 验**行为**，
// 这里用真 `dva::log` facade + `LogReader::parse_line` 验**日志里真的写了什么**。
// 两者不能互相替代：脚本 workflow 不写日志，光靠它断言日志必然假绿。

#include "AnalysisCompareDialog.h"
#include "OfflineWorkflow.h"

#include "dva/application/ports/FileQuery.h"
#include "dva/platform/Log.h"
#include "dva/platform/LogReader.h"

#include "ElaApplication.h"

#include <QApplication>
#include <QDir>
#include <QGroupBox>
#include <QListWidget>

#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#ifndef DVA_TEST_TMP_DIR
#  define DVA_TEST_TMP_DIR "."
#endif

namespace {

int g_failures = 0;

void check(bool ok, const char *what, const std::string &detail = std::string())
{
    if (!ok) {
        std::printf("[FAIL] %s%s%s\n", what, detail.empty() ? "" : " —— ", detail.c_str());
        ++g_failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

using dva::ui::shell::ChannelInfo;
using dva::ui::shell::FeatureAnalysisSeries;
using dva::ui::shell::FileInfo;
using dva::ui::shell::IOfflineWorkflow;
using dva::ui::shell::JobHandle;
using dva::ui::shell::OverviewSeries;
using dva::ui::shell::ParamSpec;
using dva::ui::shell::RunOutcome;
using dva::ui::shell::SourceSeries;
using dva::ui::shell::SpectrumSeries;

/// `visible_features` 留空 → `fill_lists()` 回退注册表全 35 项（L1 的入口）。
FileInfo make_info(int channels)
{
    FileInfo f;
    f.ok = true;
    f.display_name = "sample.dxd";
    f.path = "D:/data/sample.dxd";
    f.channel_count = channels;
    f.sample_count = 7680000;
    f.sample_rate_hz = 25600.0;
    for (int i = 0; i < channels; ++i) {
        ChannelInfo c;
        c.id = i;
        c.name = QStringLiteral("ch%1").arg(i);
        c.unit = QStringLiteral("g");
        c.sample_count = 7680000;
        c.sample_rate_hz = 25600.0;
        c.analysable = true;
        f.channels.push_back(c);
    }
    return f;
}

class ScriptWorkflow final : public IOfflineWorkflow
{
public:
    FileInfo info;
    bool fa_ok = true;

    FileInfo load_file(const QString &, int) override { return info; }
    FileInfo view_file(const QString &, int) override { return info; }
    std::vector<ParamSpec> params_of(const std::string &) const override { return { }; }
    RunOutcome run(const std::string &, const std::map<std::string, double> &, int) override
    {
        return { };
    }
    bool has_file() const override { return info.ok; }
    SourceSeries source_series(int, std::size_t) override
    {
        SourceSeries out;
        out.ok = info.ok;
        out.sample_count = 7680000;
        out.x_s = { 0.0, 1.0, 2.0 };
        out.y = { -0.4, 0.3, 0.0 };
        return out;
    }
    FeatureAnalysisSeries run_feature_analysis(int, double l, int feature_id, double,
                                               double) override
    {
        FeatureAnalysisSeries out;
        out.ok = fa_ok && info.ok;
        if (out.ok) {
            out.time_series = { 0.0, 1.0 };
            out.feature = { 2.5, 6.2 };
            out.time_trends = { 0.0, 1.0 };
            out.feature_trends = { 3.0, 4.1 };
            out.n = 50000;
            out.l_used = l;
        } else {
            out.error = QStringLiteral("feature_failed");
        }
        return out;
    }
    SpectrumSeries run_spectrum(int, double, double) override
    {
        SpectrumSeries out;
        out.ok = info.ok;
        out.freq_hz = { 0.0, 12800.0 };
        out.mag_db = { -49.0, -130.0 };
        return out;
    }

    // ---- 异步形态（S1）----
    //
    // 同步回调（真实实现走 worker + QueuedConnection）。本用例断言的是日志字段，
    // 不关心线程时序；窗口用自增 gen 判别回调归属，同步回调不会被误丢。
    JobHandle open_async(const QString &, int, QObject *,
                         std::function<void(JobHandle, FileInfo)> on_file,
                         std::function<void(JobHandle, double)>) override
    {
        const JobHandle handle{ ++async_token };
        if (on_file) {
            on_file(handle, info);
        }
        return handle;
    }
    JobHandle request_overview(int channel, double l, int feature_id, double start, double stop,
                               QObject *,
                               std::function<void(JobHandle, OverviewSeries)> on_ready) override
    {
        const JobHandle handle{ ++async_token };
        OverviewSeries out;
        out.source = source_series(channel, 0);
        out.feature = run_feature_analysis(channel, l, feature_id, start, stop);
        out.spectrum = run_spectrum(channel, start, stop);
        if (on_ready) {
            on_ready(handle, out);
        }
        return handle;
    }
    JobHandle request_column(int channel, double l, int feature_id, double start, double stop,
                             QObject *,
                             std::function<void(JobHandle, SourceSeries, FeatureAnalysisSeries)>
                                     on_ready) override
    {
        const JobHandle handle{ ++async_token };
        if (on_ready) {
            on_ready(handle, source_series(channel, 0),
                     run_feature_analysis(channel, l, feature_id, start, stop));
        }
        return handle;
    }
    void cancel(JobHandle) override { }
    quint64 async_token = 0;
};

QListWidget *find_list(QWidget *root, const QString &title)
{
    for (QGroupBox *group : root->findChildren<QGroupBox *>()) {
        if (group->title() == title) {
            return group->findChild<QListWidget *>();
        }
    }
    return nullptr;
}

std::string read_all(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

std::vector<std::string> split_lines(const std::string &text)
{
    std::vector<std::string> lines;
    std::string current;
    for (const char ch : text) {
        if (ch == '\n') {
            while (!current.empty() && current.back() == '\r') {
                current.pop_back();
            }
            if (!current.empty()) {
                lines.push_back(current);
            }
            current.clear();
        } else {
            current.push_back(ch);
        }
    }
    if (!current.empty()) {
        lines.push_back(current);
    }
    return lines;
}

/// `LogReader::Record::kv_json` 不是原始 JSON，而是详情面板展示用的
/// `key=value; key=value` 文本（`LogReader.cpp:487`，数值经 std::to_string）。
/// 键必须出现在开头或 "; " 之后，避免 `n=` 误命中 `y_min=`。
bool kv_has(const std::string &kv_json, const std::string &key)
{
    const std::string needle = key + "=";
    std::size_t pos = 0;
    while ((pos = kv_json.find(needle, pos)) != std::string::npos) {
        if (pos == 0 || (pos >= 2 && kv_json.compare(pos - 2, 2, "; ") == 0)) {
            return true;
        }
        pos += needle.size();
    }
    return false;
}

int curve_feature_id(const std::string &kv_json)
{
    const std::string needle = "feature_id=";
    const std::size_t pos = kv_json.find(needle);
    if (pos == std::string::npos) {
        return -1;
    }
    return static_cast<int>(std::atof(kv_json.c_str() + pos + needle.size()));
}

std::string kv_value(const std::string &kv_json, const std::string &key)
{
    const std::string needle = key + "=";
    std::size_t pos = 0;
    while ((pos = kv_json.find(needle, pos)) != std::string::npos) {
        if (pos != 0 && !(pos >= 2 && kv_json.compare(pos - 2, 2, "; ") == 0)) {
            pos += needle.size();
            continue;
        }
        pos += needle.size();
        const std::size_t end = kv_json.find(';', pos);
        return kv_json.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
    }
    return { };
}

const char *const kRequiredCurveKeys[17] = {
    "panel",
    "op_id",
    "feature_id",
    "n",
    "fs_hz",
    "start_ratio",
    "stop_ratio",
    "ordinate_unit",
    "ordinate_transform",
    "declared_baseline_op",
    "y_min",
    "y_max",
    "x_min",
    "x_max",
    "points_rendered",
    "elapsed_ms",
    "file",
};

bool has_all_curve_keys(const std::string &kv_json)
{
    for (const char *key : kRequiredCurveKeys) {
        if (!kv_has(kv_json, key)) {
            return false;
        }
    }
    return true;
}

} // namespace

int main(int argc, char **argv)
{
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
    QApplication app(argc, argv);
    eApp->init();

    const std::string logs_root = std::string(DVA_TEST_TMP_DIR) + "/analysis_window_log";
    QDir(QString::fromStdString(logs_root)).removeRecursively();

    dva::log::config cfg;
    cfg.log_dir = logs_root.c_str();
    cfg.async = false; // 同步写：shutdown() 后文件立即可读，不依赖队列排空时序
    cfg.enabled = true;
    cfg.diag_enabled = true;
    cfg.default_level = dva::log::level::info;
    cfg.crash_ring_capacity = 0;
    check(dva::log::init(cfg), "S3 log::init 成功");
    if (!dva::log::is_initialized()) {
        return 1;
    }

    // 与 `apps/dva/main.cpp` 同一表达式：session 取日志目录 basename。
    // 这是 L-D09 借用契约：`session` 字符串必须活到进程结束（此处是 main 局部变量）。
    const std::string session_dir = dva::log::current_session_dir();
    const std::size_t slash = session_dir.find_last_of("/\\");
    const std::string session =
            slash == std::string::npos ? session_dir : session_dir.substr(slash + 1);
    dva::log::context ctx;
    ctx.proc = "host";
    ctx.session = session.c_str();
    dva::log::set_context(ctx);
    check(!session.empty(), "S3 session 非空且来自日志目录 basename", session);

    ScriptWorkflow wf;
    wf.info = make_info(3);
    dva::ui::shell::AnalysisCompareDialog dialog;
    dva::application::FileRow row;
    row.id = "D:/data/sample.dxd";
    row.display_name = "sample.dxd";
    row.path = "D:/data/sample.dxd";
    row.parse_state = dva::application::FileParseState::kParsed;
    dialog.open_for(row, &wf);

    QListWidget *features = find_list(&dialog, QStringLiteral("特征参数"));
    QListWidget *channels = find_list(&dialog, QStringLiteral("通道选择"));
    check(features != nullptr && features->count() == 36,
          "L1 前置：回退路径列出 35 项特征 + 1 条禁用提示",
          features == nullptr ? "无列表" : std::to_string(features->count()));
    check(channels != nullptr && channels->count() == 3, "L3 前置：3 个可分析通道");

    // ---- L1：35 个 FeatureId 逐项切换 ----
    // 第 0 行是回退提示，注册表 id i 就在第 i 行。
    for (int fid = 1; fid <= 35; ++fid) {
        features->setCurrentRow(fid);
    }
    // ---- L3：3 通道 x 5 类 unit 代表（id 1/8/11/18/32） ----
    const int kUnitRepresentatives[5] = { 1, 8, 11, 18, 32 };
    if (channels != nullptr) {
        for (int ch = 0; ch < 3; ++ch) {
            channels->setCurrentRow(ch);
            for (const int fid : kUnitRepresentatives) {
                features->setCurrentRow(fid);
            }
        }
    }
    // ---- L4：36 次失败注入（每次都换行，确保触发重算） ----
    wf.fa_ok = false;
    for (int i = 0; i < 36; ++i) {
        features->setCurrentRow(i % 2 == 0 ? 1 : 2);
    }
    wf.fa_ok = true;

    dva::log::shutdown();

    const std::string log_path = dva::log::current_log_path();
    const std::string content = read_all(log_path);
    check(!content.empty(), "S3 JSONL 已落盘", log_path);

    std::vector<dva::log::reader::Record> curves;
    std::vector<dva::log::reader::Record> computed;
    std::vector<dva::log::reader::Record> failed;
    std::vector<dva::log::reader::Record> sources;
    std::vector<dva::log::reader::Record> shutdowns;
    int parse_errors = 0;
    for (const std::string &line : split_lines(content)) {
        dva::log::reader::Record rec;
        if (!dva::log::reader::parse_line(line, &rec) || rec.parse_error) {
            ++parse_errors;
            continue;
        }
        if (rec.event == "analysis.window.curve") {
            curves.push_back(rec);
        } else if (rec.event == "analysis.window.computed") {
            computed.push_back(rec);
        } else if (rec.event == "analysis.window.compute_failed") {
            failed.push_back(rec);
        } else if (rec.event == "offline.source_series") {
            sources.push_back(rec);
        } else if (rec.event == "log.shutdown") {
            shutdowns.push_back(rec);
        }
    }
    check(parse_errors == 0, "S3 JSONL 每行可解析", std::to_string(parse_errors));
    check(!curves.empty() && !computed.empty() && !failed.empty(),
          "S3 curve/computed/failed 三类事件均已落盘",
          std::to_string(curves.size()) + "/" + std::to_string(computed.size()) + "/"
                  + std::to_string(failed.size()));
    // 脚本 workflow 只复刻 IOfflineWorkflow 的返回值，不含产品实现里的打点。
    // 若断言 sources 非空，只能让测试替身自己写一条来「自证」——不做。
    // `offline.source_series` 的运行侧验证留给 S5 真机端到端（真 OfflineWorkflow）。
    check(sources.empty(), "S3 边界：脚本 workflow 不产 offline.source_series（留待 S5 真机验收）",
          std::to_string(sources.size()));

    // session / module / op：由 main 的 set_context + 三层 ContextScope 提供。
    int context_errors = 0;
    for (const dva::log::reader::Record &r : curves) {
        if (r.session != session || r.module_name != "ui.analysis_window" || r.op.empty()) {
            ++context_errors;
        }
    }
    check(context_errors == 0, "S3 每条 curve 的 session/module/op 由作用域上下文填入",
          std::to_string(context_errors));

    // ---- 35 组逐项判定（变异证明 4 的落点：只让第 35 组坏时，bad_groups 应恰为 1） ----
    std::set<int> seen;
    for (const dva::log::reader::Record &r : curves) {
        const int fid = curve_feature_id(r.kv_json);
        if (fid > 0) {
            seen.insert(fid);
        }
    }
    int bad_groups = 0;
    for (int fid = 1; fid <= 35; ++fid) {
        bool group_ok = seen.count(fid) == 1;
        int group_curves = 0;
        for (const dva::log::reader::Record &r : curves) {
            if (curve_feature_id(r.kv_json) != fid) {
                continue;
            }
            ++group_curves;
            if (!has_all_curve_keys(r.kv_json)) {
                group_ok = false;
            }
        }
        if (group_curves == 0) {
            group_ok = false;
        }
        if (!group_ok) {
            ++bad_groups;
        }
    }
    check(seen.size() == 35, "L1 35 个 FeatureId 全部出现", std::to_string(seen.size()));
    check(bad_groups == 0, "L1 35 组逐项判定全绿（每组 curve 均带 17 个必需键）",
          std::to_string(bad_groups));

    check(!computed.empty(), "L1 analysis.window.computed 已写");
    check(failed.size() >= 36, "L4 36 次失败注入均产生 compute_failed",
          std::to_string(failed.size()));
    int reason_errors = 0;
    for (const dva::log::reader::Record &r : failed) {
        if (!kv_has(r.kv_json, "reason") || r.op.empty()) {
            ++reason_errors;
        }
    }
    check(reason_errors == 0, "L4 每条失败事件带 reason 与上下文 op",
          std::to_string(reason_errors));

    // L3：3 通道 x 5 类 unit 代表跑过后，curve 事件里应出现多类纵坐标单位
    // （含 time 的 g / freq 的 dB，以及注册表 5 类中的若干）。
    std::set<std::string> ordinate_units;
    for (const dva::log::reader::Record &r : curves) {
        const std::string unit = kv_value(r.kv_json, "ordinate_unit");
        // 分隔符是 "; "，值本身不带前导空格；去掉尾随空格便于比较。
        if (!unit.empty()) {
            ordinate_units.insert(unit);
        }
    }
    check(ordinate_units.size() >= 5, "L3 curve 覆盖多类 ordinate_unit",
          std::to_string(ordinate_units.size()));

    check(shutdowns.size() == 1 && shutdowns.front().kv_json.find("dropped=0") != std::string::npos,
          "S3 日志队列无丢弃（dropped=0）",
          shutdowns.empty() ? "无 shutdown 行" : shutdowns.front().kv_json);

    if (g_failures == 0) {
        std::printf("\nP9_ANALYSIS_WINDOW_LOG_PASSED\n");
        return 0;
    }
    std::printf("\nP9_ANALYSIS_WINDOW_LOG_FAILED: %d\n", g_failures);
    return 1;
}
