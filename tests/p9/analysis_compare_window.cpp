// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// "数据分析与对比"窗口 + 最近文件"在线分析"入口列（T-UI-022）的页面行为用例
// （设计 §6.1 的 C1–C10 挑在装配层可证的那些）：
//
//   C1 载入后通道/特征列表就位（脚本化 FileInfo 顺序与 id 正确）；
//   C2 默认选中通道 0 / 第一个可见特征 → 11 张面板就位（4+6+1）；
//   C3 切通道 → 三个展示方法以新 channel id 被调；
//   C5 特征计算失败 → 状态行带原因、不画假曲线；
//   C6 对比（通道间）→ 两组调用参数正确；
//   C8 不可分析通道列表项禁用；
//   C9 最近文件表：kParsed 行有可用"详情"，点击 → 窗口 has_file()；
//   C10 导航表：在线分析 in_navigation == false，路由键仍可解析。

#include "AnalysisCompareDialog.h"
#include "OfflineWorkflow.h"
#include "Pages.h"
#include "PipelineView.h"
#include "RouteRegistry.h"
#include "ShellContext.h"
#include "Strings.h"

#include "dva/application/ports/FileQuery.h"
#include "dva/ui/ChannelCurvesView.h"

#include "ElaApplication.h"
#include "ElaPushButton.h"

#include <QApplication>
#include <QGroupBox>
#include <QListWidget>
#include <QPushButton>

#include <cmath>

#include <cstdio>
#include <set>
#include <string>
#include <utility>
#include <vector>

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

using dva::ui::shell::FeatureAnalysisSeries;
using dva::ui::shell::FeatureInfo;
using dva::ui::shell::FileInfo;
using dva::ui::shell::IOfflineWorkflow;
using dva::ui::shell::IPipeline;
using dva::ui::shell::JobHandle;
using dva::ui::shell::OverviewSeries;
using dva::ui::shell::PipelineStatus;
using dva::ui::shell::SourceSeries;
using dva::ui::shell::SpectrumSeries;

dva::application::FileRow make_row(const char *name, const char *path,
                                   dva::application::FileParseState state)
{
    dva::application::FileRow r;
    r.id = std::string(path);
    r.display_name = name;
    r.path = path;
    r.test_item_index = 0;
    r.parse_state = state;
    r.bytes = 1024;
    r.discovered_at_unix_ns = 1;
    return r;
}

/// 脚本化 offline workflow：记录三个展示方法的调用参数，内容可由用例摆。
class ScriptWorkflow final : public IOfflineWorkflow
{
public:
    FileInfo file_info;
    FeatureAnalysisSeries fa;
    SpectrumSeries sp;
    SourceSeries src;
    /// 调用记录（C3/C6 断言用）。
    std::vector<int> feature_channels;
    std::vector<int> spectrum_channels;
    std::vector<double> feature_l;
    std::vector<int> feature_ids;
    bool fa_ok = true;

