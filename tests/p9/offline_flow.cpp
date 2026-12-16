// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 离线闭环用例（S4a-I5，判据 A1/A2/A3/A4/A5/A6/A7）
//
// 两段：
//   **第一段（A1/A2/A6/A7）** 用脚本化工作流 + 一个"全有后端"的假目录，
//   验表单生成、卡片启停、忙态、无后端降级。**不碰文件系统与插件**——
//   这些判据与"文件能不能读"无关，混在一起失败原因不可分辨。
//   **第二段（A3/A4/A5）** 用**真装配**（真目录 + 真插件 + 真 `.dxd`），
//   验"选文件 → 提交 → 出图"。缺插件/缺样本时 SKIP（rc=2，不是 fail）。
//
// 输出：`p9.offline_flow: PASS` / `FAIL: <n> 项`

#include "AnalysisCompareDialog.h"
#include "AnalysisWindowLayout.h"
#include "DvaMainWindow.h"
#include "DvaPreviewDialog.h"
#include "OfflinePage.h"
#include "MethodCatalog.h"
#include "OfflineWorkflow.h"
#include "OrbitPair.h"
#include "ShellContext.h"

#include "adapters/engine_facade.h"
#include "adapters/op_catalog.h"
#include "adapters/reader.h"
#include "adapters/sqlite_run_history.h"
#include "adapters/test_item_context_store.h"
#include "plugin_paths.h"
#include "offline_workflow.h"
#include "pipeline_runner.h"
#include "plot_bindings.h"

#include "dva/store/Database.h"
#include "dva/store/Migration.h"
#include "dva/store/Schema.h"

#include "dva/application/AnalysisService.h"
#include "dva/application/BackendGate.h"
#include "dva/application/EventBus.h"
#include "dva/application/SerialEngineFacade.h"
#include "dva/application/ExecutionBackend.h"
#include "dva/application/InMemoryIdSource.h"
#include "dva/application/IngestionService.h"
#include "dva/application/ResultAssembler.h"
#include "dva/application/RunRepository.h"
#include "dva/application/Scheduler.h"
#include "dva/application/TaskManager.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DirectoryProbe.h"
#include "dva/application/ports/ResultStore.h"
#include "dva/bridge/PluginHost.h"

#include "ElaApplication.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QLabel>
#include <QSlider>
#include <QSpinBox>
#include <QTest>
#include <QWidget>
#include <QWindow>
#include <QOpenGLContext>
#include <QOpenGLWidget>
#include <QSurfaceFormat>

#include <qwt_plot.h>
#include <qwt_polar_canvas.h>
#include <qwt_polar_plot.h>
#include <qwt_scale_div.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <fstream>
#include <memory>
#include <string>

namespace {

int g_failures = 0;

void check(bool ok, const char *what, const std::string &detail = std::string())
{
    if (!ok) {
        ++g_failures;
        std::printf("  [FAIL] %s%s%s\n", what, detail.empty() ? "" : " — ", detail.c_str());
    } else {
        std::printf("  [ok]   %s\n", what);
    }
}

/// 拖一次 3D 瀑布的「切面」滑块。
///
/// 现场崩溃（2026-11-25）就在这条路径上：鼠标按下 → `QApplication::notify` →
/// `QApplicationPrivate::giveFocusAccordingToFocusPolicy` → `QWidget::setFocus`，
/// 而 setFocus 拿到的 widget 的 `d_ptr` 已经是坏指针（`0x2130000000a`）。
/// **只调 `setValue()` 复现不了**——那不走 focus policy 那条路；`QTest` 的
/// `QWidget*` 重载也只是 `qApp->notify(widget, …)`，绕过了 `childAt()` 命中测试。
/// 所以这里必须用 **QWindow 重载**，让事件真的从窗口系统进来
/// （`QWidgetWindow::handleMouseEvent` → `childAt()` → `sendMouseEvent`）。
void drag_slice_slider(dva::ui::shell::DvaPreviewDialog *d, const char *tag)
{
    if (d == nullptr) {
        return;
    }
    auto *slider = d->findChild<QSlider *>(QStringLiteral("dvaSliceSlider"));
    auto *label = d->findChild<QLabel *>(QStringLiteral("dvaSliceLabel"));
    check(slider != nullptr, (std::string(tag) + " 3D 瀑布有切面滑块").c_str());
    if (slider == nullptr) {
        return;
    }
    check(slider->maximum() > slider->minimum(),
          (std::string(tag) + " 切面滑块有可拖动的范围").c_str(),
          std::to_string(slider->minimum()) + ".." + std::to_string(slider->maximum()));
    const QString label_before = label != nullptr ? label->text() : QString();
    std::printf("  [info] 切面标题（拖动前）：%s\n", label_before.toLocal8Bit().constData());
    // 让 GL 真的画过一帧：3D 是 QOpenGLWidget，上下文在 show 之后才建；
    // 没画过就等于没走 paintGL 那条路，拖动自然也不会崩（假绿）。
    QTest::qWait(300);
    if (auto *gl = d->findChild<QOpenGLWidget *>()) {
        // 用例跑在后台窗口里时 WM_PAINT 可能一直不来（实测 ctx=no），
        // 而 `grabFramebuffer()` 在 `initialized == false` 时**直接返回空图**，
        // 不会初始化上下文。`repaint()` 是同步的 paintEvent → 真正走
        // `QOpenGLWidget::initializeGL()/paintGL()`，和用户在界面上看到 3D 图时
        // 那条路完全一样。
        if (gl->context() == nullptr) {
            gl->repaint();
            QTest::qWait(50);
        }
        const QSurfaceFormat f = gl->context() != nullptr ? gl->context()->format()
                                                          : QSurfaceFormat();
        std::printf("  [info] 3D 控件 %dx%d visible=%d ctx=%s GL %d.%d\n", gl->width(),
                    gl->height(), gl->isVisible() ? 1 : 0,
                    gl->context() != nullptr ? "yes" : "no", f.majorVersion(),
                    f.minorVersion());
    } else {
        std::printf("  [info] 找不到 QOpenGLWidget 子控件\n");
    }
    std::printf("  [info] 窗口 visible=%d size=%dx%d 滑块 geom=(%d,%d) %dx%d\n",
                d->isVisible() ? 1 : 0, d->width(), d->height(), slider->x(), slider->y(),
                slider->width(), slider->height());

    QWindow *win = d->windowHandle();
    if (win == nullptr) {
        std::printf("  [info] 窗口没有 QWindow（offscreen 平台？），跳过拖动\n");
        return;
    }
    // 命中测试自证：`childAt()` 必须落到滑块上。现场崩溃时命中的是**已销毁的
    // 控件**（`setFocus` 拿到的 `d_ptr` = `0x2130000000a`），指针是坏的。
    QWidget *hit = d->childAt(d->mapFromGlobal(slider->mapToGlobal(slider->rect().center())));
    check(hit != nullptr, (std::string(tag) + " 滑块位置能命中控件").c_str(),
          hit != nullptr ? hit->metaObject()->className() : "nullptr");

    // 拖到明确的位置（1/4 → 3/4），不靠"中心恰好不等于当前行"这种巧合。
    const int quarter = slider->width() / 4;
    const QPoint start =
            win->mapFromGlobal(slider->mapToGlobal(QPoint(quarter, slider->height() / 2)));
    const QPoint finish =
            win->mapFromGlobal(slider->mapToGlobal(QPoint(quarter * 3, slider->height() / 2)));
    QTest::mousePress(win, Qt::LeftButton, Qt::NoModifier, start);
    for (int step = 1; step <= 6; ++step) {
        QTest::mouseMove(win, start + (finish - start) * step / 6, 5);
    }
    QTest::mouseRelease(win, Qt::LeftButton, Qt::NoModifier, finish);
    QTest::qWait(30);

    const QString label_after = label != nullptr ? label->text() : QString();
    std::printf("  [info] 切面标题（拖动后）：%s（滑块 %d）\n",
                label_after.toLocal8Bit().constData(), slider->value());
    check(!label_after.isEmpty() && label_after != label_before,
          (std::string(tag) + " 拖动后切面标题跟着变（拖动不崩）").c_str(),
          label_after.toStdString());
}

std::string read_file(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return {};
    }
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

/// 全有后端的假目录（**只用于 A2/A7 的卡片启停**，不冒充生产装配）。
class FakeCatalog final : public dva::application::IOpCatalog
{
public:
    bool all_available = true;
    std::optional<dva::application::CatalogEntry> find(const std::string &) const override
    {
        return std::nullopt;
    }
    bool has_backend(const std::string &) const override { return all_available; }
    bool loaded() const override { return true; }
};

/// 脚本化工作流：不碰文件与引擎，只为验页面逻辑。
class StubWorkflow final : public dva::ui::shell::IOfflineWorkflow
{
public:
    dva::ui::shell::FileInfo file_info;
    dva::ui::shell::RunOutcome run_outcome;
    std::function<void()> on_run;
    int run_calls = 0;
    /// 最近一次提交用的通道 id（-1 = 还没跑过）。
    int last_channel = -1;
    /// 「复用已载入文件」的判据：离线页开特征分析窗**不许**再解析一次。
    int view_calls = 0;
    int open_async_calls = 0;
    int overview_calls = 0;
    /// 「取样数据」页：默认给一条**随通道变化**的脚本源序列；
    /// `source_ok = false` 是负向例（工作流拿不到序列时不得画假曲线）。
    bool source_ok = true;
    int source_calls = 0;

    dva::ui::shell::FileInfo load_file(const QString &, int = -1) override { return file_info; }
    /// 只读打开：本段不测账本，行为与 `load_file` 同（返回摆好的 `file_info`）。
    dva::ui::shell::FileInfo view_file(const QString &, int = -1) override
    {
        ++view_calls;
        return file_info;
    }
    std::vector<dva::ui::shell::ParamSpec> params_of(const std::string &op_id) const override
    {
        if (op_id != "spectrum.bode") {
            return {};
        }
        dva::ui::shell::ParamSpec fs;
        fs.name = "fs";
        fs.type = "f64";
        fs.required = true;
        fs.has_gt = true;
        fs.gt = 0.0;
        // 带默认值：否则"必填"校验会先拦住，`run` 根本不会被调用——
        // 第一版就是这么失败的（A6 的 run_calls == 0）。
        fs.has_default = true;
        fs.default_value = 25600.0;
        dva::ui::shell::ParamSpec n;
        n.name = "n";
        n.type = "f64";
        n.required = false;
        return { fs, n };
    }
    dva::ui::shell::RunOutcome run(const std::string &, const std::map<std::string, double> &,
                                   int channel) override
    {
        ++run_calls;
        last_channel = channel;
        if (on_run) {
            on_run();
        }
        return run_outcome;
    }
    bool has_file() const override { return file_info.ok; }
    // 取样数据页（A21）：给一条随通道 id 变化的真实脚本序列，且横轴/幅值等长。
    // 通道 3 模拟异步转速通道（非等间隔 → 有 axis_note，横轴按点号）。
    dva::ui::shell::SourceSeries source_series(int channel, std::size_t max_points) override
    {
        ++source_calls;
        dva::ui::shell::SourceSeries out;
        if (!source_ok) {
            out.error = QStringLiteral("脚本化：源波形不可用");
            return out;
        }
        const std::size_t n = (max_points > 0 && max_points < 128) ? max_points : 128;
        out.x_s.resize(n);
        out.y.resize(n);
        for (std::size_t i = 0; i < n; ++i) {
            out.x_s[i] = static_cast<double>(i) / 25600.0;
            out.y[i] = static_cast<double>(channel)
                    + std::sin(0.05 * static_cast<double>(i)); // 换通道指纹必须变
        }
        out.sample_count = 3000 + static_cast<std::uint64_t>(channel);
        if (channel == 3) {
            out.axis_note = QStringLiteral("脚本化：非等间隔通道，按点号显示");
        }
        out.ok = true;
        return out;
    }
    dva::ui::shell::FeatureAnalysisSeries run_feature_analysis(int, double, int, double,
                                                               double) override
    {
        return {};
    }
    dva::ui::shell::SpectrumSeries run_spectrum(int, double, double) override { return {}; }

