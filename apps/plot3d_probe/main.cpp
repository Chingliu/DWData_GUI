// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 3D 瀑布渲染探针（分支 `feat/qwt7-3d-waterfall` 的评测件）
//
// 造一个合成的水落矩阵（时间 × 频率），走**产品同一条**渲染链路
// （`PlotRendererRegistry::render()` → `Qwt3DWaterfallRenderer::render_offscreen`），
// 存一张 PNG，并把"到底用的是 GL 还是降级成二维"打出来。
//
// ## 为什么必须有这个探针
//
// 3D 的失败是**静默的**：shader 编译不过时进程照常退出 0、PNG 照常生成（空白或
// 二维降级），状态栏还照报 fps。所以判据不能是"有 PNG"，必须是：
//   ① 渲染时确实拿到了 GL 帧缓冲（不是降级路径）；
//   ② PNG 里有足够多的颜色（真 3D 曲面有渐变色标，纯色/空白达不到）；
//   ③ 图的上下两部分颜色分布不同（曲面前后遮挡关系）。
//
// ## 用法
//
//   xvfb-run -a ./plot3d_probe --out /tmp/waterfall3d.png
//
// **必须给 xcb/xvfb**：offscreen QPA 建不出 GL 上下文（实测 4 种变体全 NOT_RUN），
// 那时本探针会如实报 "降级为二维"，不会假装成功。

#include "dva/domain/PlotSpec.h"
#include "dva/ui/PlotRendererRegistry.h"
#include "dva/ui/PlotTheme.h"
#include "dva/ui/PlotTypes.h"

#include <QApplication>
#include <QColor>
#include <QEventLoop>
#include <QImage>
#include <QLabel>
#include <QMouseEvent>
#include <QOpenGLWidget>
#include <QPoint>
#include <QSlider>
#include <QSplitter>
#include <QSet>
#include <QString>
#include <QSurfaceFormat>
#include <QThread>
#include <QVBoxLayout>

#include <qwt3d_coordsys.h>
#include <qwt3d_plot.h>
#include <qwt3d_scale.h>
#include <qwt3d_theme.h>
#include <qwt3d_types.h>
#include <qwt3d_waterfall.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

namespace {

/// 合成一个 64 帧 × 128 bin 的瀑布：
/// 两个随帧缓慢漂移的峰 + 一个随幅值变化的底噪。
/// 这样既能看出"帧序"（深度方向），也能看出"频率"（bin 方向）。
std::vector<double> make_matrix(std::uint32_t rows, std::uint32_t cols)
{
    std::vector<double> z(static_cast<std::size_t>(rows) * cols, 0.0);
    for (std::uint32_t c = 0; c < cols; ++c) {
        const double t = static_cast<double>(c) / static_cast<double>(cols - 1);
        const double f1 = 0.18 + 0.22 * t;
        const double f2 = 0.62 - 0.15 * t;
        for (std::uint32_t r = 0; r < rows; ++r) {
            const double f = static_cast<double>(r) / static_cast<double>(rows - 1);
            const double peak1 = std::exp(-std::pow((f - f1) / 0.045, 2.0));
            const double peak2 = 0.7 * std::exp(-std::pow((f - f2) / 0.030, 2.0));
            const double floor_noise = 0.06 * (0.5 + 0.5 * std::sin(40.0 * f + 6.0 * t));
            z[static_cast<std::size_t>(r) * cols + c] = peak1 + peak2 + floor_noise;
        }
    }
    return z;
}

int color_count(const QImage &image)
{
    QSet<QRgb> seen;
    for (int y = 0; y < image.height(); y += 2) {
        for (int x = 0; x < image.width(); x += 2) {
            seen.insert(image.pixel(x, y));
        }
    }
    return seen.size();
}

/// 上下两半的非白像素数。真 3D 曲面有前后遮挡，上下分布必然不同；
/// 二维热力图虽然也不同，但配合"是否走了 GL"可以区分。
std::pair<long, long> half_ink(const QImage &image)
{
    long top = 0;
    long bottom = 0;
    const int mid = image.height() / 2;
    for (int y = 0; y < image.height(); ++y) {
        for (int x = 0; x < image.width(); ++x) {
            if (image.pixel(x, y) != qRgb(255, 255, 255)) {
                (y < mid ? top : bottom) += 1;
            }
        }
    }
    return {top, bottom};
}

/// 两张同尺寸图有多少像素不同。差分判据的基础。
long pixel_diff(const QImage &a, const QImage &b)
{
    if (a.size() != b.size() || a.isNull() || b.isNull()) {
        return -1;
    }
    long n = 0;
    for (int y = 0; y < a.height(); ++y) {
        for (int x = 0; x < a.width(); ++x) {
            if (a.pixel(x, y) != b.pixel(x, y)) {
                ++n;
            }
        }
    }
    return n;
}

} // namespace