    FileInfo load_file(const QString &, int) override
    {
        ++load_calls; // 详情**不该**走这里（那是导入路径）
        return file_info;
    }
    /// 只读打开（2026-11-09）：详情改走这条。本用例只关心窗口形态，
    /// 两个入口给同一份 `file_info` 即可；`view_calls` 用来断言窗口走的是**只读**
    /// 入口而不是导入入口。
    /// C14：按 test_item_index 注入 13 组可见特征（验证显示子集位置 != FeatureId）。
    std::vector<FileInfo> item_infos;
    FileInfo view_file(const QString &, int item) override
    {
        ++view_calls;
        if (item >= 0 && item < static_cast<int>(item_infos.size())) {
            return item_infos[static_cast<std::size_t>(item)];
        }
        return file_info;
    }
    int view_calls = 0;
    int load_calls = 0;
    std::vector<dva::ui::shell::ParamSpec> params_of(const std::string &) const override
    {
        return {};
    }
    dva::ui::shell::RunOutcome run(const std::string &, const std::map<std::string, double> &,
                                   int) override
    {
        return {};
    }
    bool has_file() const override { return file_info.ok; }
    SourceSeries source_series(int channel, std::size_t) override
    {
        SourceSeries out;
        out.ok = file_info.ok;
        if (out.ok) {
            out.x_s = { 0.0, 1.0, 2.0 };
            out.y = { 0.0, 1.0, 0.0 };
            out.sample_count = 3000;
        }
        (void)channel;
        return out;
    }
    FeatureAnalysisSeries run_feature_analysis(int channel, double l, int feature_id, double,
                                               double) override
    {
        feature_channels.push_back(channel);
        feature_l.push_back(l);
        feature_ids.push_back(feature_id);
        FeatureAnalysisSeries out;
        out.ok = fa_ok && file_info.ok;
        if (out.ok) {
            out.time_series = { 0.0, 1.0 };
            out.feature = { 0.5, 0.7 };
            out.time_trends = { 0.0, 1.0, 2.0 };
            out.feature_trends = { 0.5, 0.6, 0.7 };
            out.n = 50000;
            out.l_used = l;
        } else {
            out.error = QStringLiteral("feature_failed");
        }
        (void)feature_id;
        return out;
    }
    SpectrumSeries run_spectrum(int channel, double, double) override
    {
        spectrum_channels.push_back(channel);
        SpectrumSeries out;
        out.ok = file_info.ok;
        if (out.ok) {
            out.freq_hz = { 0.0, 1.0 };
            out.mag_db = { 0.0, 1.0 };
        }
        return out;
    }