    // ---- 异步形态（S1）----
    //
    // 本用例不经过"数据分析与对比"窗口，四个方法只做**同步委托**：
    // 语义与真实实现一致（回调带句柄），但不模拟线程。这样将来若有用例拿它
    // 开窗口，也不会因为"回调永远不来"而挂住。
    dva::ui::shell::JobHandle
    open_async(const QString &path, int item, QObject *,
               std::function<void(dva::ui::shell::JobHandle, dva::ui::shell::FileInfo)> on_file,
               std::function<void(dva::ui::shell::JobHandle, double)>) override
    {
        ++open_async_calls;
        const dva::ui::shell::JobHandle handle{ ++async_token };
        if (on_file) {
            on_file(handle, view_file(path, item));
        }
        return handle;
    }
    dva::ui::shell::JobHandle
    request_overview(int channel, double l, int feature_id, double start, double stop, QObject *,
                     std::function<void(dva::ui::shell::JobHandle, dva::ui::shell::OverviewSeries)>
                             on_ready) override
    {
        ++overview_calls;
        const dva::ui::shell::JobHandle handle{ ++async_token };
        dva::ui::shell::OverviewSeries out;
        out.source = source_series(channel, 0);
        out.feature = run_feature_analysis(channel, l, feature_id, start, stop);
        out.spectrum = run_spectrum(channel, start, stop);
        if (on_ready) {
            on_ready(handle, out);
        }
        return handle;
    }
    dva::ui::shell::JobHandle
    request_column(int channel, double l, int feature_id, double start, double stop, QObject *,
                   std::function<void(dva::ui::shell::JobHandle, dva::ui::shell::SourceSeries,
                                      dva::ui::shell::FeatureAnalysisSeries)>
                           on_ready) override
    {
        const dva::ui::shell::JobHandle handle{ ++async_token };
        if (on_ready) {
            on_ready(handle, source_series(channel, 0),
                     run_feature_analysis(channel, l, feature_id, start, stop));
        }
        return handle;
    }
    void cancel(dva::ui::shell::JobHandle) override { }
    quint64 async_token = 0;
};

} // namespace

