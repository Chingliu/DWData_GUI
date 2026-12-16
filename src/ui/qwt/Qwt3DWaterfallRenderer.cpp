// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 3D 瀑布图宿主与渲染器。设计说明见同名头文件。
//
// 本文件是 `src/ui/qwt/` 内部实现，**Qwt3D 的类型不出现在任何公开头**——
// `GATE-P6-06`（`grep -rn qwt include/dva/ui`）照旧成立。

#include "Qwt3DWaterfallRenderer.h"

#include "QwtPlotHost.h" // 离屏降级：无 GL 上下文时回落到二维热力图
#include "QwtThemeAdapter.h" // 切面图复用同一套主题落地点

#include <qwt3d_axis.h>
#include <qwt3d_coordsys.h>
#include <qwt3d_plot.h>
#include <qwt3d_types.h>
#include <qwt3d_waterfall.h>

#include <qwt_plot.h>
#include <qwt_plot_curve.h>

#include <QHBoxLayout>
#include <QImage>
#include <QLabel>
#include <QOpenGLContext>
#include <QPen>
#include <QSignalBlocker>
#include <QSize>
#include <QSlider>
#include <QSplitter>
#include <QString>
#include <QSurfaceFormat>
#include <QVBoxLayout>
#include <QVector>
#include <QWidget>

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace dva {
namespace ui {
namespace {

domain::PlotDiagnostic make_diag(const char *code, domain::DiagLevel level, std::string subject,
                                 std::string detail)
{
    domain::PlotDiagnostic d;
    d.code = code;
    d.level = level;
    d.stage = domain::DiagStage::kRender;
    d.subject = std::move(subject);
    d.detail = std::move(detail);
    return d;
}

/// 3D 瀑布宿主。
///
/// 只做"把矩阵画成瀑布"这一件事：没有 zoomer/panner/magnifier——3D 的交互是
/// `Qwt3DPlot` 自带的鼠标旋转/滚轮缩放，与二维那套框选/平移不是一回事，
/// 硬塞进来只会让 `supported()` 说谎。
///
/// ## 上下两段：3D 瀑布 + 频率切面
///
/// 旧 WinForm 的「瀑布图」页是**上下两块**：上面 3D 瀑布，下面一条「切面在频率 =
/// N Hz」的二维曲线（幅值 vs 时间）。少了下面这块，用户看到峰值也读不出数值，
/// 只能靠肉眼估高度——所以这不是装饰，是读数的唯一入口。
///
/// 两段共享同一份 `MatrixData`，但**不共享控件**：3D 走 GL，切面走 `QwtPlot`。
/// 切面是「派生视图」，不重新校验 `PlotSpec`（它不是契约产物），所以直接构造
/// `QwtPlotCurve`，而不是再拼一个 `PlotSpec` 交给 `QwtPlotHost`——后者会把
/// 矩阵之外的一整套不变量（I-11 / G12）重新拉进来，收益为零。
class Qwt3DWaterfallHost final : public IPlotHost
{
public:
    explicit Qwt3DWaterfallHost(QWidget *parent)
    {
        // 宿主 widget 是**容器**（QSplitter：上 3D、下切面），不再直接返回 Qwt3DPlot。
        // `IPlotHost::widget()` 不要求返回 GL 控件，容器反而更省事。
        container_ = new QWidget(parent);
        auto *outer = new QVBoxLayout(container_);
        outer->setContentsMargins(0, 0, 0, 0);
        outer->setSpacing(0);

        splitter_ = new QSplitter(Qt::Vertical, container_);
        splitter_->setChildrenCollapsible(false);
        outer->addWidget(splitter_);

        plot_ = new Qwt3DPlot(splitter_);

        // **不在构造期 new/attach waterfall**。
        //
        // 照 `czyt1988/data-workbench` 的 `DAChart3DWidget::addWaterfall()`（同一 qwt7
        // fork 的作者、有完整 3D 瀑布产品实现）的顺序：item **先喂满数据、最后 attach**。
        // 本文件原先在构造期就 attach 一个空 item，Qwt3DPlot 那时按空包围盒建立
        // 坐标系统，后续 pushTrace 不重建它 —— 症状是只有曲面、没有坐标盒/刻度
        // （探针实测 960x540 / 1050 色，但整幅图找不到任何轴）。
        // waterfall_ 的创建/销毁全部放进 rebuild()。
        waterfall_ = nullptr;

        plot_->showColorLegend(true);
        plot_->enableMouse(true);
        plot_->enableKeyboard(true);
        // 与 data-workbench 的 `DAChart3DWidget::initialize()` 一致：默认关光照。
        // 瀑布是彩色 ribbon，光照会把它压暗成"厚板"，离原 WinForm 的细亮线更远。
        plot_->disableLighting(true);

        // 相机在 `rebuild()` 里、数据 push 完再设：这样参数可以按数据范围调整，
        // 不必在构造期猜一个空场景的投影范围。

        // 轴标签先给通用值，`set_spec` 里按绑定表覆盖（频率/时间/阶次/转速）。
        if (auto *coords = plot_->coordinates()) {
            coords->axes[X1].setLabelString(QStringLiteral("x"));
            coords->axes[Y1].setLabelString(QStringLiteral("depth"));
            coords->axes[Z1].setLabelString(QStringLiteral("amplitude"));
            for (unsigned i = 0; i < coords->axes.size(); ++i) {
                coords->axes[i].setMajors(5);
                coords->axes[i].setMinors(2);
            }
        }

        // ---- 下半段：频率切面 ----
        slice_panel_ = new QWidget(splitter_);
        auto *slice_layout = new QVBoxLayout(slice_panel_);
        slice_layout->setContentsMargins(4, 2, 4, 2);
        slice_layout->setSpacing(2);

        auto *head = new QHBoxLayout();
        head->setContentsMargins(0, 0, 0, 0);
        head->setSpacing(8);
        slice_label_ = new QLabel(QStringLiteral("切面在频率 = —"), slice_panel_);
        slice_label_->setObjectName(QStringLiteral("dvaSliceLabel"));
        head->addWidget(slice_label_);
        slice_slider_ = new QSlider(Qt::Horizontal, slice_panel_);
        slice_slider_->setObjectName(QStringLiteral("dvaSliceSlider"));
        slice_slider_->setMinimumWidth(120);
        slice_slider_->setToolTip(QStringLiteral("拖动选择切面所在的频率"));
        head->addWidget(slice_slider_, 1);
        slice_layout->addLayout(head);

        slice_plot_ = new QwtPlot(slice_panel_);
        slice_plot_->setObjectName(QStringLiteral("dvaSlicePlot"));
        slice_plot_->setMinimumHeight(110);
        slice_layout->addWidget(slice_plot_, 1);

        slice_curve_ = new QwtPlotCurve();
        slice_curve_->setRenderHint(QwtPlotItem::RenderAntialiased, true);
        slice_curve_->attach(slice_plot_);

        // 上下文用 slider 自己：宿主不是 QObject，不需要它为连接负责。
        QObject::connect(slice_slider_, &QSlider::valueChanged, slice_slider_, [this](int v) {
            slice_row_ = v;
            // 用户自己拖了：从此标题只报**这一行真实的 bin 频率**，不再声称
            // 落在 `select_fs` 上（`hint_row_ = -1` 关掉那个分支）。
            hint_row_ = -1;
            rebuild_slice();
        });

        splitter_->addWidget(plot_);
        splitter_->addWidget(slice_panel_);
        splitter_->setStretchFactor(0, 3);
        splitter_->setStretchFactor(1, 1);
        splitter_->setSizes({ 420, 170 });
        // 上下都给最小高度：窗口被压小的时候宁可出现滚动条，也不要让 3D 塌成一条缝
        // 或者切面被挤到看不见（切面是唯一的读数入口）。
        plot_->setMinimumHeight(180);
    }

    ~Qwt3DWaterfallHost() override
    {
        // 滑块的回调捕获了 `this`；宿主先死、滑块后死的话回调会踩到已释放的宿主。
        // Qt 在 widget 析构时会断开连接，但那是**删除之后**的事，这里显式先断。
        QObject::disconnect(slice_slider_, nullptr, nullptr, nullptr);

        // 与 data-workbench 的 rebuildWaterfall() 同口径：detach 后显式 delete。
        // 虽然 Qwt3DPlot 析构会 detach 所有 item，但这里先清一遍，避免悬垂指针。
        if (waterfall_ != nullptr) {
            waterfall_->detach();
            delete waterfall_;
            waterfall_ = nullptr;
        }
        // 容器是自有的（`DvaPreviewDialog` 的口径：Destroy host first; do not delete
        // widget independently）。删容器会连带删 splitter / plot_ / 切面图，
        // 所以不再单独 delete plot_。
        delete container_;
        container_ = nullptr;
        plot_ = nullptr;
    }

    QWidget *widget() override { return container_; }

    PlotUpdateResult set_spec(PlotSpec spec, std::uint64_t generation) override
    {
        PlotUpdateResult r;
        if (plot_ == nullptr) {
            r.status = UpdateStatus::kHostInvalid;
            return r;
        }
        if (generation_ != 0 && generation < generation_) {
            r.status = UpdateStatus::kStaleGeneration;
            r.diagnostics.push_back(make_diag("spec_digest_mismatch", domain::DiagLevel::kInfo,
                                             "host", "过期更新已丢弃"));
            return r;
        }

        // **先校验再替换**：失败保留上一张图（与 QwtPlotHost 同一口径）。
        const std::vector<domain::PlotDiagnostic> diags =
                domain::validate_spec(spec.header, spec.payload);
        for (const domain::PlotDiagnostic &d : diags) {
            if (d.level == domain::DiagLevel::kError) {
                r.status = UpdateStatus::kRejectedInvalid;
                r.diagnostics = diags;
                return r;
            }
        }

        spec_ = std::move(spec);
        generation_ = generation;
        rebuild();
        r.diagnostics = diags;
        return r;
    }

    PlotUpdateResult update_series(std::size_t index, SeriesData data,
                                   std::uint64_t generation) override
    {
        // 瀑布吃的是 `payload.matrix`，不是 `payload.series`。二维热力图那边同样
        // 忽略 `update_series`（矩阵不在 series 里），所以这里保持一致的语义：
        // 接受但不重画，且**明确记一条 info**，免得调用方以为刷新生效了。
        PlotUpdateResult r;
        if (generation_ != 0 && generation < generation_) {
            r.status = UpdateStatus::kStaleGeneration;
            return r;
        }
        (void)index;
        (void)data;
        r.status = UpdateStatus::kApplied;
        r.diagnostics.push_back(make_diag("waterfall3d_series_ignored", domain::DiagLevel::kInfo,
                                         "payload.series",
                                         "3D 瀑布由矩阵驱动，series 增量不触发重画"));
        return r;
    }

    std::uint64_t generation() const override { return generation_; }

    InteractionFlags supported() const override
    {
        // 3D 真的能做的：鼠标旋转、滚轮缩放、导出当前视图。
        // **不声明** kZoomRect / kPan / kCursorRead / kRangeSelect——
        // 那些在 3D 里没有对应实现，声明了就是让页面放出一个点了没反应的按钮
        // （ADR-0030 ④：不支持的能力在 UI 上必须不可见）。
        return static_cast<InteractionFlags>(InteractionFlag::kZoomWheel)
                | static_cast<InteractionFlags>(InteractionFlag::kExport);
    }

    void set_interaction(InteractionFlags) override { }

    PlotViewport viewport() const override { return viewport_; }

    void set_viewport(const PlotViewport &vp) override { viewport_ = vp; }

    void reset_viewport() override { viewport_ = PlotViewport(); }

    void set_readout_handler(std::function<void(const ReadoutSample &)>) override { }

    void set_range_handler(std::function<void(const PlotRange &)>) override { }

    void set_viewport_handler(std::function<void(const PlotViewport &)>) override { }

    void set_capabilities_handler(std::function<void(InteractionFlags)>) override { }

    bool export_image(const ExportRequest &req, std::string *err) override
    {
        QImage image;
        QString qerr;
        if (!render_to(&image, theme_, &qerr)) {
            if (err != nullptr) {
                *err = qerr.toStdString();
            }
            return false;
        }
        if (!image.save(req.path)) {
            if (err != nullptr) {
                *err = "写文件失败：" + req.path.toStdString();
            }
            return false;
        }
        return true;
    }

    const PlotSpecHeader &header() const override { return spec_.header; }

    std::vector<domain::Diagnostic> diagnostics() const override
    {
        return spec_.header.trace.diagnostics;
    }

    void set_theme(const PlotTheme &theme)
    {
        theme_ = theme;
        apply_theme();
    }

    /// 切面默认落在右栏「切面频率」（`select_fs`）上。见 `IPlotHost::set_slice_hint`。
    void set_slice_hint(double value) override
    {
        has_hint_ = true;
        slice_hint_ = value;
        if (plot_ == nullptr || spec_.payload.matrix.z == nullptr) {
            return; // spec 还没来：记住值，`rebuild()` 之后再用
        }
        setup_slice();
        rebuild_slice();
    }

    /// 离屏/导出。3D 走 `grabFramebuffer()`（需要真实 GL 上下文）；
    /// 拿不到时**降级为二维热力图**并记 `waterfall3d_no_gl`。
    ///
    /// 为什么要降级而不是直接失败：`render_offscreen()` 是 P6 视觉门禁与导出共用的
    /// 路径，而 offscreen QPA 建不出 GL 上下文（11-15 手册实测 4 种变体全 NOT_RUN）。
    /// 直接失败会让**所有**热力图相关门禁一起红，掩盖其它真回归。
    /// 降级会记诊断，所以"导出图与屏幕不一致"这件事是**可见的**，不是静默的。
    bool render_to(QImage *out, const PlotTheme &theme, QString *err)
    {
        if (out == nullptr || plot_ == nullptr) {
            if (err != nullptr) {
                *err = QStringLiteral("3D 宿主无效");
            }
            return false;
        }
        theme_ = theme;
        apply_theme();

        QImage grabbed = plot_->grabFramebuffer();
        if (!grabbed.isNull() && grabbed.width() > 1 && grabbed.height() > 1) {
            *out = grabbed;
            return true;
        }

        // 无 GL：回落到二维热力图。**同一份 spec**，所以轴/标题/单位仍然正确。
        // 诊断里带上实际的 GL/GLSL 版本——"白屏"最需要的就是这一行，
        // 否则现场只能靠猜（11-15 手册的四条假绿陷阱之一）。
        QString gl_info = QStringLiteral("无 GL 上下文");
        if (auto *ctx = plot_->context()) {
            const QSurfaceFormat f = ctx->format();
            gl_info = QStringLiteral("GL %1.%2 / profile %3")
                              .arg(f.majorVersion())
                              .arg(f.minorVersion())
                              .arg(static_cast<int>(f.profile()));
        }
        spec_.header.trace.plot_diagnostics.push_back(
                make_diag("waterfall3d_no_gl", domain::DiagLevel::kWarn, "render",
                          "拿不到 GL 帧缓冲（" + gl_info.toStdString()
                                  + "），导出已降级为二维热力图（屏幕仍是 3D）"));
        QwtPlotHost fallback(nullptr);
        fallback.set_theme(theme);
        const PlotUpdateResult r = fallback.set_spec(spec_, generation_);
        if (r.status != UpdateStatus::kApplied) {
            if (err != nullptr) {
                *err = QStringLiteral("3D 无 GL，二维降级也失败（status=%1）")
                               .arg(static_cast<int>(r.status));
            }
            return false;
        }
        return fallback.render_to(out, theme, err);
    }

private:
    /// 把 12 个配色点映射到 3D。
    ///
    /// **必须逐项设，没有"跟着调色板走"这回事**：3D 里轴盒、刻度数字、网格线
    /// 都是自绘的，各自的颜色是 `Qwt3DCoordinateSystem` 上的独立状态。只设
    /// 背景不设前景的后果在暗色主题下很具体——默认轴色是黑的，黑轴画在暗底上
    /// 等于没有轴，而曲面照样出图，看起来就像"3D 不出轴"。
    void apply_theme()
    {
        if (plot_ == nullptr) {
            return;
        }
        plot_->setBackgroundColor(Qt2GL(theme_.canvas));
        plot_->setTitleColor(Qt2GL(theme_.title));
        plot_->setTitleFont(theme_.font.family(), theme_.title_pt);
        if (auto *coords = plot_->coordinates()) {
            // 这四个 setter 内部都会遍历 12 条轴，不需要再逐轴设一遍。
            coords->setAxesColor(Qt2GL(theme_.axis));
            coords->setNumberColor(Qt2GL(theme_.tick_text));
            coords->setLabelColor(Qt2GL(theme_.axis_title));
            coords->setGridLinesColor(Qt2GL(theme_.grid_major));
        }
        plot_->update();

        // 切面图复用二维那套主题落地点（`QwtThemeAdapter`），保证与其它二维图
        // 一模一样——两套配色逻辑并存是"同一张图里两种灰"的来源。
        if (slice_plot_ != nullptr) {
            dva::ui::apply_theme(slice_plot_, theme_, false);
            if (slice_curve_ != nullptr) {
                slice_curve_->setPen(QPen(theme_.series[0], 1.6));
            }
            slice_plot_->replot();
        }
    }

    /// 把 `MatrixData` 装配成瀑布。映射口径见头文件「坐标映射」。
    void rebuild()
    {
        const domain::MatrixData &m = spec_.payload.matrix;

        if (m.z == nullptr || m.rows < 2 || m.cols < 1) {
            spec_.header.trace.plot_diagnostics.push_back(
                    make_diag("waterfall3d_matrix_invalid", domain::DiagLevel::kError, "payload.matrix",
                              "矩阵为空或行数 < 2，3D 瀑布无法装配"));
            plot_->update();
            return;
        }

        const int rows = static_cast<int>(m.rows);
        const int cols = static_cast<int>(m.cols);

        // **重建 item**：`DAChart3DWidget::addWaterfall()` 每次都是 new 一个，
        // 数据装完才 attach。先在构造期 attach 空 item 会让坐标系统按空 hull 建立。
        if (waterfall_ != nullptr) {
            waterfall_->detach();
            delete waterfall_;
            waterfall_ = nullptr;
        }
        waterfall_ = new Qwt3DWaterfall();
        waterfall_->setTitle(QString::fromStdString(spec_.header.title));
        waterfall_->setTraceCapacity(cols);

        // bin 轴 = 频率/阶次（矩阵的 rows 方向）
        QVector<double> bins;
        bins.resize(rows);
        for (int r = 0; r < rows; ++r) {
            bins[r] = (m.y != nullptr) ? m.y[r] : static_cast<double>(r);
        }

        // 颜色范围固定成数据的 z 区间：不固定的话每帧自动缩放，颜色会"呼吸"。
        double zmin = m.z[0];
        double zmax = m.z[0];
        const std::size_t total = static_cast<std::size_t>(rows) * static_cast<std::size_t>(cols);
        for (std::size_t i = 0; i < total; ++i) {
            zmin = std::min(zmin, m.z[i]);
            zmax = std::max(zmax, m.z[i]);
        }
        if (zmax - zmin < 1e-12) {
            zmax = zmin + 1.0; // 常值矩阵：给一个非退化区间，否则色标除零
        }
        waterfall_->setColorRange(zmin, zmax);
        if (auto *legend = plot_->legend()) {
            legend->setLimits(zmin, zmax);
        }

        // 逐列 push：一列 = 一个时刻/转速下的频谱。
        QVector<double> trace;
        trace.resize(rows);
        for (int c = 0; c < cols; ++c) {
            for (int r = 0; r < rows; ++r) {
                trace[r] = m.z[static_cast<std::size_t>(r) * static_cast<std::size_t>(cols)
                               + static_cast<std::size_t>(c)];
            }
            waterfall_->pushTrace(trace);
        }

        // **数据全部 same 之后才设 binValues / 样式 / 颜色模式**（data-workbench 顺序）。
        // `setBinValues` 放在 pushTrace 之后：这样每条 trace 的横坐标与迹线一起生效，
        // 不会在空 item 上先固定一个错误的 bin 区间。
        waterfall_->setBinValues(bins);
        waterfall_->setPlotStyle(Qwt3DWaterfall::RibbonMesh);
        waterfall_->setColorMode(Qwt3DWaterfall::ByAmplitude);
        waterfall_->attach(plot_);

        // 标题与轴标签按绑定表来（单位不猜，只用 spec 里声明的）。
        plot_->setTitle(QString::fromStdString(spec_.header.title));
        // `Qwt3DPlot` 的默认标题位置（`setTitlePosition(0.95)`）在固定模型视图下
        // 落在**底部中央**，正好压在横轴标题上。相对坐标是「屏幕比例、y 向下」，
        // 所以 0.04 ≈ 顶部 4%，和二维那边「标题在画布顶部」的观感一致。
        plot_->setTitlePosition(0.04);

        if (auto *coords = plot_->coordinates()) {
            QString x_label = QStringLiteral("x");
            QString y_label = QStringLiteral("depth");
            // 幅值轴沿用旧 WinForm 的叫法「幅值」，与下方切面图的 y 轴同名——
            // 两处叫法不一致时用户会以为是两个不同的量。
            QString z_label = QStringLiteral("幅值");
            if (!spec_.header.panels.empty()) {
                const domain::PanelSpec &panel = spec_.header.panels[0];
                // 深度轴（Y）= 二维热力图的横轴（时间/转速）
                x_label = axis_label(panel.x_pres);
                if (!panel.y_axes.empty()) {
                    // bin 轴（X）= 二维热力图的纵轴（频率/阶次）
                    y_label = axis_label(panel.y_axes[0]);
                }
            }
            coords->axes[X1].setLabelString(y_label); // bin 轴承载频率/阶次
            coords->axes[Y1].setLabelString(x_label); // 深度轴承载时间/转速
            coords->axes[Z1].setLabelString(z_label);
        }

        // 经典瀑布视角：数据就位后再设，避免空包围盒时算出的投影范围不合适。
        //
        // 三个轴的原始量纲差得很远（bin 是 Hz，深度是帧号，幅值是小量），
        // 所以先用 `AUTOFILL` 把每个轴归一到最大量程，再用 `setScale` 把深度轴
        // 压到 35%、幅值轴压到 60% —— 得到「宽扁地毯 + 纵深」的瀑布比例，
        // 也就是老 WinForm 那张图的样子。不压深度的话三轴等长，出来是个立方体。
        plot_->setRotation(55.0, 0.0, 25.0);
        plot_->setScale(1.0, 0.35, 0.6);
        plot_->setZoom(1.1);
        plot_->setViewportShift(0.0, 0.0);
        plot_->setAspectRatioMode(AUTOFILL);

        // 主题在这里落一次：`set_spec` 是唯一必经入口（对话框不会调 `set_theme`），
        // 放在这里才能保证 3D 前景色与切面图都按 `theme_` 走。
        apply_theme();
        setup_slice();
        rebuild_slice();

        plot_->update();
    }

    /// 切面图的横轴（时间/转速）标题与默认切面位置。每次 `set_spec` 重算一次。
    void setup_slice()
    {
        const domain::MatrixData &m = spec_.payload.matrix;
        if (slice_slider_ == nullptr || m.z == nullptr || m.rows == 0) {
            return;
        }

        slice_x_title_ = QStringLiteral("x");
        if (!spec_.header.panels.empty() && !spec_.header.panels[0].x_pres.label.empty()) {
            slice_x_title_ = axis_label(spec_.header.panels[0].x_pres);
        }

        // 默认切面 = **右栏「切面频率」对应的那一行**（旧窗同口径：`select_fs` 是
        // 分析参数，切面就该落在用户填的那个频率上）。没有 hint 时才退回"能量最大
        // 的那一行"——那个启发式在真实数据上会落到 12300 Hz 附近的噪声上。
        int best = 0;
        if (has_hint_ && m.y != nullptr) {
            double best_dist = std::numeric_limits<double>::infinity();
            for (std::uint32_t r = 0; r < m.rows; ++r) {
                const double dist = std::fabs(m.y[r] - slice_hint_);
                if (dist < best_dist) {
                    best_dist = dist;
                    best = static_cast<int>(r);
                }
            }
        } else {
            double best_sum = -std::numeric_limits<double>::infinity();
            for (std::uint32_t r = 0; r < m.rows; ++r) {
                double sum = 0.0;
                for (std::uint32_t c = 0; c < m.cols; ++c) {
                    sum += m.z[static_cast<std::size_t>(r) * m.cols + c];
                }
                if (sum > best_sum) {
                    best_sum = sum;
                    best = static_cast<int>(r);
                }
            }
        }

        slice_row_ = best;
        hint_row_ = has_hint_ ? best : -1;
        const int rows = static_cast<int>(m.rows);
        {
            const QSignalBlocker block(slice_slider_);
            slice_slider_->setRange(0, rows - 1);
            slice_slider_->setPageStep(std::max(1, rows / 10));
            slice_slider_->setValue(slice_row_);
        }
    }

    /// 把当前 `slice_row_` 那一行画成「幅值 vs 时间」。
    void rebuild_slice()
    {
        if (slice_plot_ == nullptr || slice_curve_ == nullptr) {
            return;
        }
        const domain::MatrixData &m = spec_.payload.matrix;
        if (m.z == nullptr || m.rows == 0 || m.cols == 0) {
            slice_curve_->setSamples(QVector< double >(), QVector< double >());
            slice_plot_->replot();
            return;
        }

        const int rows = static_cast<int>(m.rows);
        const int cols = static_cast<int>(m.cols);
        const int row = std::clamp(slice_row_, 0, rows - 1);
        slice_row_ = row;

        slice_x_.resize(static_cast<std::size_t>(cols));
        slice_y_.resize(static_cast<std::size_t>(cols));
        for (int c = 0; c < cols; ++c) {
            slice_x_[static_cast<std::size_t>(c)] =
                    (m.x != nullptr) ? m.x[c] : static_cast<double>(c);
            slice_y_[static_cast<std::size_t>(c)] =
                    m.z[static_cast<std::size_t>(row) * static_cast<std::size_t>(cols)
                        + static_cast<std::size_t>(c)];
        }
        slice_curve_->setSamples(slice_x_.data(), slice_y_.data(), cols);

        // 标题口径照旧 WinForm：「切面在频率 = 161 Hz」——**频率值必须写出来**，
        // 只给 bin 号等于让用户自己去数格子。
        //
        // 默认位置由 `select_fs` 决定，而 bin 步长未必整除它（实测步长 6.26 Hz），
        // 所以两种写法分开：落在设置值上时写设置值 + 真实 bin，用户拖到别处时
        // 只写真实 bin —— 标题里的数**永远是这条曲线真正对应的频率**，不编。
        const double freq = (m.y != nullptr) ? m.y[row] : static_cast<double>(row);
        const QString freq_text = QStringLiteral("%1").arg(freq, 0, 'g', 6);
        if (row == hint_row_ && has_hint_) {
            const QString hint_text = QStringLiteral("%1").arg(slice_hint_, 0, 'g', 6);
            slice_label_->setText(QStringLiteral("切面在频率 = %1 Hz（bin %2 Hz）")
                                          .arg(hint_text, freq_text));
        } else {
            slice_label_->setText(QStringLiteral("切面在频率 = %1 Hz").arg(freq_text));
        }

        slice_plot_->setAxisTitle(QwtPlot::xBottom, slice_x_title_);
        slice_plot_->setAxisTitle(QwtPlot::yLeft, QStringLiteral("幅值"));
        slice_plot_->replot();
    }

    static QString axis_label(const domain::AxisPresentation &pres)
    {
        QString text = QString::fromStdString(pres.label);
        if (!pres.unit.empty()) {
            text += QStringLiteral(" (") + QString::fromStdString(pres.unit) + QStringLiteral(")");
        }
        return text;
    }

    QWidget *container_ = nullptr;
    QSplitter *splitter_ = nullptr;
    QWidget *slice_panel_ = nullptr;
    QLabel *slice_label_ = nullptr;
    QSlider *slice_slider_ = nullptr;
    QwtPlot *slice_plot_ = nullptr;
    QwtPlotCurve *slice_curve_ = nullptr;
    QVector< double > slice_x_;
    QVector< double > slice_y_;
    QString slice_x_title_;
    int slice_row_ = 0;
    /// 右栏「切面频率」给的目标值（`select_fs`）。`has_hint_ == false` 时才用
    /// "能量最大的那一行"兜底。
    bool has_hint_ = false;
    double slice_hint_ = 0.0;
    /// 目标值落在哪一行；-1 = 用户已经自己拖过，标题只报真实 bin。
    int hint_row_ = -1;

    Qwt3DPlot *plot_ = nullptr;
    Qwt3DWaterfall *waterfall_ = nullptr;
    PlotSpec spec_;
    PlotTheme theme_ = PlotTheme::light();
    PlotViewport viewport_;
    std::uint64_t generation_ = 0;
};

} // namespace

bool Qwt3DWaterfallRenderer::can_render(const PlotSpecHeader &header) const
{
    if (header.form != domain::RenderForm::kHeatmap) {
        return false;
    }
    for (const domain::SeriesSpec &s : header.series) {
        if (!domain::role_allowed(s.role, domain::RenderForm::kHeatmap)) {
            return false;
        }
    }
    return true;
}

std::unique_ptr<IPlotHost> Qwt3DWaterfallRenderer::create_host(QWidget *parent)
{
    return std::make_unique<Qwt3DWaterfallHost>(parent);
}

bool Qwt3DWaterfallRenderer::render_offscreen(const PlotSpec &spec, const PlotTheme &theme,
                                              QImage *out, QString *err)
{
    // 与交互路径共用同一份装配（`set_spec` → `rebuild`），只是这里没有屏幕。
    Qwt3DWaterfallHost host(nullptr);
    host.set_theme(theme);
    const PlotUpdateResult r = host.set_spec(spec, 1);
    if (r.status != UpdateStatus::kApplied) {
        if (err != nullptr) {
            // **带上第一条 error 诊断**：只报 status 数字时，调用方看到的是
            // "装配失败：1"，还得去翻 `UpdateStatus` 的枚举才知道是契约拒绝、
            // 更不知道是哪条不变量。诊断码（`no_trace_anchor` 之类）才是可查的。
            QString why;
            for (const domain::PlotDiagnostic &d : r.diagnostics) {
                if (d.level == domain::DiagLevel::kError) {
                    why = QStringLiteral("%1: %2")
                                  .arg(QString::fromStdString(d.code))
                                  .arg(QString::fromStdString(d.detail));
                    break;
                }
            }
            *err = QStringLiteral("3D 装配失败（status=%1）%2")
                           .arg(static_cast<int>(r.status))
                           .arg(why.isEmpty() ? QString() : QStringLiteral(" —— ") + why);
        }
        return false;
    }
    return host.render_to(out, theme, err);
}

} // namespace ui
} // namespace dva