    // ---- 异步形态（S1）----
    //
    // 默认**同步回调**：多数用例只验窗口形态，不验线程时序，同步回调能保证
    // 用例不用起事件循环。`deferred = true` 时改成"先存回调、由用例显式触发"，
    // 用来观察忙碌层的阶段切换（C15/C16）——真实实现的时序也是这样：
    // `open_for` 返回之后回调才到。
    // 窗口用自增 gen 判别回调归属（见 `AnalysisCompareDialog::on_file_ready`），
    // 所以"回调早于句柄赋值"也不会被误丢。
    JobHandle open_async(const QString &path, int item, QObject *,
                         std::function<void(JobHandle, FileInfo)> on_file,
                         std::function<void(JobHandle, double)>) override
    {
        const JobHandle handle{ ++async_token };
        if (deferred) {
            pending_open_ = [this, handle, path, item, on_file]() {
                if (on_file) {
                    on_file(handle, view_file(path, item));
                }
            };
            return handle;
        }
        if (on_file) {
            on_file(handle, view_file(path, item));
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
        if (deferred) {
            pending_overview_ = [handle, out, on_ready]() {
                if (on_ready) {
                    on_ready(handle, out);
                }
            };
            return handle;
        }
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
    void cancel(JobHandle handle) override { cancelled.push_back(handle.token); }

    /// 触发挂起的打开回调（`deferred` 模式）。
    void flush_open()
    {
        std::function<void()> fn;
        fn.swap(pending_open_);
        if (fn) {
            fn();
        }
    }
    /// 触发挂起的首屏计算回调（`deferred` 模式）。
    void flush_overview()
    {
        std::function<void()> fn;
        fn.swap(pending_overview_);
        if (fn) {
            fn();
        }
    }

    bool deferred = false;
    std::vector<quint64> cancelled;
    std::function<void()> pending_open_;
    std::function<void()> pending_overview_;
    quint64 async_token = 0;
};

/// 脚本化采集管线：`files()` 返回用例摆的行（C9 用）。
class FakeFilesPipeline final : public IPipeline
{
public:
    PipelineStatus st;
    std::vector<dva::application::FileRow> rows;

    PipelineStatus status() const override { return st; }
    bool select_test_item(int /*test_item_index*/, QString *err) override
    {
        // 假流水线不承载项目语义：如实拒绝（页面会显示"切换失败"，不假绿）。
        if (err != nullptr) {
            *err = QStringLiteral("not_configured");
        }
        return false;
    }
    int active_test_item_index() const override { return -1; }
    bool start(QString *err) override
    {
        Q_UNUSED(err);
        st.assembled = true;
        st.running = true;
        st.session_started = true;
        return true;
    }
    void pause() override { st.running = false; }
    bool resume(QString *err) override
    {
        Q_UNUSED(err);
        st.running = true;
        return true;
    }
    std::pair<int, int> scan_once() override { return { 0, 0 }; }
    dva::application::FileQueryPage files(const dva::application::FileFilter &,
                                          dva::application::FileSortKey, const std::string &,
                                          std::size_t) override
    {
        dva::application::FileQueryPage page;
        page.rows = rows;
        page.total = rows.size();
        page.total_exact = true;
        return page;
    }
    dva::ui::ChannelCurveSnapshot channel_curves() const override { return {}; }
};

FileInfo make_file_info()
{
    FileInfo info;
    info.ok = true;
    info.display_name = QStringLiteral("a.dxd");
    info.path = QStringLiteral("D:/data/a.dxd");
    info.channel_count = 2;
    info.sample_rate_hz = 1000.0;
    dva::ui::shell::ChannelInfo ch0;
    ch0.id = 0;
    ch0.name = QStringLiteral("中减输入水平");
    ch0.unit = QStringLiteral("g");
    ch0.analysable = true;
    ch0.sample_count = 3000;
    info.channels.push_back(ch0);
    dva::ui::shell::ChannelInfo ch1;
    ch1.id = 4;
    ch1.name = QStringLiteral("GAP");
    ch1.analysable = false; // C8：无样本通道禁用
    info.channels.push_back(ch1);
    info.visible_features = {
        { 1, QStringLiteral("最大值"), QString() },
        { 3, QStringLiteral("峰峰值"), QString() },
        { 11, QStringLiteral("峭度"), QString() },
    };
    return info;
}

QListWidget *find_list(QWidget *dialog, const QString &title)
{
    QListWidget *found = nullptr;
    for (QGroupBox *group : dialog->findChildren<QGroupBox *>()) {
        if (group->title() == title) {
            found = group->findChild<QListWidget *>();
            break;
        }
    }
    return found;
}

} // namespace

int main(int argc, char **argv)
{
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
    QApplication app(argc, argv);
    eApp->init();

    // ================= C1/C2/C3/C5/C6/C8：窗口 =================
    ScriptWorkflow workflow;
    workflow.file_info = make_file_info();

    dva::ui::shell::AnalysisCompareDialog dialog;
    dva::application::FileRow row =
            make_row("a.dxd", "D:/data/a.dxd", dva::application::FileParseState::kParsed);
    dialog.open_for(row, &workflow);

    QListWidget *channel_list = find_list(&dialog, QStringLiteral("通道选择"));
    QListWidget *feature_list = find_list(&dialog, QStringLiteral("特征参数"));
    check(channel_list != nullptr && channel_list->count() == 2, "C1 通道列表就位（2 项）",
          channel_list == nullptr ? "无列表" : std::to_string(channel_list->count()));
    check(feature_list != nullptr && feature_list->count() == 3,
          "C1 特征列表按项目可见子集就位（3 项）",
          feature_list == nullptr ? "无列表" : std::to_string(feature_list->count()));
    check(dialog.has_file(), "C1 窗口锚定文件");
    // C12（2026-11-09）：详情是**只读**打开。走 `load_file`（导入）就会写来源事件
    // 与导入批次——现场"点详情 → 今日发现/解析完成都涨"正是这么来的。
    check(workflow.view_calls == 1 && workflow.load_calls == 0,
          "C12 详情走只读入口（view_file），不走导入入口（load_file）",
          std::to_string(workflow.view_calls) + " / " + std::to_string(workflow.load_calls));
    check(dialog.visible_plot_count() == 11, "C2 默认首屏 11 张面板（4 + 6 + 1）",
          std::to_string(dialog.visible_plot_count()));

    // C11：忙碌层（2026-11-09 用户反馈"点详情没有任何反馈"）。
    //
    // `open_for` 是同步的（解析 + 两路引擎，秒级），所以窗口必须先 `show()` 出来、
    // 再由 `open_for` 挂忙碌态——这条用例能验的是"忙碌层存在、且**一定收得掉**"。
    // 收不掉才是真正的缺陷（用户会看到一个永远转圈的窗口），所以失败路径也断言一次。
    {
        auto *busy = dialog.findChild<QWidget *>(QStringLiteral("dvaAnalysisBusy"));
        check(busy != nullptr, "C11 忙碌层已建（覆盖整窗的那一层）");
        check(!dialog.is_busy(), "C11 装载完成后忙碌态已收起");
        if (busy != nullptr) {
            check(busy->parentWidget() == &dialog, "C11 忙碌层挂在窗口上（不是游离控件）");
        }
    }

    // C3：切通道 → 三个展示方法以新 id 被调（通道 id=4 被禁用，程序化选中要防呆——
    // 直接验证列表第 0 行默认触发的调用，再验证无效通道不影响当前选中）。
    check(!workflow.feature_channels.empty() && workflow.feature_channels.front() == 0,
          "C3 默认对通道 0 计算",
          workflow.feature_channels.empty() ? "无调用"
                                            : std::to_string(workflow.feature_channels.front()));
    // 每次重算特征跑两遍（主面板 + 对比页原信号列），频谱只跑一遍——
    // 判据是"频谱与最近一次特征同通道"，不是数目一比一。
    check(!workflow.spectrum_channels.empty()
                  && workflow.spectrum_channels.back() == workflow.feature_channels.back(),
          "C3 频谱与最近一次特征同通道");
    check(!workflow.feature_l.empty() && std::fabs(workflow.feature_l.front() - 100.0) < 1e-9,
          "C4 数据长度默认 100");

    // C6：对比（通道间）——脚本里通道 1 可选（列表项由内容决定，这里直接点"对比"）。
    // 通道 0 与自身对比被拒绝（提示），换到列表第二项后再点即成对调用。
    // 这里只验"成对调用"：把通道列表第二行设为可分析后重新装载。
    {
        FileInfo info2 = make_file_info();
        info2.channels[1].analysable = true;
        info2.channels[1].sample_count = 3000;
        info2.channels[1].name = QStringLiteral("中减输入垂直");
        ScriptWorkflow workflow2;
        workflow2.file_info = info2;
        dva::ui::shell::AnalysisCompareDialog dialog2;
        dialog2.open_for(row, &workflow2);
        QListWidget *list = find_list(&dialog2, QStringLiteral("通道选择"));
        check(list != nullptr && list->count() == 2, "C6 前置：两个通道在列");
        if (list != nullptr) {
            list->setCurrentRow(1); // 触发对通道 4 的重算
        }
        check(!workflow2.feature_channels.empty() && workflow2.feature_channels.back() == 4,
              "C6 前置：切通道后按通道 4 计算", [&] {
                  std::string all;
                  for (const int c : workflow2.feature_channels) {
                      all += std::to_string(c) + ",";
                  }
                  return all.empty() ? "无调用" : all;
              }());
    }

    // C5：特征计算失败 → 状态行带稳定原因，不画假曲线。
    {
        ScriptWorkflow failing;
        failing.file_info = make_file_info();
        failing.fa_ok = false;
        dva::ui::shell::AnalysisCompareDialog failing_dialog;
        failing_dialog.open_for(row, &failing);
        check(failing_dialog.status_text().contains(QStringLiteral("feature_failed")),
              "C5 特征计算失败的原因上屏", failing_dialog.status_text().toStdString());
        // 失败路径也必须收忙碌态——否则用户面对的是一个永远转圈的窗口。
        check(!failing_dialog.is_busy(), "C11 失败路径同样收起忙碌态");
    }

    // C8：不可分析通道在列表里禁用（不静默隐藏）。
    {
        check(channel_list != nullptr, "C8 前置：通道列表在位");
        if (channel_list != nullptr && channel_list->count() == 2) {
            const QListWidgetItem *disabled = channel_list->item(1);
            check(disabled != nullptr && !(disabled->flags() & Qt::ItemIsEnabled),
                  "C8 无样本通道列表项禁用");
        }
    }

    // ================= C9：最近文件表"详情"入口 =================
    {
        ScriptWorkflow wf;
        wf.file_info = make_file_info();
        dva::ui::shell::ShellContext ctx;
        FakeFilesPipeline pipeline;
        pipeline.st.assembled = true;
        pipeline.rows.push_back(
                make_row("a.dxd", "D:/data/a.dxd", dva::application::FileParseState::kParsed));
        pipeline.rows.push_back(
                make_row("b.dxd", "D:/data/b.dxd", dva::application::FileParseState::kPending));
        ctx.set_pipeline(&pipeline);
        ctx.set_offline_workflow(&wf);
        dva::ui::shell::SourceDataPage page(ctx);
        page.refresh();

        int detail_buttons = 0;
        const QList<ElaPushButton *> buttons = page.findChildren<ElaPushButton *>();
        for (ElaPushButton *btn : buttons) {
            if (btn->text() == QString::fromUtf8(dva::ui::shell::str::kBtnDetail)) {
                ++detail_buttons;
                btn->click();
            }
        }
        check(detail_buttons == 1, "C9 只有一个可点的详情（kParsed 行；kPending 行不放假入口）",
              std::to_string(detail_buttons));
        dva::ui::shell::AnalysisCompareDialog *opened =
                page.findChild<dva::ui::shell::AnalysisCompareDialog *>();
        check(opened != nullptr && opened->has_file(), "C9 点击 → 窗口打开并锚定文件");
    }

    // ================= C10：导航隐藏 + 路由保留 =================
    {
        const dva::ui::shell::RouteSpec &spec =
                dva::ui::shell::route_spec(dva::ui::shell::Route::kOnlineAnalysis);
        check(!spec.in_navigation, "C10 在线分析不进导航（T-UI-022）");
        check(dva::ui::shell::route_of("online") == dva::ui::shell::Route::kOnlineAnalysis,
              "C10 路由键 online 仍可解析（页面保留）");
    }

    // ============ C13：新增日志打点不改变重算次数 ============
    // C11/C12 已被既有「忙碌层 / 只读入口」用例占用，S2 新用例顺延为 C13/C14。
    {
        ScriptWorkflow wf2;
        wf2.file_info = make_file_info();
        dva::ui::shell::AnalysisCompareDialog d2;
        d2.open_for(make_row("a.dxd", "D:/data/a.dxd", dva::application::FileParseState::kParsed),
                    &wf2);
        // **基线已变（S1，2026-11-10）**：旧实现里一次 recompute 调
        // `run_feature_analysis` **两次**——主面板一次，`fill_signal_panels()` 给对比
        // 分析页原信号列再算一次（同通道、同区间、同特征，纯重复计算）。
        // S1 起 `render_overview` 把刚算出来的三件套直接交给原信号列，
        // 所以是 **1 次特征 / 1 次频谱**。
        //
        // 判据保留的意图没变：**首屏重算次数不得因日志打点或异步化而增加**。
        check(wf2.feature_ids.size() == 1 && wf2.spectrum_channels.size() == 1,
              "C13 首屏只算一次特征与一次频谱（对比列复用首屏结果，不重算）",
              std::to_string(wf2.feature_ids.size()) + " / "
                      + std::to_string(wf2.spectrum_channels.size()));
    }

    // ============ C14：13 个项目 x 20 项可见特征 -> FeatureId 映射 ============
    // 下表逐字来自 dva/config/TestItems.ini 的 [TestResultValue] 13 行（0-based），
    // 已 +1 换算为 FeatureId 1..35（2026-11-10 实测：13 行并集恰好 = {1..35}）。
    // 关键：显示子集位置 != FeatureId（项目 0 的第 17 项对应 id=18 而不是 17），
    // 只测特征 16「裕度因子」发现不了这种错位。
    {
        static const char *const kRows[13] = {
            "1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,18,19,21,23",
            "1,2,3,4,5,6,7,8,9,10,17,20,21,23,24,25,26,32,33,35",
            "1,2,3,4,5,6,7,8,9,10,11,14,15,16,19,20,31,32,34,35",
            "1,2,3,4,5,6,7,8,9,10,11,12,13,15,18,21,22,23,27,29",
            "1,2,3,4,5,6,7,8,9,10,17,20,21,23,24,25,26,33,34,35",
            "1,2,3,4,5,6,7,8,9,10,11,14,15,16,19,28,30,31,32,35",
            "1,2,3,4,5,6,7,8,9,10,13,14,15,17,24,25,30,33,34,35",
            "1,2,3,4,5,6,7,8,9,10,12,16,19,20,21,28,29,31,32,34",
            "1,2,3,4,5,6,7,8,9,10,13,14,15,17,24,25,30,33,34,35",
            "1,2,3,4,5,6,7,8,9,10,12,16,19,20,21,28,29,31,32,34",
            "1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,22,23,27,31,33",
            "1,2,3,4,5,6,7,8,9,10,11,12,13,14,18,21,22,23,26,29",
            "1,2,3,4,5,6,7,8,9,10,17,19,21,23,24,25,30,32,34,35",
        };
        ScriptWorkflow wf3;
        wf3.file_info = make_file_info();
        const FileInfo base = make_file_info();
        std::vector<std::vector<int>> expected(13);
        std::set<int> covered;
        for (int item = 0; item < 13; ++item) {
            std::vector<int> ids;
            const std::string text(kRows[item]);
            std::size_t pos = 0;
            while (pos < text.size()) {
                const std::size_t comma = text.find(',', pos);
                const std::string part = text.substr(
                        pos, comma == std::string::npos ? std::string::npos : comma - pos);
                ids.push_back(std::stoi(part));
                covered.insert(ids.back());
                if (comma == std::string::npos) {
                    break;
                }
                pos = comma + 1;
            }
            expected[static_cast<std::size_t>(item)] = ids;
            FileInfo info = base;
            info.visible_features.clear();
            for (const int id : ids) {
                FeatureInfo f;
                f.id = id;
                f.label_zh = QString::number(id);
                info.visible_features.push_back(f);
            }
            wf3.item_infos.push_back(info);
        }
        check(wf3.item_infos.size() == 13, "C14 前置：13 组项目可见特征已注入");
        check(covered.size() == 35, "C14 13 组可见特征并集恰好 = 35 项",
              std::to_string(covered.size()));

        int mapped = 0;
        int mapping_errors = 0;
        int submitted = 0;
        int submit_errors = 0;
        for (int item = 0; item < 13; ++item) {
            dva::ui::shell::AnalysisCompareDialog d3;
            dva::application::FileRow r =
                    make_row("a.dxd", "D:/data/a.dxd", dva::application::FileParseState::kParsed);
            r.test_item_index = item;
            d3.open_for(r, &wf3);
            QListWidget *list = find_list(&d3, QStringLiteral("特征参数"));
            if (list == nullptr || list->count() != 20) {
                ++mapping_errors;
                continue;
            }
            for (int row_idx = 0; row_idx < 20; ++row_idx) {
                ++mapped;
                const int stored = list->item(row_idx)->data(Qt::UserRole).toInt();
                if (stored
                    != expected[static_cast<std::size_t>(item)]
                               [static_cast<std::size_t>(row_idx)]) {
                    ++mapping_errors;
                }
            }
            // 每个项目再实测一次「跳号位置」的真实提交：证明 recompute 提交的
            // 是 FeatureId 而不是列表行号（第 17 项起，项目 0 的 id 从 18 开始跳号）。
            wf3.feature_ids.clear();
            list->setCurrentRow(19);
            ++submitted;
            if (wf3.feature_ids.empty()
                || wf3.feature_ids.back() != expected[static_cast<std::size_t>(item)][19]) {
                ++submit_errors;
            }
        }
        check(mapped == 260, "C14 逐项覆盖 13 x 20 = 260 个显示位", std::to_string(mapped));
        check(mapping_errors == 0, "C14 每个显示位存的是 FeatureId（不是列表行号）",
              std::to_string(mapping_errors));
        check(submitted == 13 && submit_errors == 0,
              "C14 13 个项目各实测一次跳号位置，提交值等于 FeatureId",
              std::to_string(submit_errors));
    }

    // ============ C15：异步打开的忙碌层阶段与取消按钮（S1） ============
    //
    // 用 `deferred` 替身把"回调何时到"交给用例，复现真实时序：
    // `open_for` 返回时解析还没完成，界面必须已经在转。
    {
        ScriptWorkflow wf4;
        wf4.file_info = make_file_info();
        wf4.deferred = true;
        dva::ui::shell::AnalysisCompareDialog d4;
        d4.show();
        d4.open_for(make_row("a.dxd", "D:/data/a.dxd", dva::application::FileParseState::kParsed),
                    &wf4);

        check(d4.is_busy(), "C15 open_for 返回后仍在忙碌态（异步，不再阻塞调用方）");
        check(d4.busy_text().contains(QStringLiteral("解析")),
              "C15 忙碌文案处于解析阶段", d4.busy_text().toStdString());

        QPushButton *btn = d4.busy_cancel_button();
        check(btn != nullptr && btn->isVisible(), "C15 取消按钮可见");
        if (btn != nullptr) {
            // **几何居中**：中心与遮罩（父控件）中心水平差 ≤ 2 px。
            QWidget *overlay = btn->parentWidget();
            const int overlay_center = overlay != nullptr ? overlay->width() / 2 : 0;
            const int btn_center = btn->geometry().center().x();
            check(std::abs(btn_center - overlay_center) <= 2,
                  "C15 取消按钮水平居中（A-6）",
                  std::to_string(btn_center) + " vs " + std::to_string(overlay_center));
            check(btn->text() == QStringLiteral("停止解析"),
                  "C15 解析阶段按钮文案是「停止解析」", btn->text().toStdString());
        }

        wf4.flush_open();
        check(d4.busy_text().contains(QStringLiteral("计算")),
              "C15 解析完成后切到计算阶段", d4.busy_text().toStdString());
        if (btn != nullptr) {
            check(btn->text() == QStringLiteral("取消计算"),
                  "C15 计算阶段按钮文案是「取消计算」", btn->text().toStdString());
        }

        wf4.flush_overview();
        check(!d4.is_busy(), "C15 首屏结果到达后收起忙碌层");
    }

    // ============ C16：取消把请求透传到工作流，且迟到的结果不画 ============
    {
        ScriptWorkflow wf5;
        wf5.file_info = make_file_info();
        wf5.deferred = true;
        dva::ui::shell::AnalysisCompareDialog d5;
        d5.show();
        d5.open_for(make_row("a.dxd", "D:/data/a.dxd", dva::application::FileParseState::kParsed),
                    &wf5);
        QPushButton *btn = d5.busy_cancel_button();
        check(btn != nullptr, "C16 前置：取消按钮在位");
        if (btn != nullptr) {
            btn->click();
        }
        check(!wf5.cancelled.empty(), "C16 取消按钮把 cancel 透传给工作流",
              std::to_string(wf5.cancelled.size()));
        check(!d5.is_busy(), "C16 取消后立即收起忙碌层（不挂着等一个可能不来的终态）");
        check(d5.status_text().contains(QStringLiteral("取消")),
              "C16 状态行写明已取消", d5.status_text().toStdString());

        // 迟到的结果必须被丢弃：遮罩不能自己再弹回来，状态行也不能被覆盖。
        wf5.flush_open();
        check(!d5.is_busy(), "C16 取消后迟到的打开回调不再改 UI");
    }

    if (g_failures == 0) {
        std::printf("\nP9_ANALYSIS_COMPARE_WINDOW_PASSED\n");
        return 0;
    }
    std::printf("\nP9_ANALYSIS_COMPARE_WINDOW_FAILED: %d\n", g_failures);
    return 1;
}