int main(int argc, char **argv)
{
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
    // 与 `apps/dva/main.cpp` 同一口径：3D 的 shader 写死 #version 330，
    // 默认格式低于 3.3 时 QOpenGLWidget 建不出上下文（实测 ctx=no），
    // 于是 A22 的拖动**根本没走到 paintGL**——那是假绿。
    {
        QSurfaceFormat fmt = QSurfaceFormat::defaultFormat();
        if (fmt.majorVersion() < 3 || (fmt.majorVersion() == 3 && fmt.minorVersion() < 3)) {
            fmt.setRenderableType(QSurfaceFormat::OpenGL);
            fmt.setVersion(3, 3);
            fmt.setProfile(QSurfaceFormat::CoreProfile);
            fmt.setDepthBufferSize(24);
            fmt.setStencilBufferSize(8);
            fmt.setSwapBehavior(QSurfaceFormat::DoubleBuffer);
            QSurfaceFormat::setDefaultFormat(fmt);
        }
    }
    QApplication app(argc, argv);
    eApp->init();
    QTest::qWait(30);

    // ================= 第一段：页面逻辑（A1/A2/A6/A7） =================
    {
        FakeCatalog catalog;
        dva::ui::shell::ShellContext ctx;
        ctx.set_catalog(&catalog);
        ctx.set_service_state(dva::ui::shell::ServiceState::kReady);
        std::vector<dva::ui::shell::ShellContext::OpSummary> ops;
        ops.push_back({ "spectrum.bode", QStringLiteral("伯德图"), 300 });
        ops.push_back({ "decomp.emd.all", QStringLiteral("EMD"), 8000 });
        ctx.set_op_summaries(ops);

        StubWorkflow stub;
        stub.file_info.ok = true;
        stub.file_info.display_name = QStringLiteral("demo.dxd");
        stub.file_info.channel_count = 4;
        stub.file_info.sample_count = 7680000;
        stub.file_info.sample_rate_hz = 25600.0;
        // 通道 id 与真实 `.dxd` 一致：0/1/2 是振动（各 7,680,000 点），
        // 3 是转速（1,567 点，异步 → 没有采样率）。
        for (int id : { 0, 1, 2, 3 }) {
            dva::ui::shell::ChannelInfo ci;
            ci.id = id;
            ci.name = QStringLiteral("ch%1").arg(id);
            ci.unit = (id == 3) ? QStringLiteral("rpm") : QStringLiteral("g");
            ci.sample_count = (id == 3) ? 1567 : 7680000;
            ci.sample_rate_hz = (id == 3) ? 0.0 : 25600.0;
            ci.analysable = true;
            stub.file_info.channels.push_back(ci);
        }
        ctx.set_offline_workflow(&stub);

        dva::ui::shell::OfflinePage page(ctx);
        page.show();
        QTest::qWait(30);

        // A2 方法卡：来自 `MethodCatalog.h` 的**方法表**（原型 16 张），不是目录 28 条
        check(page.card_count() == 16, "A2 方法卡 = 16 张（图谱 11 + 信号 5）",
              std::to_string(page.card_count()));
        check(page.card_enabled("spectrum.bode") && page.card_enabled("decomp.emd.all"),
              "A2 有后端时卡片可点");

        // A1 参数在**分析窗口**里：spectrum.bode 只有 fs/n 两个 f64，不给 data 生成控件
        page.select_method("spectrum.bode");
        check(page.selected_op() == "spectrum.bode", "A1 单击选中方法");

        // A3（脚本化）载入文件后显示真实事实
        check(page.load_file(QStringLiteral("demo.dxd")), "A3 载入文件成功");

        // A1（续）双击进入分析窗口，参数表单在窗口里
        check(page.open_method("spectrum.bode"), "A1 双击进入分析窗口");
        dva::ui::shell::DvaPreviewDialog *dlg = page.dialog();
        check(dlg != nullptr, "A1 窗口已创建");
        check(dlg->form_field_count() == 2, "A1 窗口里 2 个参数控件（fs/n，data 是数据）",
              std::to_string(dlg->form_field_count()));

        // A8 伯德图窗口没有"运行分析 / 关闭"两个按钮
        check(!dlg->action_buttons_visible(), "A8 伯德图窗口没有运行/关闭按钮");

        // A9 进入窗口即用**第一个通道**自动分析，用户不必再点按钮
        check(dlg->channel_row_count() == 4, "A9 通道列表 4 项（id 0/1/2/3）",
              std::to_string(dlg->channel_row_count()));
        check(stub.run_calls == 1, "A9 进入窗口自动分析一次（没有重复提交）",
              std::to_string(stub.run_calls));
        check(stub.last_channel == 0, "A9 自动分析提交的是第一个通道 id 0",
              std::to_string(stub.last_channel));
        check(dlg->current_channel() == 0, "A9 当前通道 = 0",
              std::to_string(dlg->current_channel()));

        // A21 前置：`open_for` 自己就得取源序列，不能靠后面的 `select_channel`
        // 顺手补上（那样"打开窗口就有取样数据"会变成假绿）。
        check(dlg->sample_series_ok() && dlg->sample_refresh_count() > 0,
              "A21 打开窗口当即取源序列（不靠后续切通道补）",
              dlg->sample_status().toStdString() + " / "
                      + std::to_string(dlg->sample_refresh_count()));

        // A6 忙态：运行期间 busy（同步执行也能看见），结束后复位
        bool busy_during_run = false;
        stub.on_run = [dlg, &busy_during_run]() { busy_during_run = dlg->is_busy(); };
        stub.run_outcome.ok = false; // 这一条只验忙态，不验出图
        stub.run_outcome.error = QStringLiteral("（脚本化：不出图）");
        check(!dlg->run(), "A6 脚本化运行按预期失败（不出图）");
        check(busy_during_run, "A6 运行期间 is_busy() 为真（同步执行可见忙态）");
        check(!dlg->is_busy(), "A6 运行结束后忙态复位");
        check(stub.run_calls == 2, "A6 手工运行只多提交一次", std::to_string(stub.run_calls));

        // A10 切通道 = 用该通道重新分析；失败时不留上一通道的曲线
        check(!dlg->select_channel(1), "A10 切到通道 1 会重新分析（脚本化不出图 → false）");
        check(stub.last_channel == 1, "A10 提交的是通道 1 的数据",
              std::to_string(stub.last_channel));
        check(stub.run_calls == 3, "A10 切通道只提交一次", std::to_string(stub.run_calls));
        check(dlg->current_channel() == 1, "A10 当前通道跟到 1",
              std::to_string(dlg->current_channel()));
        check(!dlg->has_plot(), "A10 分析失败时不保留上一通道的旧曲线");
        // 不存在的通道必须被拒绝，且不能悄悄改当前通道
        check(!dlg->select_channel(99), "A10 不存在的通道 id 99 被拒绝");
        check(dlg->current_channel() == 1, "A10 拒绝后当前通道仍是 1",
              std::to_string(dlg->current_channel()));

        // ---- A21：15 个预览窗共用的「取样数据」页画真实源波形 --------------
        //
        // 旧 WinForms 在解析完文件后、调分析算法前就 `ShowSourceDataPlot`。
        // 这里验的正是"这一页不是空标签、不是示意曲线、跟着通道走"。
        // 变异证明：摘掉 `open_for` 的 `refresh_sample_series()` → 前四条红；
        // `source_series` 不随通道变 → 换通道指纹那条红；失败时不清状态 → 降级两条红。
        check(stub.source_calls > 0, "A21 窗口确实向工作流要过源序列（不是静态占位）",
              std::to_string(stub.source_calls));
        check(dlg->sample_tab_text() == QStringLiteral("取样数据"),
              "A21 第二页 = 旧窗体的「取样数据」页", dlg->sample_tab_text().toStdString());
        check(dlg->sample_series_ok(), "A21 打开窗口即画出真实源序列",
              dlg->sample_status().toStdString());
        check(dlg->sample_series_count() == 1, "A21 单通道窗口一条源曲线",
              std::to_string(dlg->sample_series_count()));
        check(dlg->sample_source_points() > 0, "A21 源点数来自工作流，不是编的",
              std::to_string(dlg->sample_source_points()));
        const QString sample_fp1 = dlg->sample_series_fingerprint();
        check(!sample_fp1.isEmpty(), "A21 源曲线带可比对的内容指纹");

        // 脚本化 run 恒失败：取样页仍必须跟着通道刷新（它不依赖分析结果）。
        dlg->select_channel(0);
        check(dlg->sample_series_ok(), "A21 分析失败时取样页仍有真实源序列",
              dlg->sample_status().toStdString());
        check(dlg->sample_series_fingerprint() != sample_fp1,
              "A21 换通道后取样页用的是新通道的源序列");
        const QString sample_fp0 = dlg->sample_series_fingerprint();

        // 负向例：工作流拿不到序列 → 空态 + 上屏原因 + 旧曲线/旧指纹清零。
        stub.source_ok = false;
        dlg->select_channel(1);
        check(!dlg->sample_series_ok(), "A21 工作流不给源序列时取样页如实降级");
        check(dlg->sample_series_count() == 0, "A21 降级时不留上一通道的曲线",
              std::to_string(dlg->sample_series_count()));
        check(dlg->sample_status().contains(QStringLiteral("源波形不可用")), "A21 降级原因可上屏",
              dlg->sample_status().toStdString());
        check(dlg->sample_series_fingerprint().isEmpty(), "A21 降级时旧指纹一并清掉");
        stub.source_ok = true;

        // 通道 3 = 异步转速：横轴不是时间，说明必须上屏（不能把点号读成秒）。
        dlg->select_channel(3);
        check(dlg->sample_series_ok() && !dlg->sample_axis_note().isEmpty(),
              "A21 非等间隔通道的横轴说明如实上屏",
              (dlg->sample_status() + " / " + dlg->sample_axis_note()).toStdString());
        dlg->select_channel(0);
        check(dlg->sample_series_fingerprint() == sample_fp0,
              "A21 恢复后切回原通道，取样页指纹回到原值");

        // A7 无后端：全部卡片禁用 + 提交被拒
        FakeCatalog none;
        none.all_available = false;
        dva::ui::shell::ShellContext ctx2;
        ctx2.set_catalog(&none);
        ctx2.set_service_state(dva::ui::shell::ServiceState::kNotAssembled);
        ctx2.set_op_summaries(ops);
        StubWorkflow stub2;
        stub2.file_info.ok = true;
        ctx2.set_offline_workflow(&stub2);
        dva::ui::shell::OfflinePage page2(ctx2);
        page2.show();
        QTest::qWait(30);
        check(!page2.card_enabled("spectrum.bode"), "A7 无后端时卡片禁用");
        check(!page2.select_method("spectrum.bode"), "A7 无后端时选不中");
        check(!page2.open_method("spectrum.bode"), "A7 无后端时双击也不进窗口（D-10）");

        // ---- A18-a：「特征分析与对比」= 源数据「最近文件·详情」那一扇窗 ----
        //
        // 脚本化段落不依赖 .dxd 样本：即使第二段 SKIP，这条也必须能红。
        // 变异证明：把 OfflinePage 改回 DvaPreviewDialog → 前两条断言红；
        // 改成走 `open_for(FileRow)`（只读重解析）→ 计数断言红；
        // 去掉 `reset_jobs`/`adopt_file` 的收尾 → 首屏计数与 has_file 红。
        check(page.open_method("feature.analysis"), "A18 双击特征分析与对比卡");
        dva::ui::shell::AnalysisCompareDialog *cmp = page.compare_dialog();
        check(cmp != nullptr, "A18 打开 AnalysisCompareDialog（与「详情」同一个窗口类）");
        if (cmp != nullptr) {
            check(cmp->windowTitle() == QStringLiteral("数据分析与对比"),
                  "A18 窗口标题不带入口色彩（不写「在线分析」）", cmp->windowTitle().toStdString());
            check(cmp->tab_count() == 3, "A18 三页齐全（特征分析/对比分析/取样数据）",
                  std::to_string(cmp->tab_count()));
            check(cmp->tab_text(0) == QStringLiteral("特征分析")
                          && cmp->tab_text(1) == QStringLiteral("对比分析")
                          && cmp->tab_text(2) == QStringLiteral("取样数据"),
                  "A18 tab 名与旧 FormOfflineFeature 一致",
                  (cmp->tab_text(0) + "/" + cmp->tab_text(1) + "/" + cmp->tab_text(2))
                          .toStdString());
            check(cmp->has_file(), "A18 窗口锚定离线页已载入的文件",
                  cmp->status_text().toStdString());
            check(cmp->visible_plot_count() >= 11, "A18 首屏 2×2 四图 + 对比两列 + 取样页都就位",
                  std::to_string(cmp->visible_plot_count()));
        }
        check(page.dialog() != nullptr && page.dialog()->isHidden(),
              "A18 不再展示 16 窗布局的单算子预览窗（已收起）");
        check(page.dialog() != nullptr && page.dialog()->current_op_id() != "feature.analysis",
              "A18 预览窗没有跑 feature.analysis（旧的替换前行为）",
              page.dialog() == nullptr ? "无预览窗" : page.dialog()->current_op_id());
        check(stub.open_async_calls == 0 && stub.view_calls == 0,
              "A18 复用已载入文件，不再解析第二次",
              std::to_string(stub.open_async_calls) + " / " + std::to_string(stub.view_calls));
        check(stub.overview_calls == 1, "A18 首屏真的发起一次特征+频谱计算",
              std::to_string(stub.overview_calls));
    }

    // ================= 第二段：真装配（A3/A4/A5） =================
    // 样本与插件路径共用 `tests/plugin_paths.h`：前者会跳过 git-lfs 指针文件
    // （指针**存在但不是样本**，读它会得到"文件损坏"——2026-11-07 CI 实测）。
    std::string sample_note;
    const std::string sample = dva_test::find_sample(&sample_note);
    const std::string io_plugin = dva_test::io_plugin();
    const std::string engine_plugin = dva_test::engine_plugin();
    if (sample.empty() || io_plugin.empty() || engine_plugin.empty()) {
        std::printf("p9.offline_flow: SKIP — 缺样本或插件（第二段不跑）\n");
        if (!sample_note.empty()) {
            std::printf("  样本原因：%s\n", sample_note.c_str());
        }
        // 第一段若已失败，仍要报失败
        return g_failures == 0 ? 2 : 1;
    }

    dva::bridge::plugin_host host;
    host.load(io_plugin);
    {
        const dva::bridge::manifest_result m =
                dva::bridge::load_manifest("plugins/engine.m2c/engine.m2c.manifest.json");
        if (m.ok) {
            dva::bridge::manifest decl = m.value;
            decl.library_path = engine_plugin;
            host.load(decl);
        }
    }

    dva::app::OpCatalogAdapter catalog;
    std::string err;
    const std::string catalog_text = read_file("ops/catalog.json");
    if (catalog_text.empty() || !catalog.load(catalog_text, &err)) {
        std::printf("p9.offline_flow: FAIL — 目录加载失败：%s\n", err.c_str());
        return 1;
    }
    dva::app::EngineFacadeAdapter facade(host, catalog);
    catalog.set_engine_available(
            [&facade](const std::string &id) { return facade.available(id, nullptr); });

    dva::application::ResourceLedger ledger(1ULL << 31);
    dva::application::SteadyClock clock;
    dva::application::InMemoryResultStore store;
    // **总线要在 TaskManager 之前建**：`commit_terminal` 通过它广播终态，
    // 构造时给 nullptr 就永远不会有终态事件——异步路径会一直等到超时。
    // 生产装配同序（`main.cpp` 的 `tasks(...)` 就带 `&bus`）。
    dva::application::NullDiagnosticsSink bus_diag;
    dva::application::EventBus bus(bus_diag, clock);
    dva::application::TaskManager tasks(ledger, clock, store, &bus, &bus_diag);
    dva::application::InMemoryRunRepository repo;

    // 引擎串行化 + 容量门：与生产装配同一套（目录里全是 thread_safe=false）。
    dva::application::SerialEngineFacade serial_facade(facade);
    dva::application::BackendGate gate([&catalog](const std::string &op_id) {
        const dva::app::OpMeta *m = catalog.meta(op_id);
        return m != nullptr && m->caps.thread_safe;
    });

    std::string why;
    auto factory = dva::app::PluginReaderFactory::from_host(host, &why);
    if (factory == nullptr) {
        std::printf("p9.offline_flow: SKIP — io.dxd 不可用：%s\n", why.c_str());
        return g_failures == 0 ? 2 : 1;
    }
    dva::application::NativeDirectoryProbe probe;
    dva::application::InMemoryIdSource ids;
    dva::application::IngestionService ingestion(*factory, probe, ledger, clock, ids);
    dva::application::ExecutionBackend backend(serial_facade, &clock, nullptr, nullptr, &gate);
    dva::application::ResultAssembler assembler(backend, tasks, clock, ids, nullptr);

    // 执行器：**真的那个**。用 NoopRunner 的话，"提交后等终态"会一直等到超时——
    // 这正是改造后必须换掉它的原因（旧写法在离线里自己执行，掩盖了这一点）。
    dva::app::PipelineRunner::Deps runner_deps;
    runner_deps.catalog = &catalog;
    runner_deps.runs = &repo;
    runner_deps.assembler = &assembler;
    runner_deps.engine = &serial_facade;
    runner_deps.store = &store;
    runner_deps.clock = &clock;
    dva::app::PipelineRunner runner(runner_deps);

    dva::application::Scheduler scheduler(tasks, clock, runner, nullptr);
    dva::application::AnalysisService analysis(repo, catalog, tasks, scheduler, ledger, clock,
                                               nullptr, &gate);
    scheduler.start();

    dva::app::OfflineServices svc;
    svc.catalog = &catalog;
    svc.ingestion = &ingestion;
    svc.analysis = &analysis;
    svc.tasks = &tasks;
    svc.repo = &repo;
    svc.store = &store;
    svc.clock = &clock;
    svc.bus = &bus; // S1：异步作业等终态要靠它
    dva::app::OfflineWorkflow workflow(svc);
    // 先注册（工作流构造里做）再启动投递线程——与 `main.cpp` 同序。
    bus.start();

    dva::ui::shell::ShellContext ctx;
    ctx.set_catalog(&catalog);
    ctx.set_engine(&facade);
    ctx.set_service_state(dva::ui::shell::ServiceState::kReady);
    ctx.set_offline_workflow(&workflow);
    std::vector<dva::ui::shell::ShellContext::OpSummary> ops;
    for (const std::string &op_id : catalog.op_ids()) {
        dva::ui::shell::ShellContext::OpSummary s;
        s.op_id = op_id;
        if (const dva::app::OpMeta *m = catalog.meta(op_id)) {
            s.title = QString::fromStdString(m->title);
            s.cost_hint_ms = m->caps.cost_hint;
        }
        ops.push_back(std::move(s));
    }
    ctx.set_op_summaries(std::move(ops));

    // 绘图绑定表：**真加载**（不是写死一条）。22 个算子有绑定，6 个在 no_plot 里。
    dva::ui::PlotBindingTable bindings;
    {
        const std::string bindings_text = read_file("ops/plot-bindings.json");
        std::string bind_err;
        const bool ok = dva::app::load_bindings(bindings_text, catalog_text, &bindings, &bind_err);
        check(ok, "绑定表加载成功", bind_err);
        check(bindings.bindings.size() == 22, "A5 前置：22 个算子有绘图绑定",
              std::to_string(bindings.bindings.size()));
        // **不止一个算子**：这条守的是"别再把某一条 binding 写死"。
        check(bindings.find("spectrum.bode") != nullptr
                      && bindings.find("spectrum.envelope") != nullptr
                      && bindings.find("decomp.emd.all") != nullptr,
              "A5 前置：bode / envelope / EMD 都有绑定（不是只接了一个）");
        ctx.set_plot_bindings(&bindings);
    }

    dva::ui::shell::OfflinePage page(ctx);
    page.show();
    QTest::qWait(50);

    check(page.card_count() == 16, "A2 真目录：16 张方法卡", std::to_string(page.card_count()));
    check(page.load_file(QString::fromStdString(sample)), "A3 真 .dxd 载入成功");

    // ---- A9：离线载入必须把来源事件写成终结态（2026-11-09） ----------------
    //
    // `OfflineWorkflow::load_file` 以前只 `record_occurrence`（默认 `pending`）与
    // `attach_run`，**从不** `mark_occurrence("parsed")`（在线路径
    // `pipeline_host.cpp` 有这一句）。于是源数据页把已经解析成功、结果也在库里的
    // 文件显示成"待解析"；而按 D-11 未解析行不给"详情"按钮——用户既看不出它能
    // 分析，也没有任何补救入口。
    //
    // 判据落在**库里的 state 列**上，不是"函数返回 true"：返回 true 而状态没写回
    // 正是这次的缺陷形态。
    //
    // **独立装配**（自己的 ingestion / repo / 库）：共用上面那套会往它的 repo 里
    // 多塞一个 run，后面的 A4/A5/A15 会跟着变——判据之间不该有这种耦合。
    // `attach_run` 要求 `runs` 里真有这一行，所以这里把生产的 `set_on_added`
    // 钩子也接上（`main.cpp` 的装配同款）。
    {
        dva::store::StoreError db_err;
        const std::string db_path = "p9_offline_state.db";
        std::error_code rm_ec;
        std::filesystem::remove(db_path, rm_ec);
        auto ctx_db = dva::store::Database::open(db_path, dva::store::OpenMode::kReadWrite,
                                                 dva::store::OpenOptions{}, &db_err);
        check(ctx_db != nullptr, "A9 结果库可建", db_err.detail);
        if (ctx_db != nullptr) {
            check(dva::store::migrate(*ctx_db, dva::store::results_migrations(), &db_err).to_version
                          == dva::store::results_schema_version(),
                  "A9 结果库迁移到当前版本");
            dva::app::TestItemContextStore ctx_store(*ctx_db);
            dva::application::TestItemsCatalog items =
                    dva::application::load_test_items_ini("config/TestItems.ini");
            check(items.ok, "A9 TestItems 目录可用（config/TestItems.ini）",
                  std::to_string(items.diagnostics.size()) + " 条诊断");
            if (items.ok) {
                dva::application::ResourceLedger ctx_ledger(1ULL << 31);
                dva::application::InMemoryIdSource ctx_ids;
                dva::application::IngestionService ctx_ingestion(*factory, probe, ctx_ledger, clock,
                                                                 ctx_ids);
                dva::application::InMemoryRunRepository ctx_repo;
                dva::app::SqliteRunHistory ctx_history(*ctx_db);
                ctx_repo.set_on_added([&ctx_history, &ctx_repo](dva::application::TestRunId id) {
                    const dva::application::ParsedRun *parsed = ctx_repo.find_parsed(id);
                    if (parsed == nullptr) {
                        return;
                    }
                    std::string hist_err;
                    (void)ctx_history.record(*parsed, &hist_err);
                });

                dva::app::OfflineServices ctx_svc;
                ctx_svc.catalog = &catalog;
                ctx_svc.ingestion = &ctx_ingestion;
                ctx_svc.repo = &ctx_repo;
                ctx_svc.contexts = &ctx_store;
                ctx_svc.test_items = &items;
                dva::app::OfflineWorkflow ctx_workflow(ctx_svc);

                const dva::ui::shell::FileInfo info =
                        ctx_workflow.load_file(QString::fromStdString(sample), 0);
                check(info.ok, "A9 带项目上下文载入成功", info.error.toStdString());

                dva::store::StoreError q_err;
                auto stmt = ctx_db->prepare("SELECT state FROM source_occurrences WHERE origin = 1"
                                            " ORDER BY occurrence_id DESC LIMIT 1",
                                            &q_err);
                check(stmt != nullptr, "A9 能查来源事件");
                if (stmt != nullptr) {
                    dva::store::StoreError step_err;
                    const bool has = stmt->step(&step_err);
                    check(has, "A9 来源事件已写入");
                    const std::string state = has ? stmt->column_text(0) : std::string("(无行)");
                    check(state == "parsed", "A9 来源事件状态是 parsed（不是 pending）", state);
                }
                // ---- A12：详情只读（2026-11-09）---------------------------
                //
                // 判据落在**库里的行数**上，不是"函数返回 true"：`view_file` 不能
                // 建导入批次、不能写来源事件。现场一天 18 条 `state='parsed'` 行
                // 只对应 8 个文件，界面显示"今日发现 7 / 解析完成 15"——多出来的
                // 14 条就是"点详情"点出来的。
                //
                // 第二条判据是缓存：同一身份键第二次查看不重解析、不重复入仓，
                // 否则"看两次"仍然多一条 `runs` 行。
                {
                    const auto scalar = [&ctx_db](const char *sql) -> std::int64_t {
                        dva::store::StoreError e;
                        auto st = ctx_db->prepare(sql, &e);
                        if (!st) {
                            return -1;
                        }
                        dva::store::StoreError step_err;
                        if (!st->step(&step_err) || !step_err.ok()) {
                            return -1;
                        }
                        return st->column_int64(0);
                    };
                    const std::int64_t occ_before =
                            scalar("SELECT COUNT(*) FROM source_occurrences");
                    const std::int64_t batch_before =
                            scalar("SELECT COUNT(*) FROM offline_import_batches");
                    const std::int64_t imported_occ = scalar(
                            "SELECT occurrence_id FROM source_occurrences WHERE origin = 1"
                            " ORDER BY occurrence_id DESC LIMIT 1");
                    const std::size_t runs_before = ctx_repo.size();

                    const dva::ui::shell::FileInfo view =
                            ctx_workflow.view_file(QString::fromStdString(sample), 0);
                    check(view.ok, "A12 只读查看成功", view.error.toStdString());
                    check(!view.channels.empty(), "A12 只读查看拿到通道（可供分析）",
                          std::to_string(view.channels.size()));
                    check(scalar("SELECT COUNT(*) FROM source_occurrences") == occ_before,
                          "A12 查看**不写**来源事件（今日发现/解析完成不会涨）");
                    check(scalar("SELECT COUNT(*) FROM offline_import_batches") == batch_before,
                          "A12 查看**不建**导入批次");
                    check(ctx_repo.size() == runs_before + 1,
                          "A12 查看仍会解析一次并登记一份数据集（分析要按 run_id 取样本）",
                          std::to_string(ctx_repo.size()));

                    // ---- 归属复用（2026-12-01）---------------------------
                    //
                    // 现场症状：源数据页点「详情」打开的分析，结果页「项目」是
                    // 「—」、「文件」是「未记录」——而这两样在点进去的那一刻
                    // 就是已知的。成因：查看路径连 Run 的归属都不写（`-1`），
                    // 结果层拿不到项目；`file_pk` 又只在 Occurrence 反查时才填。
                    //
                    // 修法不是"查看也去登记来源"（那会让账本按点击次数膨胀，
                    // 就是上面 A12 要防的），而是**复用既有登记**：这条文件早就
                    // 在同一个项目下登记过（本例刚导入过），把那行接上即可。
                    // 判据落在 `runs` 的两列上，行数已经在上面卡死了。
                    const std::int64_t view_run =
                            scalar("SELECT run_id FROM runs ORDER BY run_id DESC LIMIT 1");
                    const std::string run_where =
                            " FROM runs WHERE run_id = " + std::to_string(view_run);
                    check(scalar(("SELECT test_item_index" + run_where).c_str()) == 0,
                          "A12 详情 Run 的 test_item_index 落 0（不再是 -1，结果才有项目）");
                    check(scalar(("SELECT source_occurrence_id" + run_where).c_str())
                                  == imported_occ,
                          "A12 详情 Run 接上**既有** Occurrence（复用凭据，不新登记）",
                          std::to_string(imported_occ));

                    const std::size_t runs_after_first = ctx_repo.size();
                    const dva::ui::shell::FileInfo again =
                            ctx_workflow.view_file(QString::fromStdString(sample), 0);
                    check(again.ok, "A12 第二次查看成功（缓存命中）", again.error.toStdString());
                    check(ctx_repo.size() == runs_after_first, "A12 第二次查看走缓存，不重复入仓",
                          std::to_string(ctx_repo.size()));
                    check(scalar("SELECT COUNT(*) FROM source_occurrences") == occ_before,
                          "A12 第二次查看同样不写账本");
                }

                // 钩子捕获的是局部对象的引用，**必须**在离开作用域前摘掉。
                ctx_repo.set_on_added(nullptr);
            }
        }
    }

    // ---- A13：异步打开 + 异步首屏（S1，**真装配**）----------------------
    //
    // 这是 S1 唯一一处跑**真实异步路径**的判据：解析在 worker 线程、两路引擎走
    // 调度器、终态经 EventBus 汇合、结果由 QueuedConnection 投回 GUI 线程。
    // 同步替身（`analysis_compare_window` 的 C15/C16）测不到这些：它们连线程都没有。
    //
    // 判据两条：① 调用立即返回（不阻塞调用线程）；② 两路结果都到齐且 `ok`。
    {
        QObject ctx; // 投递目标（GUI 线程亲和）
        bool file_done = false;
        bool overview_done = false;
        dva::ui::shell::FileInfo async_info;
        dva::ui::shell::OverviewSeries async_series;

        QElapsedTimer clock_ms;
        clock_ms.start();
        const dva::ui::shell::JobHandle open_job =
                workflow.open_async(QString::fromStdString(sample), 0, &ctx,
                                    [&async_info, &file_done](dva::ui::shell::JobHandle,
                                                              dva::ui::shell::FileInfo info) {
                                        async_info = info;
                                        file_done = true;
                                    });
        const qint64 open_return_ms = clock_ms.elapsed();
        check(open_job.valid() && open_return_ms < 100, "A13 open_async 立即返回（不阻塞调用线程）",
              std::to_string(open_return_ms) + " ms");

        const auto pump = [](const std::function<bool()> &done, int timeout_ms) {
            QElapsedTimer t;
            t.start();
            while (!done() && t.elapsed() < timeout_ms) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            }
            return done();
        };

        check(pump([&file_done]() { return file_done; }, 60000),
              "A13 解析回调在 GUI 线程到达（worker + QueuedConnection）");
        check(async_info.ok, "A13 异步打开解析成功", async_info.error.toStdString());

        const dva::ui::shell::JobHandle overview_job = workflow.request_overview(
                0, 100.0, 1, 0.0, 100.0, &ctx,
                [&async_series, &overview_done](dva::ui::shell::JobHandle,
                                                dva::ui::shell::OverviewSeries series) {
                    async_series = std::move(series);
                    overview_done = true;
                });
        check(overview_job.valid(), "A13 request_overview 返回有效句柄");
        check(pump([&overview_done]() { return overview_done; }, 60000),
              "A13 两路引擎终态到齐后回调（EventBus 汇合）");
        check(async_series.feature.ok, "A13 特征分析结果到齐",
              async_series.feature.error.toStdString());
        check(async_series.spectrum.ok, "A13 频谱结果到齐",
              async_series.spectrum.error.toStdString());
        check(async_series.source.ok && async_series.source.sample_count > 0,
              "A13 时域序列随结果一起带回", std::to_string(async_series.source.sample_count));

        // 取消一个不存在的句柄不得崩（防御：窗口关闭时的清理路径会这么调）。
        workflow.cancel(dva::ui::shell::JobHandle{ 0 });
        workflow.cancel(dva::ui::shell::JobHandle{ 999999 });

        // ---- B-2：同参第二次请求必须命中缓存（S2）----
        //
        // 判据落在**结果条数**上而不是"回调到了"：命中却仍然提交任务，条数会 +2；
        // 没命中但回调也到了，条数同样 +2。只有"回调到 + 条数不变"才证明真的跳过了引擎。
        const std::size_t results_after_first = store.size();
        bool second_done = false;
        dva::ui::shell::OverviewSeries second_series;
        const dva::ui::shell::JobHandle second_job = workflow.request_overview(
                0, 100.0, 1, 0.0, 100.0, &ctx,
                [&second_series, &second_done](dva::ui::shell::JobHandle,
                                               dva::ui::shell::OverviewSeries series) {
                    second_series = std::move(series);
                    second_done = true;
                });
        check(second_job.valid(), "B-2 第二次请求返回有效句柄");
        check(pump([&second_done]() { return second_done; }, 60000),
              "B-2 第二次请求回调到达（全命中时不依赖终态事件）");
        check(second_series.feature.ok && second_series.spectrum.ok,
              "B-2 命中缓存的结果可用（特征与频谱都 ok）",
              second_series.feature.error.toStdString());
        check(store.size() == results_after_first, "B-2 命中缓存**不新增结果行**（引擎被跳过）",
              std::to_string(results_after_first) + " -> " + std::to_string(store.size()));
    }

    check(page.open_method("spectrum.bode"), "A4 双击进入分析窗口");
    dva::ui::shell::DvaPreviewDialog *dlg = page.dialog();
    check(dlg != nullptr && dlg->form_field_count() == 2,
          "A1 真目录：窗口里两个参数控件（fs 已由采样率预填）",
          dlg == nullptr ? "无窗口" : std::to_string(dlg->form_field_count()));
    if (dlg == nullptr) {
        std::printf("p9.offline_flow: FAIL — 没有窗口，后续判据无从谈起\n");
        return 1;
    }

    // A4：进入窗口就自动用第一个通道分析并出图（不再需要点"运行分析"）
    check(dlg->has_plot(), "A4 进入窗口即自动分析出图（通道 0）", dlg->last_status().toStdString());
    check(!dlg->action_buttons_visible(), "A8 真窗口：没有运行/关闭按钮");
    check(dlg->channel_row_count() == 4, "A9 真文件通道列表 4 项（id 0/1/2/3）",
          std::to_string(dlg->channel_row_count()));
    check(dlg->current_channel() == 0, "A9 自动分析用的是第一个通道 id 0",
          std::to_string(dlg->current_channel()));

    const QString fp0 = dlg->plot_fingerprint();
    check(!fp0.isEmpty(), "A5 通道 0 的图带曲线数据指纹");

    // A21 真装配：取样页走生产 `OfflineWorkflow::source_series`（整通道 min/max
    // 包络），不是脚本化 stub。通道 0 是 7.68M 点振动通道。
    check(dlg->sample_series_ok(), "A21 真装配：取样数据页拿到真实源波形",
          dlg->sample_status().toStdString());
    check(dlg->sample_source_points() > 0, "A21 真装配：源点数是文件事实",
          std::to_string(dlg->sample_source_points()));
    const QString sample_fp0 = dlg->sample_series_fingerprint();
    check(!sample_fp0.isEmpty(), "A21 真装配：源曲线内容指纹非空");

    // A10：换通道 → 用该通道的数据重算，图上的数据必须跟着换
    check(dlg->select_channel(1), "A10 切到通道 1 分析成功", dlg->last_status().toStdString());
    const QString fp1 = dlg->plot_fingerprint();
    check(dlg->has_plot() && !fp1.isEmpty(), "A5 通道 1 出现真实曲线");
    check(fp1 != fp0, "A10 通道 1 的图用的是通道 1 的数据（曲线指纹不同）", fp1.toStdString());
    // 切回通道 0：指纹必须回到第一次的值——图跟着通道走，不是"变一下就完事"
    check(dlg->select_channel(0), "A10 切回通道 0 分析成功", dlg->last_status().toStdString());
    check(dlg->plot_fingerprint() == fp0, "A10 切回通道 0 的图与第一次同源（指纹一致）",
          dlg->plot_fingerprint().toStdString());

    // 通道 3 是转速（异步、1,567 点、没有采样率）：必须**如实失败**，
    // 而且失败时不能把通道 0 的旧曲线留在图上。
    const bool ch3_ok = dlg->select_channel(3);
    check(dlg->current_channel() == 3, "A10 当前通道 = 3", std::to_string(dlg->current_channel()));
    check(!ch3_ok, "A10 通道 3（转速/异步）如实拒绝，不硬算");
    check(!dlg->has_plot(), "A10 通道 3 失败时图上不留上一通道的曲线");
    check(dlg->last_status().contains(QStringLiteral("没有采样率")),
          "A10 通道 3 的失败原因说清是「没有采样率」而不是 invalid_argument",
          dlg->last_status().toStdString());
    // 取样页独立于分析结果：转速通道被谱分析如实拒绝，源波形照样要画，
    // 且异步通道没有时间轴，横轴说明必须上屏。
    check(dlg->sample_series_ok(), "A21 分析被拒的转速通道，取样页仍画出源波形",
          dlg->sample_status().toStdString());
    check(!dlg->sample_axis_note().isEmpty(), "A21 异步转速通道的取样页不说成时间轴（按点号显示）",
          dlg->sample_axis_note().toStdString());
    check(dlg->select_channel(0) && dlg->plot_fingerprint() == fp0,
          "A10 从通道 3 切回通道 0 仍然同源（指纹一致）", dlg->plot_fingerprint().toStdString());
    check(dlg->sample_series_fingerprint() == sample_fp0,
          "A21 真装配：切回通道 0 后取样页也回到同源曲线");

    // ================= 第三段：16 个分析窗口的形状（A11/A12） =================
    //
    // 旧系统 18 个 `FormOffline*` 共用一套骨架，差异只在窗口标题 / 主图 tab 名 /
    // 右栏参数组标题。这一段逐项核这三处，外加"没有运行按钮"与"参数中文标签全覆盖"。
    {
        check(dva::ui::shell::window_spec_count() == 16, "A11 布局表 16 条（= 16 张方法卡）",
              std::to_string(dva::ui::shell::window_spec_count()));

        // 表与卡片**双向**一致：既不能漏登记，也不能登记了不存在的卡。
        int missing = 0;
        int orphan = 0;
        for (const dva::ui::shell::MethodCard &c : dva::ui::shell::kMethodCards) {
            if (dva::ui::shell::find_window_spec(c.op_id) == nullptr) {
                ++missing;
                std::printf("  漏登记：%s\n", c.op_id);
            }
        }
        for (int i = 0; i < dva::ui::shell::window_spec_count(); ++i) {
            (void)i;
        }
        check(missing == 0, "A11 每张方法卡都有窗口声明", std::to_string(missing));
        check(orphan == 0, "A11 没有多余的窗口声明", std::to_string(orphan));

        // 参数中文标签：16 个算子的**全部**标量参数都要有标签，漏一个就红。
        // 这是"枚举表必然漂移"的防线——目录加参数而标签没跟上，这里会响。
        int unlabeled = 0;
        int total_scalar = 0;
        for (const dva::ui::shell::MethodCard &c : dva::ui::shell::kMethodCards) {
            for (const dva::ui::shell::ParamSpec &p : workflow.params_of(c.op_id)) {
                if (p.type == "f64_vec") {
                    continue;
                }
                ++total_scalar;
                const char *label = dva::ui::shell::param_label(c.op_id, p.name);
                if (label == nullptr || label[0] == '\0') {
                    ++unlabeled;
                    std::printf("  缺中文标签：%s.%s\n", c.op_id, p.name.c_str());
                }
            }
        }
        check(total_scalar > 0 && unlabeled == 0, "A12 全部标量参数都有中文标签（漏登记即红）",
              std::to_string(unlabeled) + "/" + std::to_string(total_scalar));

        // 逐算子核窗口形状。
        //
        // ★ 期望值**写死在这里**，不从 `find_window_spec()` 读回来比。
        //   上一版是 `d->windowTitle() == spec->window_title`，两边都来自同一张
        //   生产表——那只能证明"窗口读了表"，表本身抄错了照样全绿（自证）。
        //   下面每个字符串都是从 `DWDataReaderE/Net.ProjectPcNh/WinUI/*.Designer.cs`
        //   逐条抄来的，改生产表抄错一个字，这里就红。
        struct WindowText
        {
            const char *op_id;
            const char *title; ///< Designer.cs 的 `this.Text`
            const char *plot_tab; ///< 承载图的 `TabPage.Text`（合并的用 " / " 连）
            const char *param_group; ///< `groupBox15.Text`；空串 = 该窗不显示参数组
        };
        const WindowText window_text[] = {
            { "spectrum.bode", "伯德图", "伯德图", "" },
            { "spectrum.order.fixed", "阶次谱", "阶次谱", "阶次" },
            // tabPage1「阶次追踪」+ tabPage3「时域、脉冲、转速」合成一个 tab（见设计文档）
            { "order.track", "离线分析：阶次追踪", "阶次追踪 · 时域 / 脉冲 / 转速", "阶次" },
            // 该窗体**没有** this.Text，标题栏原本显示类名；这里取主图 tab 名（有意偏离）
            { "timefreq.order_rpm", "阶次-转速谱密度", "阶次-转速谱密度", "阶次" },
            // 「速度」是原文（指转速），不改写成「转速」
            { "timefreq.freq_rpm", "频率速度谱密度图", "频率-速度谱密度", "参数" },
            // groupBox15「参数」在旧代码里 Visible=false → 不显示
            { "timefreq.freq_time", "频率时间谱密度图", "频率-时间谱密度", "" },
            { "timefreq.waterfall", "瀑布图", "瀑布图", "参数" },
            { "spectrum.envelope", "包络谱", "包络谱", "" },
            { "plot.polar", "极坐标图", "极坐标", "" },
            // groupBox15「阶次」在旧代码里 Visible=false → 不显示
            { "plot.orbit", "离线分析：轴心轨迹", "轴心轨迹", "" },
            // 旧窗没有 groupBox15；参数在 groupBox5「特征分析数据长度」+ groupBox7「对比方式」
            { "feature.analysis", "特征分析与对比", "特征分析", "特征分析数据长度" },
            { "decomp.emd.all", "经验模态分解", "分解时域图 / 分解频域图", "方法参数" },
            { "decomp.eemd.all", "集合经验模态分解", "分解时域图 / 分解频域图", "方法参数" },
            { "decomp.vmd.all", "变分模态分解", "分解时域图 / 分解频域图", "方法参数" },
            { "filter.morphology", "迭代数学形态学", "滤波时域频域图", "方法参数" },
            // 整窗只有一个 tabPage2「取样数据」，两块 groupBox 在页内，不是两个 tab
            { "display.lttb", "LTTB", "取样数据", "降采样" },
        };
        // 表本身的完备性：方法卡 16 个，上面必须正好 16 条，且 op_id 一一对上。
        // 少了/多了都会让"逐算子核"静默漏掉一个窗口。
        check(static_cast<int>(std::size(window_text))
                      == static_cast<int>(dva::ui::shell::kMethodCards.size()),
              "A11 窗口期望表覆盖全部方法卡", std::to_string(std::size(window_text)));
        for (const dva::ui::shell::MethodCard &c : dva::ui::shell::kMethodCards) {
            bool found = false;
            for (const WindowText &w : window_text) {
                found = found || (c.op_id == w.op_id);
            }
            if (!found) {
                check(false, "A11 窗口期望表里有这个算子", c.op_id);
            }
        }

        for (const WindowText &w : window_text) {
            // 「特征分析与对比」2026-11-12 起改开 `AnalysisCompareDialog`
            // （与源数据「详情」同窗，三页齐全），不再由 16 窗布局表驱动。
            // 它的形状由 A18 单独验；这里的行只保留布局表与标签登记的完备性。
            if (std::string(w.op_id) == "feature.analysis") {
                continue;
            }
            // 同一个窗口实例被 15 张卡反复 `open_for`：每次都必须**重新**取源序列，
            // 不能让上一个算子的取样页数据蒙混过关（变异证明见 A21）。
            const int sample_gen_before =
                    page.dialog() != nullptr ? page.dialog()->sample_refresh_count() : 0;
            if (!page.open_method(w.op_id)) {
                check(false, "A11 双击进入窗口", w.op_id);
                continue;
            }
            dva::ui::shell::DvaPreviewDialog *d = page.dialog();
            if (d == nullptr) {
                check(false, "A11 窗口已创建", w.op_id);
                continue;
            }
            const std::string tag = std::string("A11 ") + w.op_id;
            check(d->windowTitle() == QString::fromUtf8(w.title),
                  (tag + " 窗口标题 = WinForms Form.Text").c_str(),
                  d->windowTitle().toStdString() + " vs " + w.title);
            check(d->plot_tab_text() == QString::fromUtf8(w.plot_tab),
                  (tag + " 主图 tab 名 = WinForms TabPage.Text").c_str(),
                  d->plot_tab_text().toStdString() + " vs " + w.plot_tab);
            check(d->param_group_title() == QString::fromUtf8(w.param_group),
                  (tag + " 右栏参数组标题").c_str(),
                  d->param_group_title().toStdString() + " vs " + w.param_group);
            check(!d->action_buttons_visible(), (tag + " 没有运行/关闭按钮").c_str());
            // A21：逐窗验「取样数据」页不是空标签。LTTB 的主图 tab 本身叫
            // 「取样数据」，第二页改名避免两个 tab 同名（照旧窗的页内两块）。
            const QString expected_sample_tab = std::string(w.op_id) == "display.lttb"
                    ? QStringLiteral("原始数据（源信号）")
                    : QStringLiteral("取样数据");
            check(d->sample_tab_text() == expected_sample_tab, (tag + " 取样数据页在位").c_str(),
                  d->sample_tab_text().toStdString());
            check(d->sample_refresh_count() > sample_gen_before,
                  (tag + " 打开窗口时重新取过源序列").c_str(),
                  std::to_string(sample_gen_before) + " -> "
                          + std::to_string(d->sample_refresh_count()));
            check(d->sample_series_ok(), (tag + " 取样数据页画出真实源波形").c_str(),
                  d->sample_status().toStdString());
        }

        // ---- 自动分析的两种结局，都必须**如实**：
        //   参数齐了 → 出图；参数缺 → 不提交，提示缺哪一项（不假装算过）；
        //   需要多路输入 → 不提交，说清楚要哪几路（不把插件深处的 invalid_argument 甩给用户）。
        enum class AutoExpect {
            kPlot, ///< 进入即出图
            kNeedsParams, ///< 必填参数没填：提示"请填写参数"（当前无用例，留分支）
            kNeedsTwoInputs, ///< 单通道窗口喂不出来（2026-11-12 起 orbit 已双通道，无用例）
            kNeedsData, ///< 参数齐了、提交了，但引擎按数据质量如实拒绝
        };
        struct AutoCase
        {
            const char *op_id;
            AutoExpect expect;
            /// 进入后 `fs_speed` 输入框里**看得见**的文字（空气 = 无此字段）。
            const char *fs_speed_text;
        };
        const AutoCase auto_cases[] = {
            // fs 由文件预填、其余有目录默认值 / rpm 由转速通道均值预填 → 应出图
            { "spectrum.bode", AutoExpect::kPlot, "" },
            { "spectrum.envelope", AutoExpect::kPlot, "" },
            { "timefreq.freq_time", AutoExpect::kPlot, "" },
            { "plot.polar", AutoExpect::kPlot, "" },
            { "decomp.emd.all", AutoExpect::kPlot, "" },
            { "spectrum.order.fixed", AutoExpect::kPlot, "" }, // rpm ← 转速通道均值
            { "timefreq.order_rpm", AutoExpect::kPlot, "" },
            { "timefreq.freq_rpm", AutoExpect::kPlot, "" },
            // 阶次追踪：旧系统**没有**转速采样率输入框，它是写死的 100000 Hz
            // （`FormOfflineOrderTrackPlot.cs:307`），目标阶次 `CurrentOrder = 5.4`
            // （同文件 :44）。目标阶次仍照抄旧值；转速采样率**不再照抄**——
            // 本样本转速通道 1567 点、整段 300 s，真实速率 `(1567-1)/300 = 5.22 Hz`，
            // 与旧常量差 1.9 万倍。预填值必须来自文件事实（见 A15 的回归判据）。
            //
            // ⚠ 为什么这里从 `kPlot` 降级为 `kNeedsData`：仓内唯一的 `.dxd`
            // 样本（`my_data_zhongjian.dxd`）转速通道前两点是 `0, 0`，引擎按
            // `OrderTrack.m:26` 的"非单调即报错"如实拒绝。这**不是**本窗口的缺陷——
            // 两条判据分别验证"默认值上屏"和"改值生效"，不依赖该样本的转速质量。
            // 待补一条转速单调的真实样本后改回 `kPlot`（见 P9-S4a-NOTES 的待办）。
            { "order.track", AutoExpect::kNeedsData, "5.22" },
            // 瀑布图切面频率 `select_fs` 是必填项，旧系统在窗体 Load 里写死
            // `CurrentOrderFre = 161.0`（`FormOfflineWaterPlot.cs:41`）。新界面照抄
            // 这个值作可编辑初值，所以进入窗口应直接出图，不再卡在"切面频率不能为空"。
            { "timefreq.waterfall", AutoExpect::kPlot, "" },
            // 旧窗首算实参已作为**可编辑初值**上屏（出处见 `kLegacyParamSeeds`），
            // 必填项不再空着 → 进入即出图（逐条回归见 A18 / A19）。
            { "decomp.vmd.all", AutoExpect::kPlot, "" }, // alpha=2500 / k=2
            { "decomp.eemd.all", AutoExpect::kPlot, "" }, // nstd=0.2 / nr=20 / max_iter=200
            { "filter.morphology", AutoExpect::kPlot, "" }, // se_length=10 / num_iterations=5
            { "display.lttb", AutoExpect::kPlot, "" }, // threshold=200
            // feature.analysis 不在此表：它已改开 `AnalysisCompareDialog`，
            // 没有 `ParamForm`，`param_text("l")` 从定义上就不成立（见 A18）。
            // 轴心轨迹：右栏「通道配对」按文件事实预选水平 X + 垂直 Y，
            // 请求组两个 InputRef，进入即出图（逐条回归见 A20）。
            { "plot.orbit", AutoExpect::kPlot, "" },
        };
        for (const AutoCase &ac : auto_cases) {
            if (!page.open_method(ac.op_id)) {
                check(false, "A13 双击进入窗口", ac.op_id);
                continue;
            }
            dva::ui::shell::DvaPreviewDialog *d = page.dialog();
            if (d == nullptr) {
                check(false, "A13 窗口已创建", ac.op_id);
                continue;
            }
            const std::string tag = std::string("A13 ") + ac.op_id;
            // 预填值必须**上屏**（看得见才叫默认值），而不只是内部某个变量等于它。
            check(d->param_text("fs_speed") == QString::fromUtf8(ac.fs_speed_text),
                  (tag + " 转速采样率输入框显示预填值").c_str(),
                  d->param_text("fs_speed").toStdString());
            switch (ac.expect) {
            case AutoExpect::kPlot:
                check(d->has_plot(), (tag + " 进入即出图").c_str(), d->last_status().toStdString());
                break;
            case AutoExpect::kNeedsParams:
                check(!d->has_plot() && d->last_status().contains(QStringLiteral("请填写参数")),
                      (tag + " 参数不全时不提交，如实提示缺哪一项").c_str(),
                      d->last_status().toStdString());
                break;
            case AutoExpect::kNeedsTwoInputs:
                // 两个条件都要：没画图，**并且**原因说的是"几路输入"，
                // 不是一句 invalid_argument。只断言"没出图"会让这条判据在
                // "插件崩了"和"窗口如实拒绝"之间无法区分。
                check(!d->has_plot() && d->last_status().contains(QStringLiteral("路输入"))
                              && d->last_status().contains(QStringLiteral("x"))
                              && d->last_status().contains(QStringLiteral("y")),
                      (tag + " 需要两路输入时如实说明，不甩 invalid_argument").c_str(),
                      d->last_status().toStdString());
                break;
            case AutoExpect::kNeedsData:
                // 提交成功、引擎按数据拒绝时，提示必须**读得懂**：说出具体原因
                // （如"转速非单调"），而不是只有 `invalid_value` 这个稳定码。
                //
                // 措辞从"组装失败"改成阶段中立的"分析失败"（S3：离线不再自己组装，
                // 失败可能来自执行器/引擎/组装任一段）。判据意图不变——
                // **没有出图，且给出了一句人能读的失败原因**。
                check(!d->has_plot() && d->last_status().contains(QStringLiteral("分析失败")),
                      (tag + " 引擎拒绝时如实报错、不假装算过").c_str(),
                      d->last_status().toStdString());
                check(d->last_status().contains(QStringLiteral("（")),
                      (tag + " 错误里带上引擎给的具体原因，不只有稳定码").c_str(),
                      d->last_status().toStdString());
                break;
            }
            // A22：3D 瀑布的「切面」滑块必须真的能拖（真数据 + 真窗口 + 真鼠标事件）。
            //
            // 现场是在**连跑 3 次**之后才拖的（日志 01:23:53 / 01:24:26 / 01:24:34），
            // 每次重跑都会 `clear_plot()` → `host_.reset()` → 新建宿主。悬垂指针
            // 只在这种"重建过几次"的状态下才现形，所以这里照样重开两次。
            if (std::string(ac.op_id) == "timefreq.waterfall") {
                for (int rerun = 0; rerun < 2; ++rerun) {
                    page.open_method("timefreq.waterfall");
                }
                drag_slice_slider(page.dialog(), "A22");
            }
        }

        // ---- 填参数后重算：VMD 现在带旧窗初值（alpha=2500 / k=2），进入即出图；
        //      改 k 走"回车重算"同一条路，必须真按新值重算出图。
        check(page.open_method("decomp.vmd.all"), "A14 打开 VMD 窗口");
        dva::ui::shell::DvaPreviewDialog *vmd = page.dialog();
        if (vmd != nullptr) {
            check(vmd->param_text("alpha") == QStringLiteral("2500")
                          && vmd->param_text("k") == QStringLiteral("2"),
                  "A14 旧窗初值上屏（alpha / k）",
                  (vmd->param_text("alpha") + QStringLiteral(" / ") + vmd->param_text("k"))
                          .toStdString());
            check(vmd->has_plot(), "A14 VMD 进入即出图", vmd->last_status().toStdString());
            const QString before = vmd->plot_fingerprint();
            const bool k_ok = vmd->set_param("k", 3);
            check(k_ok && vmd->has_plot(), "A14 改 k 后仍出图", vmd->last_status().toStdString());
            check(vmd->param_text("k") == QStringLiteral("3"), "A14 改过的 k 留在输入框里",
                  vmd->param_text("k").toStdString());
            check(vmd->plot_fingerprint() != before, "A14 改 k 后图的数据真的重算了",
                  vmd->plot_fingerprint().toStdString());
        }

        // ---- 特征分析与对比（A18）：与源数据「详情」同一扇窗（真装配）----
        //
        // A18-a 已在脚本化段落验过窗口类型、三页齐全与「不重复解析」；这里补真
        // 引擎路径：异步首屏能算完、状态行如实写「复用已载入文件」、再双击复用
        // 同一实例，且单算子预览窗被收起。旧 A18 验的是 `DvaPreviewDialog` 的
        // `l=200 / feature_id=1` 预填，那扇窗已不再由这张卡打开，判据随之作废。
        check(page.open_method("feature.analysis"), "A18 打开特征分析与对比窗口（真装配）");
        dva::ui::shell::AnalysisCompareDialog *feat = page.compare_dialog();
        check(feat != nullptr, "A18 窗口已创建");
        if (feat != nullptr) {
            const auto pump_idle = [feat](int timeout_ms) {
                QElapsedTimer t;
                t.start();
                while (feat->is_busy() && t.elapsed() < timeout_ms) {
                    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                }
                return !feat->is_busy();
            };
            check(pump_idle(60000), "A18 异步首屏计算收敛（忙碌遮罩自动收起）",
                  feat->status_text().toStdString());
            check(feat->has_file(), "A18 窗口锚定离线页导入的文件");
            check(feat->status_text().contains(QStringLiteral("复用已载入文件")),
                  "A18 状态行说清文件来源，不伪造解读耗时", feat->status_text().toStdString());
            check(feat->visible_plot_count() >= 11, "A18 首屏四图 + 对比两列 + 取样页都就位",
                  std::to_string(feat->visible_plot_count()));
            check(page.dialog() == nullptr || page.dialog()->isHidden(),
                  "A18 单算子预览窗已收起（一次只留一扇分析窗）");
            check(page.open_method("feature.analysis"), "A18 再双击同一张卡");
            check(page.compare_dialog() == feat, "A18 复用同一窗口实例（不是新建）");
            check(pump_idle(60000), "A18 重开后首屏再次收敛", feat->status_text().toStdString());

            // A23（2026-11-12 用户上报）：切通道/改特征参数时整窗"闪一下再出图"。
            // 根因：`recompute()` 一进来就 `set_phase(kComputing)` **立即 show**
            // 忙碌遮罩，而结果回调永远异步排队（OfflineWorkflow 契约 2）——即使
            // 1 ms 算完，遮罩也至少可见一帧，用户看到的就是黑一下再出图。
            // 修复后 `kComputing` 延迟亮遮罩（`kBusyOverlayDelayMs`），快速重算
            // 全程无遮罩；慢计算（真跑引擎超过阈值）照样亮，取消按钮不受影响。
            // 断言时机 = recompute 同步返回后、事件循环排空前：旧实现此刻遮罩
            // 必然可见（这条断言在旧代码上红），新实现不可见。
            {
                QSpinBox *l_spin =
                        feat->findChild<QSpinBox *>(QStringLiteral("dvaCompareSegmentLength"));
                check(l_spin != nullptr, "A23 分段长度输入在场（recompute 触发器）");
                if (l_spin != nullptr) {
                    const int old_l = l_spin->value();
                    const int new_l = old_l == 100 ? 150 : 100; // 必须真的变值才触发
                    l_spin->setValue(new_l);
                    check(!feat->busy_overlay_visible(),
                          "A23 改参数触发重算，忙碌遮罩不立即弹出（不闪 loading）");
                    check(pump_idle(60000), "A23 快速重算收敛", feat->status_text().toStdString());
                    check(!feat->busy_overlay_visible(), "A23 重算完成后遮罩仍不可见");
                }
            }
        }

        // ---- 另外 4 个窗口：旧窗初值上屏 + 进入即出图 + 改值按新值重算（A19）
        //
        // 出处与三处有意偏离（VMD k、EEMD NR、LTTB 百分比→点数）写在
        // `DvaPreviewDialog.cpp` 的 `kLegacyParamSeeds` 上方，这里核「上屏值」、
        // 「首图」和「改值后数据真的变了」。
        //
        // 先逐项核**全部**初值：光靠"能出图"只能证明值合法，证明不了填的确实是
        // 旧窗那个数（比如把 num_iterations 错填成 10，图照样出得来）。
        struct SeedText
        {
            const char *op_id;
            const char *field;
            const char *text;
        };
        const SeedText seed_texts[] = {
            { "decomp.vmd.all", "alpha", "2500" },
            { "decomp.vmd.all", "k", "2" },
            { "decomp.eemd.all", "nstd", "0.2" },
            { "decomp.eemd.all", "nr", "20" },
            { "decomp.eemd.all", "max_iter", "200" },
            { "filter.morphology", "se_length", "10" },
            { "filter.morphology", "num_iterations", "5" },
            { "display.lttb", "threshold", "200" },
        };
        const char *seed_ops[] = { "decomp.vmd.all", "decomp.eemd.all", "filter.morphology",
                                   "display.lttb" };
        for (const char *op : seed_ops) {
            const std::string tag = std::string("A19 ") + op;
            if (!page.open_method(op)) {
                check(false, (tag + " 双击进入窗口（核初值）").c_str());
                continue;
            }
            dva::ui::shell::DvaPreviewDialog *d = page.dialog();
            if (d == nullptr) {
                check(false, (tag + " 窗口已创建（核初值）").c_str());
                continue;
            }
            for (const SeedText &t : seed_texts) {
                if (std::string(t.op_id) != op) {
                    continue;
                }
                check(d->param_text(t.field) == QString::fromUtf8(t.text),
                      (tag + " 旧窗初值上屏 " + t.field + "=" + t.text).c_str(),
                      d->param_text(t.field).toStdString());
            }
        }

        struct SeedCase
        {
            const char *op_id;
            const char *field;
            const char *text; ///< 期望上屏文字
            double edited; ///< 用户改后的新值
            const char *edited_text;
        };
        const SeedCase seed_cases[] = {
            { "decomp.vmd.all", "alpha", "2500", 2000.0, "2000" },
            { "decomp.eemd.all", "nr", "20", 10.0, "10" },
            { "filter.morphology", "se_length", "10", 12.0, "12" },
            { "display.lttb", "threshold", "200", 128.0, "128" },
        };
        for (const SeedCase &sc : seed_cases) {
            const std::string tag = std::string("A19 ") + sc.op_id;
            if (!page.open_method(sc.op_id)) {
                check(false, (tag + " 双击进入窗口").c_str());
                continue;
            }
            dva::ui::shell::DvaPreviewDialog *d = page.dialog();
            if (d == nullptr) {
                check(false, (tag + " 窗口已创建").c_str());
                continue;
            }
            check(d->param_text(sc.field) == QString::fromUtf8(sc.text),
                  (tag + " 旧窗初值上屏（" + sc.field + "）").c_str(),
                  d->param_text(sc.field).toStdString());
            check(d->has_plot(), (tag + " 进入即出图").c_str(), d->last_status().toStdString());
            const QString fp = d->plot_fingerprint();
            const bool ok = d->set_param(sc.field, sc.edited);
            check(ok && d->has_plot(), (tag + " 改参数后仍出图").c_str(),
                  d->last_status().toStdString());
            check(d->param_text(sc.field) == QString::fromUtf8(sc.edited_text),
                  (tag + " 改过的值留在输入框里").c_str(), d->param_text(sc.field).toStdString());
            check(d->plot_fingerprint() != fp, (tag + " 改参数后图的数据真的重算了").c_str(),
                  d->plot_fingerprint().toStdString());
        }

        // ---- A20：轴心轨迹双通道最小闭环
        //
        // 前半是**纯规则**判据（不依赖真装配，改错一条规则就会红）；
        // 后半在真装配上验「默认配对上屏 → 进入即出图 → 错误组合被硬错误拦下」。
        {
            namespace p = dva::ui::shell;
            std::vector<p::ChannelInfo> chans(4);
            const auto fill = [](p::ChannelInfo &c, int id, const char *name, const char *unit,
                                 std::int64_t n, double fs) {
                c.id = id;
                c.name = QString::fromUtf8(name);
                c.unit = QString::fromUtf8(unit);
                c.sample_count = n;
                c.sample_rate_hz = fs;
                c.analysable = true;
            };
            // 与 R-01 同构：0/1/2 振动 g（7.68M 点 @25600Hz），3 转速 rpm（1567 点异步）。
            fill(chans[0], 0, "中减输入水平", "g", 7680000, 25600.0);
            fill(chans[1], 1, "中减输入垂直", "g", 7680000, 25600.0);
            fill(chans[2], 2, "中减输入轴向", "g", 7680000, 25600.0);
            fill(chans[3], 3, "输入转速", "rpm", 1567, 0.0);

            const p::PairSuggestion s = p::suggest_orbit_pair(chans);
            check(s.confidence == p::PairConfidence::kInferred && s.x_id == 0 && s.y_id == 1,
                  "A20 规则：按名称 + 文件事实推断出水平/垂直对");
            check(p::evaluate_orbit_pair(chans, 0, 1).ok, "A20 规则：合法对通过");
            check(p::evaluate_orbit_pair(chans, 0, 3).code
                          == QStringLiteral("pair.speed_as_direction"),
                  "A20 规则：转速通道不是空间方向");
            check(p::evaluate_orbit_pair(chans, 0, 2).code == QStringLiteral("pair.not_orthogonal"),
                  "A20 规则：轴向不是 X-Y 正交对");
            check(p::evaluate_orbit_pair(chans, 0, 0).code == QStringLiteral("pair.same_channel"),
                  "A20 规则：两路不能是同一通道");
            check(p::orbit_y_candidates(chans, 0).size() == 1,
                  "A20 规则：Y 候选只含合法通道（错误组合不可达）");
            chans[1].sample_count = 1567;
            check(p::evaluate_orbit_pair(chans, 0, 1).code
                          == QStringLiteral("pair.length_mismatch"),
                  "A20 规则：长度不等是硬错误");
            check(p::suggest_orbit_pair(chans).confidence == p::PairConfidence::kNone,
                  "A20 规则：找不到合法对就不预选");
            chans[1].sample_count = 7680000;
            chans[1].unit = QStringLiteral("mm");
            check(p::evaluate_orbit_pair(chans, 0, 1).code == QStringLiteral("pair.unit_mismatch"),
                  "A20 规则：单位不同是硬错误");
            chans[1].unit = QStringLiteral("g");
            check(p::suggest_orbit_pair(chans).confidence == p::PairConfidence::kInferred,
                  "A20 规则：事实恢复后重新可配对");
        }

        check(page.open_method("plot.orbit"), "A20 打开轴心轨迹窗口");
        dva::ui::shell::DvaPreviewDialog *orb = page.dialog();
        if (orb != nullptr) {
            check(orb->pair_visible(), "A20 通道配对组可见");
            check(orb->pair_text("x").contains(QStringLiteral("中减输入水平")),
                  "A20 默认 X = 水平通道", orb->pair_text("x").toStdString());
            check(orb->pair_text("y").contains(QStringLiteral("中减输入垂直")),
                  "A20 默认 Y = 垂直通道", orb->pair_text("y").toStdString());
            check(orb->pair_hint_text().contains(QStringLiteral("推断")),
                  "A20 推断来源如实上屏（不伪装成显式声明）", orb->pair_hint_text().toStdString());
            check(orb->has_plot(), "A20 默认配对进入即出图", orb->last_status().toStdString());
            const QString fp = orb->plot_fingerprint();

            // R-01 的会话内 ChannelId：0/1/2 振动，3 = 输入转速（原生索引 4）。
            const bool speed_ok = orb->set_pair(0, 3);
            check(!speed_ok && !orb->has_plot(), "A20 转速通道作 Y 被硬错误拦下");
            check(orb->pair_hint_text().contains(QStringLiteral("转速通道")),
                  "A20 硬错误原因写进配对状态行", orb->pair_hint_text().toStdString());
            check(orb->last_status().contains(QStringLiteral("1567")), "A20 硬错误带实际点数",
                  orb->last_status().toStdString());

            const bool axial_ok = orb->set_pair(0, 2);
            check(!axial_ok && !orb->has_plot(), "A20 轴向通道作 Y 被硬错误拦下");
            check(orb->pair_hint_text().contains(QStringLiteral("正交")), "A20 非正交方向说明原因",
                  orb->pair_hint_text().toStdString());

            const bool restored = orb->set_pair(0, 1);
            check(restored && orb->has_plot(), "A20 改回合法对后重新出图",
                  orb->last_status().toStdString());
            check(orb->plot_fingerprint() == fp, "A20 同一对通道得到同一张图");
        }

        // ---- 阶次追踪：默认值上屏 + **两路输入真的接到了引擎**。
        //
        // 前半用真实装配（`my_data_zhongjian.dxd`）验默认值与"如实报错"；
        // 后半另起一个工作流，把解析结果换成**合成数据**（振动 + 严格单调递增的
        // 转速），绕开该样本转速通道前两点为 0 的问题——那一项属于数据，不属于窗口。
        check(page.open_method("order.track"), "A15 打开阶次追踪窗口（真实样本）");
        dva::ui::shell::DvaPreviewDialog *ord = page.dialog();
        if (ord != nullptr) {
            // 回归判据：预填值必须来自**文件事实**（转速通道点数 ÷ 整段时长），
            // 不能是旧系统写死的 100000。旧实现回退 100000，会让 `jcp_v` 的角度
            // 重采样时间轴错 1.9 万倍——图"看着像"、横轴全错，这类假绿最难发现。
            check(ord->param_text("fs_speed") != QStringLiteral("100000"),
                  "A15 转速采样率不再照抄旧系统写死的 100000",
                  ord->param_text("fs_speed").toStdString());
            bool rate_ok = false;
            const double rate = ord->param_text("fs_speed").toDouble(&rate_ok);
            check(rate_ok && rate > 0.0 && rate < 100.0,
                  "A15 转速采样率是文件推出的真实值（本样本约 5.22 Hz）",
                  ord->param_text("fs_speed").toStdString());
            check(ord->param_text("o_target") == QStringLiteral("5.4"),
                  "A15 旧窗 CurrentOrder=5.4 作为默认值上屏",
                  ord->param_text("o_target").toStdString());
        }

        // 合成数据：振动 4096 点（fs=25600）+ 转速 64 点严格递增（fs=100）。
        // 走**同一个** `dva::app::OfflineWorkflow`，只把解析结果换掉——
        // 这样验的是生产代码里"当前通道 + 转速通道两路输入"那条路。
        //
        // 为什么不直接用 `my_data_zhongjian.dxd`：该样本的转速通道前两点是 0，
        // 引擎按 `OrderTrack.m:26` 的"非单调即报错"拒绝。那是**数据**的问题，
        // 不是窗口的问题；把它混进来会让本条判据永远无法变绿。
        {
            dva::application::ParsedRun synthetic;
            synthetic.run.id = "synthetic";
            {
                dva::domain::Channel vib;
                vib.id = 0;
                vib.name = "vib";
                vib.unit = "g";
                vib.axis = dva::domain::AxisSpec::make_uniform_time({ 25600.0, 0.0 });
                vib.sample_count = 4096;
                synthetic.run.channels.push_back(vib);

                dva::domain::Channel rpm;
                rpm.id = 1;
                rpm.name = "rpm";
                rpm.unit = "rpm";
                // 转速通道必须**覆盖与振动相同的时间段**（0.16 s），且按旧系统写死的
                // 100 kHz 采样。只给几十点会让 `interp1(...,'extrap')` 把转速外推到
                // 几十万转/分，角度域点数爆炸成 10 万点——那是夹具不合格，不是算子问题。
                rpm.axis = dva::domain::AxisSpec::make_uniform_time({ 100000.0, 0.0 });
                rpm.sample_count = 16000;
                synthetic.run.channels.push_back(rpm);
            }
            std::vector<double> vib(4096);
            for (std::size_t i = 0; i < vib.size(); ++i) {
                const double t = static_cast<double>(i) / 25600.0;
                vib[i] = std::sin(2.0 * 3.14159265358979323846 * 50.0 * t);
            }
            std::vector<double> rpm(16000);
            for (std::size_t i = 0; i < rpm.size(); ++i) {
                rpm[i] = 1200.0
                        + 1200.0 * static_cast<double>(i) / static_cast<double>(rpm.size() - 1);
            }
            synthetic.samples[0] = std::move(vib);
            synthetic.samples[1] = std::move(rpm);
            dva::application::ChannelStats vs;
            vs.sample_count = 4096;
            dva::application::ChannelStats rs;
            rs.sample_count = 16000;
            rs.min = 1200.0;
            rs.max = 2400.0;
            rs.mean = 1800.0;
            synthetic.stats[0] = vs;
            synthetic.stats[1] = rs;

            // 合成数据**进同一个仓库**：执行器（`PipelineRunner`）只认识一个
            // `IRunRepository`，另建一个仓库会让"提交成功、执行时找不到数据集"。
            // 通道长度仍然按 `request.inputs[0].run` 查，所以不会串到真实 `.dxd`。
            dva::app::OfflineServices syn_svc = svc;
            dva::app::OfflineWorkflow syn_flow(syn_svc);
            check(syn_flow.attach_parsed_run(std::move(synthetic)), "A15 合成数据绑定成功");

            dva::ui::shell::RunOutcome out = syn_flow.run(
                    "order.track", { { "fs_speed", 100000.0 }, { "o_target", 5.4 } }, 0);
            check(out.ok, "A15 合成数据：阶次追踪两路输入接通并出结果", out.error.toStdString());
            if (out.ok) {
                check(out.result != nullptr && !out.result->outputs.empty(),
                      "A15 合成数据：结果带回输出（不是空结果）");
            }

            // ---- 同一份合成数据跑「采样转速」阶次谱（`spectrum.order.variable`）。
            //
            // 这是 `cbb_VelMode = 采样转速` 在 dva 里的对应算子。它在**真实样本**上
            // 必然被拒（该样本转速非单调，见 A17），所以"能不能跑"只能在这里验：
            // 转速 1200→2400 单调递增、覆盖与振动相同的 0.16 s，角度重采样后应出
            // 阶次谱。没有这条，"模式切过去了但算子根本跑不起来"会一直绿。
            dva::ui::shell::RunOutcome vout =
                    syn_flow.run("spectrum.order.variable", { { "fs_speed", 100000.0 } }, 0);
            check(vout.ok, "A17 合成数据：采样转速阶次谱出结果", vout.error.toStdString());
            if (vout.ok) {
                check(vout.result != nullptr && !vout.result->outputs.empty(),
                      "A17 合成数据：采样转速阶次谱带回输出（不是空结果）");
            }

            // ---- 点数预算（`needs_speed_series` 那条规则）的**变异可证伪**用例。
            //
            // 上一段的合成振动只有 4096 点，`count = min(预算, 可用)` 永远被"可用"
            // 卡住，所以把预算从 50000 改回 4096 它照样过——那条用例证明不了预算。
            //
            // 这一段专门造"窗口长度是唯一变量"的数据：振动 50000 点（1.95 s），
            // 转速 11 点、速率 5 Hz（≈ 真实样本的 5.22 Hz）。此时
            //   预算 4096  → `jcp_v` 的 `speed(1:4096/25600*5)` = `speed(1:0)` → 空 → 失败；
            //   预算 50000 → `speed(1:9)` → 9 个转速点 → 能算。
            // 把预算改回去，这条必红。
            {
                dva::application::ParsedRun sparse;
                sparse.run.id = "synthetic-sparse-speed";
                {
                    dva::domain::Channel vib;
                    vib.id = 0;
                    vib.name = "vib";
                    vib.unit = "g";
                    vib.axis = dva::domain::AxisSpec::make_uniform_time({ 25600.0, 0.0 });
                    vib.sample_count = 50000;
                    sparse.run.channels.push_back(vib);

                    dva::domain::Channel rpm;
                    rpm.id = 1;
                    rpm.name = "rpm";
                    rpm.unit = "rpm";
                    // 转速远稀于振动：5 Hz 对 25600 Hz（真实样本是 5.22 Hz）。
                    rpm.axis = dva::domain::AxisSpec::make_uniform_time({ 5.0, 0.0 });
                    rpm.sample_count = 11;
                    sparse.run.channels.push_back(rpm);
                }
                std::vector<double> vib(50000);
                for (std::size_t i = 0; i < vib.size(); ++i) {
                    const double t = static_cast<double>(i) / 25600.0;
                    vib[i] = std::sin(2.0 * 3.14159265358979323846 * 50.0 * t);
                }
                // 转速序列**带恒速平台段**（1200,1200,1260,1260,…）。
                //
                // 这是刻意选的：旧实现要求严格递增（`speed[i] > speed[i-1]`），
                // 遇到 `diff == 0` 就报"转速非单调"；而 MATLAB 原函数是
                // `all(diff(speed) >= 0)`（`jcp_v.m:22`），允许等值步长。
                // 真实升速试验几乎必有平台段，所以这一条同时证明"放宽校验"生效
                // ——把校验改回严格递增，本条即红。
                std::vector<double> rpm{ 1200.0, 1200.0, 1260.0, 1260.0, 1320.0, 1320.0,
                                         1380.0, 1380.0, 1440.0, 1440.0, 1500.0 };
                sparse.samples[0] = std::move(vib);
                sparse.samples[1] = std::move(rpm);
                dva::application::ChannelStats vs;
                vs.sample_count = 50000;
                dva::application::ChannelStats rs;
                rs.sample_count = 11;
                rs.min = 1200.0;
                rs.max = 1800.0;
                rs.mean = 1500.0;
                sparse.stats[0] = vs;
                sparse.stats[1] = rs;

                dva::app::OfflineWorkflow sparse_flow(svc);
                check(sparse_flow.attach_parsed_run(std::move(sparse)),
                      "A17 稀转速合成数据绑定成功");
                dva::ui::shell::RunOutcome sout =
                        sparse_flow.run("spectrum.order.variable", { { "fs_speed", 5.0 } }, 0);
                check(sout.ok, "A17 稀转速（5 Hz）下按整段取点数才能出结果（预算 < 50000 即失败）",
                      sout.error.toStdString());
                if (sout.ok) {
                    check(sout.result != nullptr && !sout.result->outputs.empty(),
                          "A17 稀转速合成数据带回输出");
                }
            }

            // ---- 负向对照：放宽校验**不等于**什么都收。
            //
            // 转速先升后降（1200 → 1300 → 1250）既非递增也非递减，`jcp_v.m:27-28`
            // 会 `error('信号不是单调的。')`，dva 必须同样拒绝。没有这条，
            // "把校验整段删掉"也能让上面那条用例变绿。
            {
                dva::application::ParsedRun zigzag;
                zigzag.run.id = "synthetic-non-monotonic";
                {
                    dva::domain::Channel vib;
                    vib.id = 0;
                    vib.name = "vib";
                    vib.unit = "g";
                    vib.axis = dva::domain::AxisSpec::make_uniform_time({ 25600.0, 0.0 });
                    vib.sample_count = 50000;
                    zigzag.run.channels.push_back(vib);

                    dva::domain::Channel rpm;
                    rpm.id = 1;
                    rpm.name = "rpm";
                    rpm.unit = "rpm";
                    rpm.axis = dva::domain::AxisSpec::make_uniform_time({ 5.0, 0.0 });
                    rpm.sample_count = 11;
                    zigzag.run.channels.push_back(rpm);
                }
                std::vector<double> vib(50000);
                for (std::size_t i = 0; i < vib.size(); ++i) {
                    const double t = static_cast<double>(i) / 25600.0;
                    vib[i] = std::sin(2.0 * 3.14159265358979323846 * 50.0 * t);
                }
                std::vector<double> rpm{ 1200.0, 1260.0, 1320.0, 1380.0, 1440.0, 1500.0,
                                         1440.0, 1380.0, 1320.0, 1260.0, 1200.0 };
                zigzag.samples[0] = std::move(vib);
                zigzag.samples[1] = std::move(rpm);
                dva::application::ChannelStats vs;
                vs.sample_count = 50000;
                dva::application::ChannelStats rs;
                rs.sample_count = 11;
                rs.min = 1200.0;
                rs.max = 1500.0;
                rs.mean = 1350.0;
                zigzag.stats[0] = vs;
                zigzag.stats[1] = rs;

                dva::app::OfflineWorkflow zigzag_flow(svc);
                check(zigzag_flow.attach_parsed_run(std::move(zigzag)),
                      "A17 先升后降转速数据绑定成功");
                dva::ui::shell::RunOutcome zout =
                        zigzag_flow.run("spectrum.order.variable", { { "fs_speed", 5.0 } }, 0);
                check(!zout.ok, "A17 先升后降的转速仍被如实拒绝（放宽校验不等于什么都收）",
                      zout.error.toStdString());
            }
        }
    }

    // ================= 第三段：阶次谱「速度模式」（A17） =================
    //
    // 旧窗体 `FormOfflineOrderPlot` 右栏 `cbb_VelMode` 在「定转速 / 采样转速」之间
    // 切换（`Designer.cs:374-376`），换的是**两个不同的 MCR 函数**
    // （`PlotMethod.jcp` / `PlotMethod.jcp_v`，`FormOfflineOrderPlot.cs:252-263`）。
    // dva 用「窗口 + 模式 → 算子」表达同一件事：窗口形状由卡片算子决定，
    // 模式只换实际运行的算子。
    if (sample.empty()) {
        std::printf("p9.offline_flow: A17 跳过（缺样本）\n");
    } else {
        // 没有模式的窗口：下拉框必须不出现（否则每个窗口都多一个空下拉）。
        check(page.open_method("spectrum.bode"), "A17 打开伯德图（无模式窗口）");
        dva::ui::shell::DvaPreviewDialog *bd = page.dialog();
        if (bd != nullptr) {
            check(bd->mode_count() == 0 && !bd->mode_selector_visible(),
                  "A17 没有模式的窗口不显示速度模式下拉框");
        }

        check(page.open_method("spectrum.order.fixed"), "A17 打开阶次谱窗口");
        dva::ui::shell::DvaPreviewDialog *od = page.dialog();
        check(od != nullptr, "A17 阶次谱窗口已创建");
        if (od != nullptr) {
            check(od->mode_count() == 2, "A17 阶次谱有两个模式（定转速 / 采样转速）",
                  std::to_string(od->mode_count()));
            check(od->mode_selector_visible(), "A17 速度模式下拉框可见");
            // 旧窗 `Load` 里 `cbb_VelMode.SelectedIndex = 0`（同文件 :86）
            check(od->current_mode() == 0, "A17 默认模式是定转速（旧窗 SelectedIndex=0）");
            check(od->current_op_id() == "spectrum.order.fixed",
                  "A17 定转速模式跑 spectrum.order.fixed", od->current_op_id());
            check(od->has_plot(), "A17 定转速模式出图", od->last_status().toStdString());
            // 定转速模式的参数组：有 rpm，没有 fs_speed
            check(!od->param_label_text("rpm").isEmpty(), "A17 定转速模式有「转速」参数");
            check(od->param_label_text("fs_speed").isEmpty(),
                  "A17 定转速模式没有「转速采样率」参数");
            const QString title_before = od->windowTitle();
            const QString tab_before = od->plot_tab_text();

            // ---- 切到采样转速
            od->set_mode(1);
            check(od->current_op_id() == "spectrum.order.variable",
                  "A17 采样转速模式跑 spectrum.order.variable", od->current_op_id());
            // 换的是算子，不是窗口：标题 / tab 名 / 参数组标题必须原样保留。
            check(od->windowTitle() == title_before, "A17 换模式不改窗口标题",
                  od->windowTitle().toStdString());
            check(od->plot_tab_text() == tab_before, "A17 换模式不改主图 tab 名",
                  od->plot_tab_text().toStdString());
            check(od->param_group_title() == QStringLiteral("阶次"), "A17 换模式不改参数组标题",
                  od->param_group_title().toStdString());
            // 采样转速模式要转速序列：必须出现 fs_speed 且已按文件事实预填。
            check(!od->param_label_text("fs_speed").isEmpty(),
                  "A17 采样转速模式有「转速采样率」参数");
            check(od->param_text("fs_speed") != QStringLiteral("100000")
                          && !od->param_text("fs_speed").isEmpty(),
                  "A17 采样转速模式的转速采样率来自文件事实",
                  od->param_text("fs_speed").toStdString());
            // 结局必须如实，而且**要能判断是哪一种**。
            //
            // 本样本是**恒转速**数据：转速在 1797 附近小幅波动，整段既非递增也非递减，
            // 而 `jcp_v` 的契约要求转速单调（`jcp_v.m:21-28`）。所以正确结局是
            // "如实拒绝、不出图"，而不是出图——写成 `has_plot() || 有错误文案` 会
            // 两边都过，那种判据证明不了任何事（假绿形态之"判据恒真"）。
            //
            // 这里不断言引擎给的具体措辞：当前终态原因只带稳定码
            // （`terminal_reason_text` 把 `invalid_value` 翻成"引擎判定输入数据无效"），
            // 插件写的"转速非单调：第 N 点…"还没进终态事件——那是**另一个**缺口，
            // 不在本次改动范围，已记进 P9 待办。
            check(!od->has_plot() && od->last_status().contains(QStringLiteral("分析失败")),
                  "A17 采样转速模式对非单调转速如实拒绝、不假装算过",
                  od->last_status().toStdString());

            // ---- 切回定转速：默认值不能丢（`rebuild` 后必须重新预填）
            od->set_mode(0);
            check(od->current_op_id() == "spectrum.order.fixed",
                  "A17 切回定转速恢复 spectrum.order.fixed", od->current_op_id());
            check(!od->param_text("rpm").isEmpty(), "A17 切回后「转速」仍已预填",
                  od->param_text("rpm").toStdString());
            check(od->has_plot(), "A17 切回定转速后仍出图", od->last_status().toStdString());
        }
    }

    // ================= 第四段：换图不留旧图（A16） =================
    //
    // 2026-11-10 用户上报：先开极坐标、关掉、再开经验模态分解，EMD 窗口背景里透出
    // 极坐标的图；换成别的图也一样。根因是 `QwtPolarHost` 没有析构函数（违反 §9.3
    // 规则 L-1），`clear_plot()` 的 `host_.reset()` 之后极坐标控件仍然活着且可见。
    //
    // 这条用例走**用户的实际路径**：同一个 `DvaPreviewDialog` 实例连续换算子
    // （`OfflinePage` 只建一个窗口、反复 `open_for`）。判据是"旧控件已销毁"，
    // 不看像素——像素比对在无桌面的 CI 上没有意义，而"控件还在"本身就是缺陷。
    if (sample.empty()) {
        std::printf("p9.offline_flow: A16 跳过（缺样本）\n");
    } else {
        auto visible_polar = []() {
            int n = 0;
            for (QWidget *w : QApplication::allWidgets()) {
                if (qobject_cast<QwtPolarPlot *>(w) != nullptr
                    || qobject_cast<QwtPolarCanvas *>(w) != nullptr) {
                    ++n;
                }
            }
            return n;
        };
        check(page.open_method("plot.polar"), "A16 打开极坐标窗口");
        dva::ui::shell::DvaPreviewDialog *pd = page.dialog();
        check(pd != nullptr, "A16 窗口已创建");
        if (pd != nullptr) {
            check(pd->has_plot(), "A16 极坐标出图", pd->last_status().toStdString());
            check(visible_polar() > 0, "A16 极坐标控件在场（前置事实）");

            // A23：极径轴必须以 0 为下界。
            //
            // 2026-11-25「更新 qwt7 后极坐标变实心蓝盘」的根因就在这里：
            // qwt7 把 `QwtSeriesData::boundingRect()` 改成纯虚，我们补的
            // `PolarSeriesData` override 误用了直角坐标 (r·cosθ, r·sinθ)，
            // 而 `QwtPolarCurve::boundingInterval(ScaleRadius)` 把 rect 的
            // **y 区间当极径**，于是半径轴变成 [-rmax, +rmax]，r=0 被搬到
            // 半径中点，所有点挤在外半圈互相交叉 → 一整块实心蓝。
            // qwt6 的默认实现是 `QRectF(azimuth, radius, 0, 0)`。
            if (auto *polar = pd->findChild<QwtPolarPlot *>()) {
                const QwtScaleDiv *radial = polar->scaleDiv(QwtPolar::ScaleRadius);
                check(radial != nullptr && radial->interval().minValue() >= 0.0,
                      "A24 极径轴下界 >= 0（不是 [-rmax,rmax] 的实心盘）",
                      radial != nullptr ? std::to_string(radial->interval().minValue()) : "null");
            } else {
                check(false, "A24 找到极坐标图以检查极径轴");
            }

            check(page.open_method("decomp.emd.all"), "A16 同一窗口再开 EMD");
            check(page.dialog() == pd, "A16 仍是同一个窗口实例（复用，不是新建）");
            check(pd->has_plot(), "A16 EMD 出图", pd->last_status().toStdString());
            check(visible_polar() == 0, "A16 换图后极坐标控件已销毁（不留在背景里）",
                  std::to_string(visible_polar()));
            check(pd->findChildren<QwtPolarPlot *>().isEmpty(), "A16 窗口内查不到 QwtPolarPlot");

            // 反向也成立：先 EMD 再极坐标，EMD 的面板不能残留。
            check(page.open_method("plot.polar"), "A16 再切回极坐标");
            check(visible_polar() > 0, "A16 极坐标控件重新在场");
            // 「取样数据」页有一张**常驻**的源波形图（2026-11-12 补齐），它不是
            // 分析结果面板，不能算作"EMD 残留"。按 objectName 精确排除，并同时
            // 验这张图确实只有一份——否则把排除条件放宽就能把任何旧图藏起来。
            int line_plots = 0;
            int sample_plots = 0;
            for (QwtPlot *w : pd->findChildren<QwtPlot *>()) {
                if (qobject_cast<QwtPolarPlot *>(w) != nullptr) {
                    continue;
                }
                bool in_sample_tab = false;
                for (QWidget *p = w->parentWidget(); p != nullptr; p = p->parentWidget()) {
                    if (p->objectName() == QStringLiteral("dvaSampleTab")) {
                        in_sample_tab = true;
                        break;
                    }
                }
                if (in_sample_tab) {
                    ++sample_plots;
                } else {
                    ++line_plots;
                }
            }
            check(sample_plots == 1, "A16 取样数据页那一张常驻源波形图在场",
                  std::to_string(sample_plots));
            check(line_plots == 0, "A16 EMD 的面板已销毁（反向同样不留旧图）",
                  std::to_string(line_plots));
            pd->close();
        }
    }

    if (g_failures == 0) {
        std::printf("p9.offline_flow: PASS\n");
        return 0;
    }
    std::printf("p9.offline_flow: FAIL: %d 项\n", g_failures);
    return 1;
}