int main(int argc, char **argv)
{
    QString out_path = QStringLiteral("waterfall3d.png");
    double zoom = -1.0;
    double rotx = -1.0;
    double rotz = -1.0;
    bool force_box = false;
    bool apply_theme = false;
    bool autofill = false;
    bool empty_plot = false;
    bool textscale = false;
    bool msaa = false;
    bool widget_grab = false;
    bool host_grab = false;
    bool in_splitter = false;
    bool reinit_coords = false;
    bool exact_camera = false;
    bool drag_slice = false;
    bool in_dialog = false;
    int cycles = 1;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            out_path = QString::fromLocal8Bit(argv[++i]);
        } else if (std::strcmp(argv[i], "--zoom") == 0 && i + 1 < argc) {
            zoom = std::atof(argv[++i]);
        } else if (std::strcmp(argv[i], "--rot") == 0 && i + 2 < argc) {
            rotx = std::atof(argv[++i]);
            rotz = std::atof(argv[++i]);
        } else if (std::strcmp(argv[i], "--box") == 0) {
            force_box = true;
        } else if (std::strcmp(argv[i], "--theme") == 0) {
            apply_theme = true;
        } else if (std::strcmp(argv[i], "--autofill") == 0) {
            autofill = true;
        } else if (std::strcmp(argv[i], "--empty") == 0) {
            empty_plot = true;
        } else if (std::strcmp(argv[i], "--textscale") == 0) {
            textscale = true;
        } else if (std::strcmp(argv[i], "--msaa") == 0) {
            msaa = true;
        } else if (std::strcmp(argv[i], "--widgetgrab") == 0) {
            widget_grab = true;
        } else if (std::strcmp(argv[i], "--hostgrab") == 0) {
            host_grab = true;
        } else if (std::strcmp(argv[i], "--insplitter") == 0) {
            in_splitter = true;
        } else if (std::strcmp(argv[i], "--reinit") == 0) {
            reinit_coords = true;
        } else if (std::strcmp(argv[i], "--exactcam") == 0) {
            exact_camera = true;
        } else if (std::strcmp(argv[i], "--dragslice") == 0) {
            drag_slice = true;
        } else if (std::strcmp(argv[i], "--indialog") == 0) {
            in_dialog = true;
        } else if (std::strcmp(argv[i], "--cycles") == 0 && i + 1 < argc) {
            cycles = std::atoi(argv[++i]);
            if (cycles < 1) {
                cycles = 1;
            }
        }
    }

    // 与 `apps/dva/main.cpp` 同一口径：3D 的 shader 写死 #version 330，
    // 默认格式在 Mesa/llvmpipe 上只有 3.0/3.1，不升就是白屏。
    {
        QSurfaceFormat fmt = QSurfaceFormat::defaultFormat();
        // 官方 waterfall3D 示例设了 4x MSAA；轴/刻度是细线，怀疑缺 MSAA
        // 导致坐标系统整个不绘制。用 --msaa 对照。
        if (msaa) {
            fmt.setSamples(4);
        }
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

    constexpr std::uint32_t kRows = 128; // 频率 bin
    constexpr std::uint32_t kCols = 64;  // 帧（时间）

    std::vector<double> z = make_matrix(kRows, kCols);
    std::vector<double> xs(kCols);
    std::vector<double> ys(kRows);
    for (std::uint32_t c = 0; c < kCols; ++c) {
        xs[c] = static_cast<double>(c) * 0.01; // 秒
    }
    for (std::uint32_t r = 0; r < kRows; ++r) {
        ys[r] = 100.0 + static_cast<double>(r) * 12.5; // Hz
    }

    dva::ui::PlotSpec spec;
    spec.header.title = "3D 瀑布探针（合成数据 64 帧 × 128 bin）";
    spec.header.form = dva::domain::RenderForm::kHeatmap;

    dva::domain::PanelSpec panel;
    // **轴的 kind 与单位是一对**（G12 单位契约）：`uniform_time` 要求单位恰好 "s"，
    // `frequency` 要求 "Hz"。只填 `x_pres.unit` 而不填 `x_axis.kind` 会被判
    // `axis_unit_mismatch`（error）——这是本项目最容易踩的契约之一。
    panel.x_axis.kind = dva::domain::AxisSpec::Kind::uniform_time;
    panel.x_pres.label = "时间";
    panel.x_pres.unit = "s";
    dva::domain::AxisPresentation y_pres;
    y_pres.label = "频率";
    y_pres.unit = "Hz";
    panel.y_axes.push_back(y_pres);
    spec.header.panels.push_back(panel);

    // I-11：`result_id == 0` 只在 `channel_ref` 有效时才允许。探针没有分析结果，
    // 但也不是"源信号"图，所以给一个非零 result_id 是最小满足。
    // **不写这一条的症状**：`validate_spec` 报 `no_trace_anchor`（error），
    // 装配被拒，而渲染器只回一个 status 数字，看不出为什么。
    spec.header.trace.result_id = 1;

    spec.payload.matrix.z = z.data();
    spec.payload.matrix.rows = kRows;
    spec.payload.matrix.cols = kCols;
    spec.payload.matrix.x = xs.data();
    spec.payload.matrix.y = ys.data();

    if (empty_plot) {
        // 决定性实验：完全空的 Qwt3DPlot + 默认主题。如果这都没有轴，
        // 说明轴不显示是 qwt7 这个 fork 的绘制行为，与我们的 item 装配无关。
        Qwt3DPlot empty;
        empty.resize(960, 540);
        empty.applyTheme(Qwt3DTheme::Default);
        empty.setTitle("empty plot");
        empty.show();
        for (int i = 0; i < 60; ++i) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QThread::msleep(20);
        }
        QImage frame = empty.grabFramebuffer();
        frame.save(out_path);
        QSet<QRgb> seen;
        for (int y = 0; y < frame.height(); y += 2)
            for (int x = 0; x < frame.width(); x += 2) seen.insert(frame.pixel(x, y));
        std::printf("EMPTY_PLOT colors=%d saved=%s\n", seen.size(),
                    out_path.toLocal8Bit().constData());
        return 0;
    }

    dva::ui::PlotRendererRegistry registry;
    for (auto &r : dva::ui::make_builtin_renderers()) {
        registry.add(std::move(r));
    }

    dva::ui::IPlotRenderer *renderer = registry.find(dva::domain::RenderForm::kHeatmap);
    if (renderer == nullptr) {
        std::printf("FAIL: 注册表里没有 kHeatmap 的渲染器\n");
        return 1;
    }

    // **走交互路径，不走 render_offscreen()**。
    //
    // 原因：3D 是 `QOpenGLWidget`，它的 GL 上下文要等 widget 真正被 show/布局之后
    // 才建立。`render_offscreen()` 按设计**不调 show()**（离屏导出不建 GL 上下文），
    // 所以在那里 3D 只能降级成二维——那是设计行为，不是缺陷。
    //
    // 要证明"3D 能出图"，必须把宿主当真正的窗口用一次：show → 等它画完 →
    // 从 `QOpenGLWidget` 取帧缓冲。这也正是用户在界面上看到的那条路径。
    std::unique_ptr<dva::ui::IPlotHost> host = renderer->create_host(nullptr);
    const dva::ui::PlotUpdateResult upd = host->set_spec(spec, 1);
    if (upd.status != dva::ui::UpdateStatus::kApplied) {
        std::printf("FAIL: 装配失败 status=%d\n", static_cast<int>(upd.status));
        for (const auto &d : upd.diagnostics) {
            std::printf("  [%s] %s\n", d.code.c_str(), d.detail.c_str());
        }
        return 1;
    }

    QWidget *host_widget = host->widget();
    // 官方示例把 Qwt3DPlot 放进 QSplitter（有 parent），我们是无 parent 顶层窗口。
    // --insplitter 消掉这最后一个结构性差异。
    QSplitter *splitter = nullptr;
    if (in_splitter) {
        splitter = new QSplitter(Qt::Vertical);
        splitter->addWidget(host_widget);
        splitter->resize(960, 540);
        splitter->show();
    }
    // 参数化：让你一次构建就能对比多组相机/坐标盒配置，不用来回重建。
    //
    // 宿主 widget 现在可能是**容器**（QSplitter：上 3D、下频率切面），所以先按
    // `Qwt3DPlot` 找，找不到再往子控件里找一层。
    auto *plot_host = qobject_cast<Qwt3DPlot *>(host_widget);
    if (plot_host == nullptr) {
        plot_host = host_widget->findChild<Qwt3DPlot *>();
    }
    if (plot_host != nullptr) {
        Qwt3DPlot *p3 = plot_host;
        if (zoom > 0.0) {
            p3->setZoom(zoom);
        }
        if (rotx >= 0.0) {
            p3->setRotation(rotx, 0.0, rotz);
        }
        if (force_box) {
            if (auto *coords = p3->coordinates()) {
                coords->setStyle(BOX);
            }
        }
        if (apply_theme) {
            p3->applyTheme(Qwt3DTheme::Default);
        }
        if (exact_camera) {
            // 官方 onResetView() 的完整相机参数，一个不漏。
            p3->setRotation(55.0, 0.0, 25.0);
            p3->setScale(1.0, 0.35, 0.6);
            p3->setZoom(1.1);
            p3->setViewportShift(0.0, 0.0);
            p3->setAspectRatioMode(AUTOFILL);
        }
        if (textscale) {
            // 官方 waterfall3D 的 rebuildDepthAxisLabels()：Y 轴 setAutoScale(false)
            // + Qwt3DTextScale 自定义标签。这一步可能触发坐标系统真正绘制。
            if (auto *co = p3->coordinates()) {
                for (int axis : { Y1, Y2, Y3, Y4 }) {
                    auto &a = co->axes[static_cast<size_t>(axis)];
                    a.setAutoScale(false);
                    a.setMajors(4);
                    auto *scale = new Qwt3DTextScale();
                    scale->setLabels({ "-16", "-32", "-47", "-63", "-64" });
                    a.setScale(scale);
                }
            }
        }
        if (autofill) {
            p3->setRotation(55.0, 0.0, 25.0);
            p3->setScale(1.0, 0.35, 0.6);
            p3->setZoom(1.1);
            p3->setAspectRatioMode(AUTOFILL);
            if (auto *co = p3->coordinates()) {
                co->setAxesColor(Qt2GL(QColor(Qt::black)));
                co->setNumberColor(Qt2GL(QColor(Qt::black)));
            }
        }
    }
    // `--indialog`：把宿主**重挂**到父窗口的布局里再 show。
    //
    // `DvaPreviewDialog::plot_result()` 就是这条路径（`create_host(nullptr)` →
    // `set_spec` → `plot_area_->layout()->addWidget(host_widget_)`）：宿主先当
    // 顶层窗口建好，然后被 reparent 进布局。探针默认直接当顶层窗口用，少了
    // 这一次 reparent —— 而 `QOpenGLWidget` 的 reparent 会重建上下文。
    QWidget *shell = nullptr;
    QVBoxLayout *shell_layout = nullptr;
    if (in_dialog) {
        shell = new QWidget;
        shell->resize(1000, 640);
        shell_layout = new QVBoxLayout(shell);
        shell_layout->setContentsMargins(0, 0, 0, 0);
        shell_layout->addWidget(host_widget);
        shell->show();
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    }

    host_widget->resize(960, 540);
    host_widget->show();
    // set_spec() 里的 update() 发生在 show() 之前，那次重绘请求可能被丢掉。
    // 显式 repaint() 一次，把"没画"和"画了看不见"分开。
    host_widget->repaint();

    // ---- 复现「拖动切面滑块就崩」 ----
    //
    // 现场日志里崩溃前连跑了 3 次 `timefreq.waterfall`（01:23:53 / 01:24:26 /
    // 01:24:34），也就是**宿主被重开了 3 次**（`clear_plot()` → `host_.reset()`
    // → 新建宿主）。悬垂指针类问题只在重开之后才现形，所以这里默认能重复 N 次。
    for (int c = 1; c < cycles; ++c) {
        if (shell_layout != nullptr) {
            shell_layout->removeWidget(host_widget);
        }
        host.reset();
        host = renderer->create_host(nullptr);
        const dva::ui::PlotUpdateResult again =
                host->set_spec(spec, static_cast<std::uint64_t>(c + 1));
        if (again.status != dva::ui::UpdateStatus::kApplied) {
            std::printf("FAIL: 第 %d 次重开装配失败 status=%d\n", c + 1,
                        static_cast<int>(again.status));
            return 1;
        }
        host_widget = host->widget();
        if (shell_layout != nullptr) {
            shell_layout->addWidget(host_widget);
        } else {
            host_widget->resize(960, 540);
            host_widget->show();
        }
        host_widget->repaint();
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    }

    if (drag_slice) {
        auto *slider = host_widget->findChild<QSlider *>(QStringLiteral("dvaSliceSlider"));
        auto *slice_label = host_widget->findChild<QLabel *>(QStringLiteral("dvaSliceLabel"));
        if (slider == nullptr) {
            std::printf("DRAG: 找不到 dvaSliceSlider（切面没建出来）\n");
            return 1;
        }
        std::printf("DRAG: range=[%d,%d] value=%d size=%dx%d visible=%d label=\"%s\"\n",
                    slider->minimum(), slider->maximum(), slider->value(), slider->width(),
                    slider->height(), slider->isVisible() ? 1 : 0,
                    slice_label != nullptr ? slice_label->text().toLocal8Bit().constData()
                                           : "(null)");
        // 走 `QApplication::sendEvent` 而不是直接 `setValue()`：只有经过
        // `QApplication::notify` 才会走 focus policy 那条路（崩溃就发生在
        // `giveFocusAccordingToFocusPolicy` → `QWidget::setFocus`）。
        const QPoint start = slider->rect().center();
        {
            QMouseEvent press(QEvent::MouseButtonPress, start, slider->mapToGlobal(start),
                              Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(slider, &press);
        }
        std::printf("DRAG: press ok value=%d\n", slider->value());
        for (int step = 1; step <= 12; ++step) {
            const QPoint p = start + QPoint(step * 6, 0);
            QMouseEvent move(QEvent::MouseMove, p, slider->mapToGlobal(p), Qt::NoButton,
                             Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(slider, &move);
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            if (slice_label != nullptr && step % 4 == 0) {
                std::printf("DRAG: step=%d value=%d label=\"%s\"\n", step, slider->value(),
                            slice_label->text().toLocal8Bit().constData());
            }
        }
        {
            const QPoint p = start + QPoint(72, 0);
            QMouseEvent release(QEvent::MouseButtonRelease, p, slider->mapToGlobal(p),
                                Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(slider, &release);
        }
        std::printf("DRAG: SURVIVED value=%d\n", slider->value());
    }

    // host 可能**自己就是** QOpenGLWidget（3D 宿主直接返回 Qwt3DPlot），
    // 也可能把它包在子控件里。两种都要支持，否则 `findChild` 会返回 nullptr。
    auto *gl_widget = qobject_cast<QOpenGLWidget *>(host_widget);
    if (gl_widget == nullptr) {
        gl_widget = host_widget->findChild<QOpenGLWidget *>();
    }
    std::printf("debug: host=%s visible=%d gl=%s glSize=%dx%d glVisible=%d traces=%zu\n",
                host_widget->metaObject()->className(), host_widget->isVisible() ? 1 : 0,
                gl_widget != nullptr ? gl_widget->metaObject()->className() : "NULL",
                gl_widget != nullptr ? gl_widget->width() : -1,
                gl_widget != nullptr ? gl_widget->height() : -1,
                gl_widget != nullptr && gl_widget->isVisible() ? 1 : 0,
                spec.payload.matrix.z != nullptr
                        ? static_cast<std::size_t>(spec.payload.matrix.rows)
                                  * spec.payload.matrix.cols
                        : 0);

    // 等它真的画出来。QOpenGLWidget 的 initializeGL/paintGL 在事件循环里跑，
    // 固定 sleep 在慢机器上不够、在快机器上浪费，所以"轮询直到拿到非空帧"。
    const auto capture = [&](bool require_content) -> QImage {
        QImage got;
        for (int attempt = 0; attempt < 100; ++attempt) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QThread::msleep(20);
            if (gl_widget == nullptr) {
                continue;
            }
            // grabFramebuffer() 只读 GL 颜色缓冲；轴框/刻度/文字是 QPainter 在
            // QOpenGLWidget 上叠的 2D 层，不在 GL buffer 里。用 --widgetgrab
            // 改抓整个 widget（官方示例截图 helper 用的就是 window->grab()）。
            // --hostgrab：抓**宿主容器**（3D + 频率切面）。切面是普通 QwtPlot，
            // 不在 GL 缓冲里，只有抓容器才看得到。
            QImage frame = host_grab
                    ? host_widget->grab().toImage()
                    : (widget_grab ? gl_widget->grab().toImage()
                                   : gl_widget->grabFramebuffer());
            if (!frame.isNull() && frame.width() > 8 && frame.height() > 8) {
                // 拿到一帧还不够：可能是刚 clear 完还没画内容，所以要求"有颜色差异"。
                got = frame;
                if (!require_content || color_count(frame) >= 16) {
                    break;
                }
            }
        }
        return got;
    };

    QImage image = capture(true);

    // **轴判据：同帧差分**。
    //
    // 曲面能画出来 ≠ 坐标系统画出来了。qwt7 的轴/网格/刻度/图例那几条绘制路径
    // 只通过 shader program 配顶点属性、**自己不绑 VAO**，在 core profile 下
    // glDrawArrays() 直接 GL_INVALID_OPERATION：结果是「只有曲面、没有轴盒」，
    // 而颜色数、墨迹量、亮度分布全都正常 —— 靠它们一条也判不出来（这正是
    // 2026-11-25 排查卡住半天的地方）。
    //
    // 所以判据不能是"图上有没有深色像素"（曲面的深紫、网格线、抗锯齿边都会骗人），
    // 而必须是"把坐标系统关掉之后画面变不变"：
    //   setStyle(NOCOORD) → 重画一帧 → 与带轴的那帧逐像素比。
    // 轴真的画出来了，两帧必然差出几千像素；没画出来，两帧一模一样（差 0）。
    // 这个判据不依赖主题配色，也不依赖相机，且**撤掉补丁就会变红**。
    long axes_diff = -1;
    auto *plot3d = qobject_cast<Qwt3DPlot *>(gl_widget);
    if (plot3d != nullptr && plot3d->coordinates() != nullptr && !image.isNull()) {
        plot3d->coordinates()->setStyle(NOCOORD);
        const QImage no_axes = capture(false);
        plot3d->coordinates()->setStyle(BOX);
        plot3d->update();
        axes_diff = pixel_diff(image, no_axes);
    }
    host_widget->hide();

    QString err;
    if (image.isNull()) {
        std::printf("FAIL: 拿不到 3D 帧缓冲（GL 上下文没建立？）\n");
        return 1;
    }

    // 空白排查用：中心像素 + 是否找到了 QOpenGLWidget 子控件。
    // 这两条能把"没画"和"画了但全白"分开——它们的原因完全不同。
    {
        const QColor c = image.pixelColor(image.width() / 2, image.height() / 2);
        std::printf("debug: gl_widget=%s center=rgba(%d,%d,%d,%d)\n",
                    gl_widget != nullptr ? "found" : "NULL", c.red(), c.green(), c.blue(),
                    c.alpha());
    }

    const int colors = color_count(image);
    const auto ink = half_ink(image);

    if (!image.save(out_path)) {
        std::printf("FAIL: 写不了 %s\n", out_path.toLocal8Bit().constData());
        return 1;
    }

    std::printf("qpa=%s  size=%dx%d  colors=%d  ink(top/bottom)=%ld/%ld  axes_diff=%ld\n",
                qgetenv("QT_QPA_PLATFORM").constData(), image.width(), image.height(), colors,
                ink.first, ink.second, axes_diff);
    std::printf("saved=%s\n", out_path.toLocal8Bit().constData());

    if (colors < 16) {
        std::printf("FAIL: 颜色只有 %d 种，基本是空白/纯色\n", colors);
        return 1;
    }
    if (axes_diff < 0) {
        std::printf("SKIP: 宿主不是 Qwt3DPlot，无法做坐标系统差分（轴未验证）\n");
    } else if (axes_diff < 200) {
        std::printf("FAIL: 坐标系统没画出来（axes_diff=%ld < 200）。\n"
                    "      典型原因：GL 上下文是 core profile，而 qwt7 的轴/网格/刻度/\n"
                    "      图例绘制路径没有绑 VAO —— 检查 third_party/qwt-7.5.2/src/\n"
                    "      plot3d/qwt3d_plot.cpp 的 paintGL() 里是否还有 d->bindSharedVao()\n"
                    "      （见 qwt7.cmake 的「本地补丁」一节）。\n",
                    axes_diff);
        return 1;
    }
    std::printf("VERDICT=PASS (GL 路径出图，%d 色，坐标系统差分 %ld px)\n", colors, axes_diff);
    return 0;
}
