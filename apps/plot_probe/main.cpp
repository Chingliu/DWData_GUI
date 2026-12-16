// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// P6-S0 探针（对应 T-VIEW-022 的 S0 形态、设计 §11.1 与 §8.1）
//
// 四件事，全部是"必须实测、不能靠文档印象"的：
//
//   ① 离屏出图：**不调 show()**，用 resize → plotLayout()->activate() →
//      updateAxes → QwtPlotRenderer::render 出 PNG，并证明 PNG 非空
//      （文件大小 + 不同颜色数）。P0 的 BodeChart.cpp 注释说 activate 是
//      protected，本机 6.3.0 头文件说 public（qwt_plot_layout.h:83）——
//      谁对只能靠跑一次。
//
//   ② 6 个交互类的实测：zoomer 的右键语义、magnifier 的默认 wheelFactor、
//      panner 的默认鼠标键、picker 的显示模式、closestPoint 的复杂度
//      （7.68M 点能不能每次鼠标移动都调）、replot 耗时。
//
//   ③ 字体与 DPI 清单：QPA 平台名、候选中文字体族、inFont(频) 的真实结果、
//      logicalDotsPerInch、devicePixelRatio。判"字体存在"要用 inFont，
//      不能用 family 是否存在——缺字形时宽度仍然是正的，画出来是方块。
//
//   ④ 把上面的数字写成 JSON，供 docs/status/P6-fonts-dpi.md 与门禁引用。
//
// 退出码：0 = 探针全部通过；1 = 有断言失败（PNG 空、字体缺字形等）；
//         2 = 环境不可用（没有 QPA / 没有字体库）。

#include <QApplication>
#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QFontDatabase>
#include <QFontMetrics>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPainter>
#include <QScreen>
#include <QSet>
#include <QStringList>

#include <algorithm>
#include <cmath> // std::log10/fmod/sin：MSVC 会间接带进来，GCC 9.3 不会
#include <cstdio>
#include <vector>

#include "adapters/dvres_store.h"
#include "plot_bindings.h" // 与 dva.exe 共用（S4a 起不再私有）
#include "engine_e2e.h"
#include "qbin_loader.h"

#include "display/DisplaySampler.h" // 性能段要直接测采样器

#include "dva/ui/PlotRendererRegistry.h"
#include "dva/ui/PlotSpecBuilder.h"
#include "dva/ui/PlotSpecDigest.h"
#include "dva/ui/PlotTheme.h"

#include <qwt_plot.h>
#include <qwt_plot_canvas.h>
#include <qwt_plot_curve.h>
#include <qwt_plot_grid.h>
#include <qwt_plot_layout.h>
#include <qwt_plot_magnifier.h>
#include <qwt_plot_panner.h>
#include <qwt_plot_picker.h>
#include <qwt_plot_renderer.h>
#include <qwt_plot_axis_zoomer.h>
#include <qwt_abstract_scale_draw.h>
#include <qwt_scale_widget.h>
#include <qwt_text.h>

namespace {

// 三个别名：本文件是 apps 层，用得到 application / domain / ui 三层。
namespace application = dva::application;
namespace domain = dva::domain;
namespace ui = dva::ui;
namespace probe = dva::probe;

int failures = 0;

void check(bool ok, const char *what)
{
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) {
        ++failures;
    }
}

/// 造一条"像频谱"的曲线：幅值随频率衰减 + 一个共振峰。
void fill_magnitude(std::vector<double> *x, std::vector<double> *y, std::size_t n)
{
    x->resize(n);
    y->resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        const double f = 1.0 + 999.0 * static_cast<double>(i) / static_cast<double>(n - 1);
        (*x)[i] = f;
        // 1/f 衰减 + 200 Hz 附近一个共振峰（dB 量纲）
        (*y)[i] = -20.0 * std::log10(f) + 30.0 / (1.0 + ((f - 200.0) / 8.0) * ((f - 200.0) / 8.0));
    }
}

/// 相位：随频率线性滞后并回绕到 [-180,180]。
void fill_phase(std::vector<double> *x, std::vector<double> *y, std::size_t n)
{
    x->resize(n);
    y->resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        const double f = 1.0 + 999.0 * static_cast<double>(i) / static_cast<double>(n - 1);
        (*x)[i] = f;
        double ph = -std::fmod(f * 0.9, 360.0);
        if (ph < -180.0) {
            ph += 360.0;
        }
        (*y)[i] = ph;
    }
}

/// 12 个配色点（设计 §10.3）里与"出图是否正常"最相关的几个，逐个设。
void apply_theme(QwtPlot *plot, bool dark)
{
    const QColor canvas = dark ? QColor(0x20, 0x20, 0x20) : QColor(0xff, 0xff, 0xff);
    const QColor grid_major = dark ? QColor(0x50, 0x50, 0x50) : QColor(0xd0, 0xd0, 0xd0);
    const QColor grid_minor = dark ? QColor(0x38, 0x38, 0x38) : QColor(0xe8, 0xe8, 0xe8);
    const QColor axis = dark ? QColor(0xc8, 0xc8, 0xc8) : QColor(0x30, 0x30, 0x30);
    const QColor text = dark ? QColor(0xe8, 0xe8, 0xe8) : QColor(0x20, 0x20, 0x20);

    plot->setCanvasBackground(QBrush(canvas));

    auto *grid = new QwtPlotGrid();
    grid->setMajorPen(QPen(grid_major, 1.0));
    grid->setMinorPen(QPen(grid_minor, 1.0, Qt::DotLine));
    grid->enableXMin(true);
    grid->enableYMin(true);
    grid->attach(plot);

    // 循环变量**不能**叫 `axis`：上面那个 `const QColor axis` 会被它遮蔽，于是
    // `pal.setColor(..., axis)` 拿到的是枚举值而不是颜色——轴色从来没生效过。
    // 这个阴影在 MSVC 侧一直没被发现，因为 `apps/plot_probe` 只在
    // `DVA_BUILD_UI=ON` 时构建，而 Windows 侧默认不开 UI；2026-11-07 麒麟首次
    // UI 构建时 GCC 报 `axis set but not used` 才暴露出来。
    for (int axis_id = QwtPlot::yLeft; axis_id <= QwtPlot::xBottom; ++axis_id) {
        plot->setAxisFont(axis_id, QFont(QStringLiteral("Microsoft YaHei"), 9));
        // **设计 §10.3 第 4 点写错了**：6.3.0 的 `QwtScaleWidget` 没有
        // `setScalePen()`，`QwtScaleDraw` / `QwtAbstractScaleDraw` 也没有 `setPen()`
        // ——只有 `setPenWidthF(qreal)`。轴线与刻度的**颜色**走调色板：
        // `qwt_scale_widget.cpp:433` 是 `scaleDraw->draw(painter, palette())`，
        // 文字用 `palette().color(QPalette::Text)`（:696）。
        if (QwtScaleWidget *w = plot->axisWidget(axis_id)) {
            QPalette pal = w->palette();
            pal.setColor(QPalette::Text, axis);
            pal.setColor(QPalette::WindowText, axis);
            w->setPalette(pal);
            if (QwtAbstractScaleDraw *draw = plot->axisScaleDraw(axis_id)) {
                draw->setPenWidthF(1.0);
            }
        }
    }

    QwtText title(QString::fromUtf8("离屏探针：伯德图（幅值/相位）"));
    title.setColor(text);
    title.setFont(QFont(QStringLiteral("Microsoft YaHei"), 11));
    plot->setTitle(title);
}

std::size_t count_colors(const QImage &img, int step)
{
    QSet<QRgb> colors;
    for (int y = 0; y < img.height(); y += step) {
        for (int x = 0; x < img.width(); x += step) {
            colors.insert(img.pixel(x, y));
        }
    }
    return static_cast<std::size_t>(colors.size());
}

QString sha256_of_file(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        return QString();
    }
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(&f);
    return QString::fromLatin1(hash.result().toHex());
}

/// closestPoint 的单次平均耗时（µs）。n 越大越能看出是不是 O(n)。
double time_closest_point(std::size_t n, int repeats)
{
    QwtPlot plot;
    plot.resize(800, 600);
    std::vector<double> x;
    std::vector<double> y;
    fill_magnitude(&x, &y, n);
    QwtPlotCurve curve;
    curve.setSamples(x.data(), y.data(), static_cast<int>(n));
    curve.attach(&plot);
    plot.setAxisScale(QwtPlot::xBottom, x.front(), x.back());
    plot.setAxisScale(QwtPlot::yLeft, -100.0, 40.0);
    plot.replot();

    const QRect canvas = plot.canvas()->rect();
    const QPointF pos(canvas.center().x() + 3.5, canvas.center().y() - 2.5);

    QElapsedTimer timer;
    timer.start();
    volatile int sink = 0;
    for (int i = 0; i < repeats; ++i) {
        double dist = 0.0;
        sink += curve.closestPoint(pos, &dist);
    }
    const double us = static_cast<double>(timer.nsecsElapsed()) / 1000.0 / repeats;
    (void)sink;
    return us;
}

/// replot 的中位耗时（ms）。
double median_replot_ms(int repeats)
{
    QwtPlot plot;
    plot.resize(960, 540);
    std::vector<double> x;
    std::vector<double> y;
    fill_magnitude(&x, &y, 4000);
    QwtPlotCurve curve;
    curve.setSamples(x.data(), y.data(), static_cast<int>(x.size()));
    curve.attach(&plot);
    plot.setAxisScale(QwtPlot::xBottom, x.front(), x.back());
    plot.setAxisScale(QwtPlot::yLeft, -100.0, 40.0);
    plot.replot();

    std::vector<double> samples;
    QElapsedTimer timer;
    for (int i = 0; i < repeats; ++i) {
        timer.start();
        plot.replot();
        samples.push_back(static_cast<double>(timer.nsecsElapsed()) / 1.0e6);
    }
    std::sort(samples.begin(), samples.end());
    return samples[samples.size() / 2];
}

/// 离屏渲染的中位耗时（ms）。
///
/// **为什么不测 replot()**：未 show() 时 `replot()` 走的是退化画布，实测
/// 0.01 ms——设计 §11.1 明确警告过这个"0 ms 的假耗时"（Qwt 报告 §5-3）。
/// 拿它当性能证据就是假绿。离屏路径真正该测的是 `QwtPlotRenderer::render()`。
double median_render_ms(QwtPlot *plot, int w, int h, int repeats)
{
    std::vector<double> samples;
    QElapsedTimer timer;
    for (int i = 0; i < repeats; ++i) {
        QImage img(w, h, QImage::Format_ARGB32_Premultiplied);
        img.fill(Qt::white);
        QPainter painter(&img);
        QwtPlotRenderer renderer;
        renderer.setDiscardFlag(QwtPlotRenderer::DiscardBackground, false);
        timer.start();
        renderer.render(plot, &painter, QRectF(0, 0, w, h));
        samples.push_back(static_cast<double>(timer.nsecsElapsed()) / 1.0e6);
        painter.end();
    }
    std::sort(samples.begin(), samples.end());
    return samples[samples.size() / 2];
}

QString mouse_button_name(Qt::MouseButton b)
{
    switch (b) {
    case Qt::NoButton:
        return QStringLiteral("NoButton");
    case Qt::LeftButton:
        return QStringLiteral("LeftButton");
    case Qt::RightButton:
        return QStringLiteral("RightButton");
    case Qt::MiddleButton:
        return QStringLiteral("MiddleButton");
    default:
        return QStringLiteral("Other");
    }
}

// ---------------------------------------------------------------- 绑定表驱动

QByteArray read_all(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        return QByteArray();
    }
    return f.readAll();
}

/// **合成数据**，不是引擎输出。
///
/// 这一段的存在只为验证"绑定表 → Builder → 渲染器 → PNG"这条链路本身；
/// 探针的 JSON 里每条记录都写 `data_source:"synthetic"`，免得有人把这张图
/// 当成真实分析结果。真实链路的 E2E（`.dxd` → 算子）在 S2 的后续窗口接。
void fill_series(const std::string &axis, std::vector<double> *v, std::size_t n)
{
    v->resize(n);
    double lo = 0.0;
    double hi = 1.0;
    if (axis == "frequency") {
        lo = 1.0;
        hi = 1000.0;
    } else if (axis == "uniform_time" || axis == "timestamped") {
        lo = 0.0;
        hi = 2.0;
    } else if (axis == "order") {
        lo = 1.0;
        hi = 20.0;
    } else if (axis == "rpm") {
        lo = 500.0;
        hi = 3000.0;
    } else if (axis == "angle") {
        lo = 0.0;
        hi = 360.0;
    }
    for (std::size_t i = 0; i < n; ++i) {
        (*v)[i] = lo + (hi - lo) * static_cast<double>(i) / static_cast<double>(n - 1);
    }
}

void fill_values(const std::string &label, std::vector<double> *v, std::size_t n)
{
    v->resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(n - 1);
        if (label.find("相位") != std::string::npos || label.find("phase") != std::string::npos) {
            double ph = -std::fmod(t * 720.0, 360.0);
            if (ph < -180.0) {
                ph += 360.0;
            }
            (*v)[i] = ph;
        } else if (label.find("幅值") != std::string::npos || label.find("mag") != std::string::npos
                   || label.find("dB") != std::string::npos) {
            (*v)[i] = -20.0 * t + 30.0 / (1.0 + ((t - 0.3) * 20.0) * ((t - 0.3) * 20.0));
        } else {
            (*v)[i] = std::sin(t * 12.566) * (1.0 - 0.5 * t);
        }
    }
}

std::shared_ptr<application::AnalysisResult> make_synthetic_result(const ui::PlotBinding &binding)
{
    auto r = std::make_shared<application::AnalysisResult>();
    r->result_id = 1;
    r->task_id = 1;
    r->op_id = binding.op_id;
    r->op_version = "1.0.0";
    r->engine_id = "probe.synthetic";
    r->engine_version = "0.1.0";
    r->input_fingerprint = "probe:synthetic";
    r->quality = domain::QualityLevel::kExact;
    r->terminal_state = application::TaskState::kSucceeded;

    std::size_t max_index = 0;
    for (const ui::BindingClaim &c : binding.claims) {
        max_index = std::max(max_index, c.output_index);
    }
    r->outputs.resize(max_index + 1);
    const std::size_t n = 512;
    for (const ui::BindingClaim &c : binding.claims) {
        application::OutputDesc &o = r->outputs[c.output_index];
        o.output_id = c.output;
        o.unit = c.unit;
        if (c.role == "x" || c.role == "x_axis_values") {
            fill_series(c.axis, &o.data, n);
        } else if (c.role == "y" || c.role == "y_axis_values") {
            fill_values(c.label, &o.data, n);
        }
        o.dims = { static_cast<std::uint64_t>(o.data.size()) };
    }
    return r;
}

} // namespace

int main(int argc, char **argv)
{
    QApplication app(argc, argv);

    // ---- 图像回归比较模式：`plot_probe --compare <baseline> <current>`
    //
    // 放在探针里而不是门禁脚本里：Python 没有内置 PNG 解码，引 Pillow 会给
    // CI 加一个依赖；而探针本来就链着 Qt，`QImage` 读两张图算 L1 是几行的事。
    if (argc >= 4 && QString::fromLocal8Bit(argv[1]) == QStringLiteral("--compare")) {
        QImage a;
        QImage b;
        if (!a.load(QString::fromLocal8Bit(argv[2]))) {
            std::printf("COMPARE_FAIL: 读不到基线 %s\n", argv[2]);
            return 2;
        }
        if (!b.load(QString::fromLocal8Bit(argv[3]))) {
            std::printf("COMPARE_FAIL: 读不到当前 %s\n", argv[3]);
            return 2;
        }
        if (a.size() != b.size()) {
            std::printf("COMPARE_DIFF: 尺寸不同 %dx%d vs %dx%d\n", a.width(), a.height(), b.width(),
                        b.height());
            return 1;
        }
        a = a.convertToFormat(QImage::Format_RGB32);
        b = b.convertToFormat(QImage::Format_RGB32);
        double sum = 0.0;
        std::size_t n = 0;
        std::size_t bad = 0;
        for (int y = 0; y < a.height(); ++y) {
            for (int x = 0; x < a.width(); ++x) {
                const QRgb pa = a.pixel(x, y);
                const QRgb pb = b.pixel(x, y);
                const int d = std::abs(qRed(pa) - qRed(pb)) + std::abs(qGreen(pa) - qGreen(pb))
                        + std::abs(qBlue(pa) - qBlue(pb));
                sum += d / 3.0;
                if (d > 24) {
                    ++bad;
                }
                ++n;
            }
        }
        const double l1 = (n == 0) ? 0.0 : sum / static_cast<double>(n);
        const double pct =
                (n == 0) ? 0.0 : 100.0 * static_cast<double>(bad) / static_cast<double>(n);
        std::printf("COMPARE_L1=%.4f PIXELS_OVER_8=%.4f%%\n", l1, pct);
        // 阈值 2.0 灰阶：同机同构建下渲染是确定性的，超过它说明内容真的变了。
        if (l1 > 2.0 || pct > 1.0) {
            std::printf("COMPARE_DIFF\n");
            return 1;
        }
        std::printf("COMPARE_OK\n");
        return 0;
    }

    // ---- 参照数据模式：`plot_probe --qbin <data_m2c 目录> <page> <bindings> <catalog> <outdir>`
    //
    // 用**旧算法（m2c）的真实输出**出图：`out/data_m2c/bode.*.qbin` 是
    // `m2c_dump` 在 `fs=12000, N=12000` 下跑出来的，与旧系统那张伯德图同参数。
    // 出图后由人把它和旧系统的伯德图截图对照（参照图在调研归档里，
    // 对照记录见 `docs/status/P6-real-data-and-compare.md`）。
    if (argc >= 7 && QString::fromLocal8Bit(argv[1]) == QStringLiteral("--qbin")) {
        const QString data_dir = QString::fromLocal8Bit(argv[2]);
        const QString page = QString::fromLocal8Bit(argv[3]);
        const QString bindings_path = QString::fromLocal8Bit(argv[4]);
        const QString catalog_path = QString::fromLocal8Bit(argv[5]);
        const QString outdir = QString::fromLocal8Bit(argv[6]);

        // page → 算子 + 名字映射（manifest 的 name → 目录的 output name）
        struct PageMap
        {
            const char *page;
            const char *op_id;
            const char *src; // manifest 名
            const char *dst; // 目录名
        };
        static const PageMap kMap[] = {
            { "bode", "spectrum.bode", "freq", "freq" },
            { "bode", "spectrum.bode", "mag", "mag_db" },
            { "bode", "spectrum.bode", "phase", "phase_deg" },
            { "envelope", "spectrum.envelope", "freq", "freq" },
            { "envelope", "spectrum.envelope", "mag", "mag" },
            // 热力图（ADR-0035）：z 是矩阵，t/f 是轴值数组；rows/cols 由 z 的维度补
            { "waterfall", "timefreq.waterfall", "z", "amp" },
            { "waterfall", "timefreq.waterfall", "t", "t" },
            { "waterfall", "timefreq.waterfall", "f", "f" },
            // 极坐标：phases 是角度（deg），f_r 是半径
            { "polar", "plot.polar", "theta", "phases" },
            { "polar", "plot.polar", "rho", "f_r" },
            // 轴心轨迹：两条坐标
            { "orbit", "plot.orbit", "x", "xo" },
            { "orbit", "plot.orbit", "y", "yo" },
            // 阶次谱（定转速）
            { "order", "spectrum.order.fixed", "order", "orders" },
            { "order", "spectrum.order.fixed", "amp", "amp" },
            // 阶次-转速 / 频率-转速 / 频率-时间（热力图，z → matrix.values）
            { "ordervel", "timefreq.order_rpm", "rpm", "rpm_x" },
            { "ordervel", "timefreq.order_rpm", "order", "orders_y" },
            { "ordervel", "timefreq.order_rpm", "z", "mag" },
            { "frevel", "timefreq.freq_rpm", "rpm", "rpm_x" },
            { "frevel", "timefreq.freq_rpm", "freq", "freq_y" },
            { "frevel", "timefreq.freq_rpm", "z", "mag" },
            { "fretime", "timefreq.freq_time", "time", "t" },
            { "fretime", "timefreq.freq_time", "freq", "f" },
            { "fretime", "timefreq.freq_time", "z", "s" },
            // 阶次追踪（8 路）
            { "ordertrack", "order.track", "t_vib", "t_vib" },
            { "ordertrack", "order.track", "x", "x" },
            { "ordertrack", "order.track", "t_theta", "t_theta" },
            { "ordertrack", "order.track", "x_theta", "x_theta" },
            { "ordertrack", "order.track", "rpm_new", "rpm_new" },
            { "ordertrack", "order.track", "rpm_track", "rpm_track" },
            { "ordertrack", "order.track", "amp_track", "amp_track" },
            { "ordertrack", "order.track", "angle", "angle_y" },
            // 形态学
            { "morph", "filter.morphology", "t", "t" },
            { "morph", "filter.morphology", "y", "denoised" },
            { "morph", "filter.morphology", "freq", "x_fs" },
            { "morph", "filter.morphology", "spec", "x_fr" },
            // LTTB 对照
            { "lttb", "display.lttb", "t", "t" },
            { "lttb", "display.lttb", "y", "d" },
            { "lttb", "display.lttb", "t_s", "t_sampled" },
            { "lttb", "display.lttb", "y_s", "sampled" },
            // 分解（imf / spec 都是多行矩阵，靠 claim 的 expand:"rows" 展开成多个面板）
            { "emd", "decomp.emd.all", "t", "t" },
            { "emd", "decomp.emd.all", "imf", "imf" },
            { "emd", "decomp.emd.all", "freq", "freq" },
            { "emd", "decomp.emd.all", "spec", "mag" },
            { "eemd", "decomp.eemd.all", "t", "t" },
            { "eemd", "decomp.eemd.all", "imf", "imf" },
            { "eemd", "decomp.eemd.all", "freq", "freq" },
            { "eemd", "decomp.eemd.all", "spec", "mag" },
            { "vmd", "decomp.vmd.all", "t", "t" },
            { "vmd", "decomp.vmd.all", "imf", "imf" },
            { "vmd", "decomp.vmd.all", "freq", "freq" },
            { "vmd", "decomp.vmd.all", "spec", "mag" },
            // 变转速三页（jcp_v / jczsp_v / plzsp_v，由扩展后的 m2c_dump 产出）
            { "order_v", "spectrum.order.variable", "freq", "freq" },
            { "order_v", "spectrum.order.variable", "amp", "amp" },
            { "ordervel_v", "timefreq.order_rpm.variable", "rpm", "x" },
            { "ordervel_v", "timefreq.order_rpm.variable", "order", "y" },
            { "ordervel_v", "timefreq.order_rpm.variable", "z", "z" },
            { "frevel_v", "timefreq.freq_rpm.variable", "rpm", "x" },
            { "frevel_v", "timefreq.freq_rpm.variable", "freq", "y" },
            { "frevel_v", "timefreq.freq_rpm.variable", "z", "z" },
            // 选第 N 个 IMF 三页
            { "emd_selected", "decomp.emd.selected", "t", "t" },
            { "emd_selected", "decomp.emd.selected", "imf", "imf" },
            { "emd_selected", "decomp.emd.selected", "x_fs", "x_fs" },
            { "emd_selected", "decomp.emd.selected", "x_fr", "x_fr" },
            { "eemd_selected", "decomp.eemd.selected", "t", "t" },
            { "eemd_selected", "decomp.eemd.selected", "imf", "imf" },
            { "eemd_selected", "decomp.eemd.selected", "x_fs", "x_fs" },
            { "eemd_selected", "decomp.eemd.selected", "x_fr", "x_fr" },
            { "vmd_selected", "decomp.vmd.selected", "t", "t" },
            { "vmd_selected", "decomp.vmd.selected", "imf", "imf" },
            { "vmd_selected", "decomp.vmd.selected", "x_fs", "x_fs" },
            { "vmd_selected", "decomp.vmd.selected", "x_fr", "x_fr" },
            // 特征分析：35 条趋势曲线（matrix 每行一条），x 是 trend_t
            { "feature", "feature.analysis", "trend_t", "time_trends" },
            { "feature", "feature.analysis", "matrix", "feature_trends" },
        };

        const QByteArray bindings_text = read_all(bindings_path);
        const QByteArray catalog_text = read_all(catalog_path);
        ui::PlotBindingTable table;
        std::string why;
        if (!dva::app::load_bindings(std::string(bindings_text.constData(),
                                                 static_cast<std::size_t>(bindings_text.size())),
                                     std::string(catalog_text.constData(),
                                                 static_cast<std::size_t>(catalog_text.size())),
                                     &table, &why)) {
            std::printf("[qbin][FAIL] 绑定表：%s\n", why.c_str());
            return 1;
        }

        const std::string page_id = page.toStdString();
        const ui::PlotBinding *b = nullptr;
        for (const PageMap &m : kMap) {
            if (page_id == m.page) {
                b = table.find(m.op_id);
                break;
            }
        }
        if (b == nullptr) {
            std::printf("[qbin][FAIL] 没有 page=%s 的映射\n", page_id.c_str());
            return 1;
        }

        // 组装一个 AnalysisResult：数据来自 qbin，元数据如实标明来源。
        auto result = std::make_shared<application::AnalysisResult>();
        result->result_id = 1;
        result->task_id = 1;
        result->op_id = b->op_id;
        result->op_version = "m2c-reference";
        result->engine_id = "m2c.reference"; // **不是**本仓引擎的实时调用
        result->engine_version = "dump-2026-10-21";
        result->input_fingerprint = "m2c:inputs/*.mbin";
        result->quality = domain::QualityLevel::kExact;

        std::size_t max_index = 0;
        for (const ui::BindingClaim &c : b->claims) {
            max_index = std::max(max_index, c.output_index);
        }
        // **矩阵的 values/rows/cols 不是 claim**，下标可能比所有 claim 都大。
        // 只按 claims 算容量 → 越界写 → 段错误（ordervel 就这么崩的）。
        for (const char *name :
             { b->matrix.values.c_str(), b->matrix.rows.c_str(), b->matrix.cols.c_str() }) {
            const auto it = b->output_index.find(name);
            if (it != b->output_index.end()) {
                max_index = std::max(max_index, it->second);
            }
        }
        result->outputs.resize(max_index + 1);

        std::size_t filled = 0;
        for (const PageMap &m : kMap) {
            if (page_id != m.page) {
                continue;
            }
            const std::string src =
                    std::string(data_dir.toStdString()) + "/" + page_id + "." + m.src + ".qbin";
            // **用 QFile 读**：路径含中文时 `fopen` 在 Windows 上打不开。
            const QByteArray raw = read_all(QString::fromStdString(src));
            std::string err;
            const probe::QbinArray arr =
                    probe::parse_qbin(raw.constData(), static_cast<std::size_t>(raw.size()), &err);
            if (!arr.ok()) {
                std::printf("[qbin][FAIL] %s（%s）\n", err.c_str(), src.c_str());
                return 1;
            }
            const bool is_matrix_values = b->matrix.present && b->matrix.values == m.dst;
            // matrix.values 不是 claim，所以两条路径分开取下标
            const ui::BindingClaim *claim = table.claim_for(*b, m.dst);
            const auto it_idx = b->output_index.find(m.dst);
            const std::size_t oi = (claim != nullptr)
                    ? claim->output_index
                    : ((it_idx == b->output_index.end()) ? static_cast<std::size_t>(-1)
                                                         : it_idx->second);
            if (oi == static_cast<std::size_t>(-1)) {
                continue;
            }
            application::OutputDesc &o = result->outputs[oi];
            o.output_id = m.dst;
            o.unit = (claim != nullptr) ? claim->unit : std::string();

            if (is_matrix_values) {
                o.data = arr.data;
                o.dims = { arr.rows, arr.cols };
                // rows/cols 是目录里的独立输出（amp_rows/amp_cols），qbin 没有它们，
                // 由 z 的维度补出来——这是**参照数据的重构**，不是猜。
                // rows/cols 同样不是 claim，要走 output_index 表
                const auto set_scalar = [&](const std::string &name, double v) {
                    const auto it = b->output_index.find(name);
                    if (it == b->output_index.end()) {
                        return;
                    }
                    application::OutputDesc &so = result->outputs[it->second];
                    so.output_id = name;
                    so.data = { v };
                    so.dims = { 1 };
                };
                set_scalar(b->matrix.rows, static_cast<double>(arr.rows));
                set_scalar(b->matrix.cols, static_cast<double>(arr.cols));
                ++filled;
                std::printf("[qbin] %-24s -> %-10s %ux%u 矩阵\n", (page_id + "." + m.src).c_str(),
                            m.dst, arr.rows, arr.cols);
                continue;
            }
            // **expand:"rows" 的 claim 接受二维**：imf/spec 是 9×12000 这类矩阵，
            // 每行一条序列（Builder 按 dims 展开）。第一版把它当曲线跳过，
            // 于是 Builder 看到 dims 为空 → 报"expand:rows 但该输出不是二维"。
            if (claim != nullptr && claim->expand == "rows") {
                o.data = arr.data;
                o.dims = { arr.rows, arr.cols };
                ++filled;
                std::printf("[qbin] %-24s -> %-10s %ux%u（按行展开）\n",
                            (page_id + "." + m.src).c_str(), m.dst, arr.rows, arr.cols);
                continue;
            }
            // 曲线：只接一维
            if (arr.rows != 1 && arr.cols != 1) {
                std::printf("[qbin][SKIP] %s 是 %ux%u 矩阵，不是曲线\n", src.c_str(), arr.rows,
                            arr.cols);
                continue;
            }
            o.data = arr.data;
            o.dims = { static_cast<std::uint64_t>(o.data.size()) };
            ++filled;
            std::printf("[qbin] %-24s -> %-10s %zu 点\n", (page_id + "." + m.src).c_str(), m.dst,
                        o.data.size());
        }
        if (filled == 0) {
            std::printf("[qbin][FAIL] 一个输出都没填上\n");
            return 1;
        }

        const ui::BuildResult built = ui::build_plot_spec(result, *b);
        for (const domain::PlotDiagnostic &d : built.diagnostics) {
            std::printf("[qbin][diag] %s %s %s\n", d.code.c_str(),
                        d.level == domain::DiagLevel::kError ? "error" : "warn", d.detail.c_str());
        }
        if (!built.ok) {
            std::printf("[qbin][FAIL] PlotSpec 不合法\n");
            return 1;
        }

        ui::PlotRendererRegistry registry;
        for (auto &r : ui::make_builtin_renderers()) {
            registry.add(std::move(r));
        }
        ui::IPlotRenderer *renderer = registry.find(b->form);
        if (renderer == nullptr) {
            std::printf("[qbin][FAIL] 没有对应渲染器\n");
            return 1;
        }

        const int panels = std::max<int>(1, static_cast<int>(built.spec.header.panels.size()));
        // **按布局列数算高度**：2 列时行数是 ceil(panels/2)，不是 panels。
        // 不这样算，24 面板的图会是 8160px 高的长条（P0 是 2 列网格）。
        const int cols = std::max<int>(1, static_cast<int>(built.spec.header.layout.cols));
        const int rows = (panels + cols - 1) / cols;
        QImage img(1280, 340 * rows, QImage::Format_ARGB32_Premultiplied);
        img.fill(Qt::white);
        QString err;
        if (!renderer->render_offscreen(built.spec, ui::PlotTheme::light(), &img, &err)) {
            std::printf("[qbin][FAIL] 渲染：%s\n", qPrintable(err));
            return 1;
        }
        // **spec sidecar**：把 L2（结构）/ L3（文字）/ L4（语义摘要）三层落成文件，
        // 供 `visual` 门禁在像素之外再比三层。像素相同但标题变了 = L1 绿而 L3 红。
        {
            const domain::PlotSpecHeader &h = built.spec.header;
            QJsonObject sc;
            sc.insert(QStringLiteral("digest"), QString::fromStdString(ui::spec_digest(h)));
            sc.insert(QStringLiteral("form"), static_cast<int>(h.form));
            sc.insert(QStringLiteral("kind"), static_cast<int>(h.kind));
            sc.insert(QStringLiteral("panels"), static_cast<int>(h.panels.size()));
            sc.insert(QStringLiteral("series"), static_cast<int>(h.series.size()));
            sc.insert(QStringLiteral("title"), QString::fromStdString(h.title));
            QJsonArray labels;
            for (const auto &sp : h.series) {
                labels.append(QString::fromStdString(sp.label));
            }
            sc.insert(QStringLiteral("labels"), labels);
            QJsonArray axes;
            for (const auto &p : h.panels) {
                axes.append(QString::fromStdString(p.x_pres.label + "|" + p.x_pres.unit));
            }
            sc.insert(QStringLiteral("x_axes"), axes);
            // ---- C1 新增：可画点数 + 面板墨迹（只写，门禁暂不比）----
            //
            // **为什么只写不比**：K1/K2（`series_points`/`panel_ink`）的判据要等 C2
            // 把 morph/lttb/emd/eemd/vmd 的横轴归位之后才打开——那 6 个窗口全绿了，
            // "有像素"才证明"有曲线是对的"。C1 先落字段，让基线 sidecar 带上它们，
            // C2 在 p6_gates 里启用比较。
            QJsonArray series_points;
            for (const auto &sd : built.spec.payload.series) {
                series_points.append(sd.x != nullptr ? static_cast<int>(sd.count) : 0);
            }
            sc.insert(QStringLiteral("series_points"), series_points);
            // `panel_series[k]` = 第 k 个面板挂了几条系列。K2 的墨迹判据只对
            // **有系列的面板**生效：expand 型 claim 留下的空占位面板（feature /
            // emd 顶部那 1-2 个）本来就没有曲线，不该被"每个面板都要有墨迹"判红。
            QJsonArray panel_series;
            for (const auto &pl : h.panels) {
                panel_series.append(static_cast<int>(pl.series_index.size()));
            }
            sc.insert(QStringLiteral("panel_series"), panel_series);
            // panel_ink：第 k 个布局单元里"与任一系列色距离 < 24 的像素"占比。
            // 用系列色而不是"非白像素"：主题开了网格，空画布也有网格墨迹，
            // 按非白算会假绿。
            {
                const QImage img2 = img;
                const int n_panels = std::max<int>(1, panels);
                const int cols2 = std::max<int>(1, cols);
                const int rows2 = std::max<int>(1, rows);
                const int cw = std::max(1, img2.width() / cols2);
                const int ch = std::max(1, img2.height() / rows2);
                QVector<QRgb> palette;
                for (std::size_t i = 0; i < built.spec.header.series.size(); ++i) {
                    const QColor c = ui::PlotTheme::light().series_color(static_cast<std::uint8_t>(
                            built.spec.header.series[i].style.color_slot));
                    palette.append(c.rgba());
                }
                QJsonArray panel_ink;
                for (int p = 0; p < n_panels; ++p) {
                    const int cx = (p % cols2) * cw;
                    const int cy = (p / cols2) * ch;
                    const int x1 = std::min(img2.width(), cx + cw);
                    const int y1 = std::min(img2.height(), cy + ch);
                    std::size_t ink = 0;
                    std::size_t total = 0;
                    for (int yy = cy; yy < y1; ++yy) {
                        for (int xx = cx; xx < x1; ++xx) {
                            ++total;
                            const QRgb px = img2.pixel(xx, yy);
                            for (const QRgb ref : palette) {
                                if (std::abs(qRed(px) - qRed(ref)) < 24
                                    && std::abs(qGreen(px) - qGreen(ref)) < 24
                                    && std::abs(qBlue(px) - qBlue(ref)) < 24) {
                                    ++ink;
                                    break;
                                }
                            }
                        }
                    }
                    panel_ink.append(total > 0
                                             ? static_cast<double>(ink) / static_cast<double>(total)
                                             : 0.0);
                }
                sc.insert(QStringLiteral("panel_ink"), panel_ink);
            }
            QFile sf(outdir + QStringLiteral("/ref_%1.spec.json").arg(page));
            if (sf.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                sf.write(QJsonDocument(sc).toJson(QJsonDocument::Indented));
            }
        }

        const QString png = outdir + QStringLiteral("/ref_%1.png").arg(page);
        if (!img.save(png, "PNG")) {
            std::printf("[qbin][FAIL] 保存失败\n");
            return 1;
        }
        // 调试：把每路系列的首末点打出来，确认 x 没被截断
        for (std::size_t i = 0; i < built.spec.payload.series.size(); ++i) {
            const domain::SeriesData &sd = built.spec.payload.series[i];
            const double x0 = (sd.x != nullptr) ? sd.x[0] : -1.0;
            const double x1 = (sd.x != nullptr && sd.count > 1) ? sd.x[sd.count - 1] : -1.0;
            std::printf("[qbin] series[%zu] n=%zu x=[%.3f..%.3f] y0=%.3f\n", i, sd.count, x0, x1,
                        sd.count > 0 ? sd.y[0] : 0.0);
        }
        std::printf("[qbin] png=%s %dx%d panels=%d sha256=%s\n", qPrintable(png), img.width(),
                    img.height(), panels, qPrintable(sha256_of_file(png)));
        return 0;
    }

    // ---- 真实结果模式：`plot_probe --dvres <结果目录> <result_id> <bindings> <catalog> <outdir>`
    //
    // 数据来自 `DvresResultStore`（P5 的落盘格式，`1.dvres` 是 E2E 用真实
    // `my_data_zhongjian.dxd` 跑出来的）。这是 S2 的"真实数据"入口：
    // 不再用合成数据，而是 P5 栈真实产出的 AnalysisResult。
    if (argc >= 7 && QString::fromLocal8Bit(argv[1]) == QStringLiteral("--dvres")) {
        const QString store_dir = QString::fromLocal8Bit(argv[2]);
        const QString id_text = QString::fromLocal8Bit(argv[3]);
        const QString bindings_path = QString::fromLocal8Bit(argv[4]);
        const QString catalog_path = QString::fromLocal8Bit(argv[5]);
        const QString outdir = QString::fromLocal8Bit(argv[6]);

        dva::app::DvresResultStore store(store_dir.toStdString());
        const auto result =
                store.acquire(static_cast<application::ResultId>(id_text.toULongLong()));
        if (result == nullptr) {
            std::printf("[dvres][FAIL] 读不到结果 %s（目录 %s）\n", qPrintable(id_text),
                        qPrintable(store_dir));
            return 1;
        }
        std::printf("[dvres] op=%s outputs=%zu quality=%s fingerprint=%s\n", result->op_id.c_str(),
                    result->outputs.size(), domain::to_string(result->quality),
                    result->input_fingerprint.c_str());

        const QByteArray bindings_text = read_all(bindings_path);
        const QByteArray catalog_text = read_all(catalog_path);
        ui::PlotBindingTable table;
        std::string why;
        if (!dva::app::load_bindings(std::string(bindings_text.constData(),
                                                 static_cast<std::size_t>(bindings_text.size())),
                                     std::string(catalog_text.constData(),
                                                 static_cast<std::size_t>(catalog_text.size())),
                                     &table, &why)) {
            std::printf("[dvres][FAIL] 绑定表：%s\n", why.c_str());
            return 1;
        }
        const ui::PlotBinding *b = table.find(result->op_id);
        if (b == nullptr) {
            std::printf("[dvres][FAIL] 绑定表里没有算子 %s\n", result->op_id.c_str());
            return 1;
        }

        const ui::BuildResult built = ui::build_plot_spec(result, *b);
        for (const domain::PlotDiagnostic &d : built.diagnostics) {
            std::printf("[dvres][diag] %s %s %s\n", d.code.c_str(),
                        d.level == domain::DiagLevel::kError ? "error" : "warn", d.detail.c_str());
        }
        if (!built.ok) {
            std::printf("[dvres][FAIL] PlotSpec 不合法\n");
            return 1;
        }

        ui::PlotRendererRegistry registry;
        for (auto &r : ui::make_builtin_renderers()) {
            registry.add(std::move(r));
        }
        ui::IPlotRenderer *renderer = registry.find(b->form);
        if (renderer == nullptr) {
            std::printf("[dvres][FAIL] 没有 %d 形态的渲染器\n", static_cast<int>(b->form));
            return 1;
        }

        const int panels = std::max<int>(1, static_cast<int>(built.spec.header.panels.size()));
        QImage img(1280, 320 * panels, QImage::Format_ARGB32_Premultiplied);
        img.fill(Qt::white);
        QString err;
        if (!renderer->render_offscreen(built.spec, ui::PlotTheme::light(), &img, &err)) {
            std::printf("[dvres][FAIL] 渲染：%s\n", qPrintable(err));
            return 1;
        }
        const QString png =
                outdir + QStringLiteral("/real_%1.png").arg(QString::fromStdString(result->op_id));
        if (!img.save(png, "PNG")) {
            std::printf("[dvres][FAIL] 保存失败：%s\n", qPrintable(png));
            return 1;
        }
        const qint64 bytes = QFileInfo(png).size();
        std::printf("[dvres] png=%s %dx%d bytes=%lld sha256=%s panels=%d\n", qPrintable(png),
                    img.width(), img.height(), static_cast<long long>(bytes),
                    qPrintable(sha256_of_file(png)), panels);

        // 顺便把曲线数据落盘，供"与旧系统同数据比对"使用（不依赖看图）。
        const QString csv =
                outdir + QStringLiteral("/real_%1.csv").arg(QString::fromStdString(result->op_id));
        QFile f(csv);
        if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            f.write("series,x,y\n");
            for (std::size_t i = 0; i < built.spec.payload.series.size(); ++i) {
                const domain::SeriesData &sd = built.spec.payload.series[i];
                for (std::size_t k = 0; k < sd.count; ++k) {
                    const double xv = (sd.x != nullptr) ? sd.x[k] : static_cast<double>(k);
                    f.write(QStringLiteral("%1,%2,%3\n")
                                    .arg(i)
                                    .arg(xv, 0, 'g', 17)
                                    .arg(sd.y[k], 0, 'g', 17)
                                    .toUtf8());
                }
            }
        }
        std::printf("[dvres] csv=%s\n", qPrintable(csv));
        return 0;
    }

    // ---- 真引擎 E2E：`plot_probe --engine <inputs 目录> <page> [catalog]`
    //
    // 加载本仓引擎插件（走 ABI）跑同一份输入，与 m2c 参照数组逐点比。
    // 这是 `--qbin` 之外的另一半：`--qbin` 证"渲染"，`--engine` 证"计算"。
    if (argc >= 4 && QString::fromLocal8Bit(argv[1]) == QStringLiteral("--engine")) {
        return probe::run_engine_e2e(QString::fromLocal8Bit(argv[2]).toStdString(),
                                     QString::fromLocal8Bit(argv[3]).toStdString(),
                                     argc > 4 ? QString::fromLocal8Bit(argv[4]).toStdString()
                                              : std::string("ops/catalog.json"));
    }

    // ---- 性能五段：`plot_probe --perf <bindings> <catalog> <outdir>`
    //
    // 设计 §13 的五段：①冷启动 ②首屏 ③重采样 ④20 通道外推 ⑤导出。
    // ①在进程内测不了（要外部计时），这里测 ②–⑤，① 由门禁的进程总耗时近似。
    if (argc >= 5 && QString::fromLocal8Bit(argv[1]) == QStringLiteral("--perf")) {
        const QString bindings_path = QString::fromLocal8Bit(argv[2]);
        const QString catalog_path = QString::fromLocal8Bit(argv[3]);
        const QString outdir = QString::fromLocal8Bit(argv[4]);

        ui::PlotBindingTable table;
        std::string why;
        const QByteArray bt = read_all(bindings_path);
        const QByteArray ct = read_all(catalog_path);
        if (!dva::app::load_bindings(
                    std::string(bt.constData(), static_cast<std::size_t>(bt.size())),
                    std::string(ct.constData(), static_cast<std::size_t>(ct.size())), &table,
                    &why)) {
            std::printf("[perf][FAIL] 绑定表：%s\n", why.c_str());
            return 1;
        }
        const ui::PlotBinding *b = table.find("spectrum.bode");
        if (b == nullptr) {
            std::printf("[perf][FAIL] 找不到 spectrum.bode\n");
            return 1;
        }

        // 造 60 万点（模拟一屏要画的量级）
        const std::size_t n = 600000;
        auto result = std::make_shared<application::AnalysisResult>();
        result->result_id = 1;
        result->task_id = 1;
        result->op_id = b->op_id;
        result->quality = domain::QualityLevel::kExact;
        result->outputs.resize(4);
        result->outputs[0].data.resize(n);
        result->outputs[1].data.resize(n);
        result->outputs[2].data.resize(n);
        for (std::size_t i = 0; i < n; ++i) {
            result->outputs[0].data[i] = 1.0 + 1000.0 * static_cast<double>(i) / (n - 1);
            result->outputs[1].data[i] = -20.0 * std::log10(result->outputs[0].data[i]);
            result->outputs[2].data[i] = std::fmod(-static_cast<double>(i) * 0.1, 360.0);
        }

        QJsonObject perf;
        QElapsedTimer t;
        double warm_ms = 0.0;
        double host_first_ms = 0.0;

        // ② 首屏：Builder + 装配 + 首次渲染
        t.start();
        const ui::BuildResult built = ui::build_plot_spec(result, *b);
        const double build_ms = t.nsecsElapsed() / 1.0e6;
        ui::PlotRendererRegistry reg;
        for (auto &r : ui::make_builtin_renderers()) {
            reg.add(std::move(r));
        }
        ui::IPlotRenderer *r = reg.find(b->form);
        QImage img(1280, 720, QImage::Format_ARGB32_Premultiplied);
        img.fill(Qt::white);
        QString err;
        // **首屏 = 装配 + 显示一帧**，不是"离屏导出到图片"。
        // 之前把 `render_offscreen`（QwtPlotRenderer 画进 QImage）当首屏，
        // 265 ms 全记在"首屏"账上——那是**导出成本**，屏幕上根本不走这条路。
        // 实测：set_spec 8.2 ms，render_offscreen 265 ms，差 30 倍。
        t.restart();
        std::unique_ptr<ui::IPlotHost> perf_host =
                (r != nullptr) ? r->create_host(nullptr) : nullptr;
        const bool ok = perf_host != nullptr
                && perf_host->set_spec(built.spec, 1).status == ui::UpdateStatus::kApplied;
        const double first_ms = t.nsecsElapsed() / 1.0e6;
        if (ok) {
            // 导出单独量（这才是 265 ms 那条路）
            t.restart();
            r->render_offscreen(built.spec, ui::PlotTheme::light(), &img, &err);
            perf.insert(QStringLiteral("offscreen_render_ms"), t.nsecsElapsed() / 1.0e6);
        }
        if (!ok) {
            std::printf("[perf][FAIL] 首屏渲染失败\n");
            return 1;
        }
        perf.insert(QStringLiteral("build_ms"), build_ms);
        perf.insert(QStringLiteral("first_paint_ms"), first_ms);

        // **关键分项**：同一个 host 上第二次 set_spec 多快？
        // 如果远小于首帧，说明 240ms 的大头是"建控件"，不是"画"——
        // 那么优化方向是**复用 host**，异步救不了（set_spec 必须在 GUI 线程）。
        {
            auto host = r->create_host(nullptr);
            t.restart();
            const ui::PlotUpdateResult r1 = host->set_spec(built.spec, 1);
            const double h1 = t.nsecsElapsed() / 1.0e6;
            t.restart();
            const ui::PlotUpdateResult r2 = host->set_spec(built.spec, 2);
            const double h2 = t.nsecsElapsed() / 1.0e6;
            perf.insert(QStringLiteral("host_first_set_spec_ms"), h1);
            perf.insert(QStringLiteral("host_second_set_spec_ms"), h2);
            warm_ms = h2;
            host_first_ms = h1;
            std::printf("[perf] host 首建+首帧 %.1f ms，复用后第二次 set_spec %.1f ms（%s/%s）\n",
                        h1, h2, r1.status == ui::UpdateStatus::kApplied ? "ok" : "fail",
                        r2.status == ui::UpdateStatus::kApplied ? "ok" : "fail");
        }
        std::printf("[perf] 首屏：Builder %.1f ms；**冷启动首帧 %.1f ms（含进程内首次建 QwtPlot 的"
                    "一次性初始化）**；热帧 %.1f ms\n",
                    build_ms, first_ms, warm_ms);

        // ③ 重采样：100 万点 min-max
        {
            std::vector<double> y(1000000);
            for (std::size_t i = 0; i < y.size(); ++i) {
                y[i] = std::sin(static_cast<double>(i) * 0.0001);
            }
            ui::SampleRequest rq;
            rq.y = y.data();
            rq.count = y.size();
            rq.last = y.size() - 1;
            rq.px_width = 1200;
            rq.mode = domain::DisplayMode::kMinMaxBucket;
            t.restart();
            const ui::DisplaySeries ds = ui::sample(rq, nullptr);
            const double ms = t.nsecsElapsed() / 1.0e6;
            perf.insert(QStringLiteral("resample_1m_ms"), ms);
            std::printf("[perf] 重采样：100 万点 → %zu 点，%.1f ms\n", ds.size(), ms);
        }

        // ⑤ 导出
        {
            const QString png = outdir + QStringLiteral("/perf_export.png");
            t.restart();
            const bool saved = img.save(png, "PNG");
            const double ms = t.nsecsElapsed() / 1.0e6;
            perf.insert(QStringLiteral("export_ms"), ms);
            std::printf("[perf] 导出：1280x720 PNG %s，%.1f ms\n", saved ? "成功" : "失败", ms);
        }

        // ④ 20 通道首屏：**实测**
        //
        // 设计 §13.2 的目标是"20 通道 × 200 kS/s 首屏 ≤ 3 s"。真实 20 通道
        // 200 kS/s 文件本仓没有（设计 R8 已登记这条缺口），但**首屏成本里与
        // 文件无关的那部分完全可以实测**：20 个面板 / 20 个宿主，各画 3000 点
        // 缩略图（就是 §13.3 说的"19 张缩略图 + 当前通道"的规模）。
        //
        // 之前的做法是"冷帧 + 19 × 热帧"外推。外推只能证明算术，证明不了
        // **20 个控件同时存在**时的成本：QGridLayout 10 行、20 套坐标轴、
        // 20 次字体度量。这些恰恰是"20 通道比 1 通道慢多少"的主要变量。
        // 所以这里给两个**实测**数字：
        //   measured_20panel_ms —— 一个宿主装 20 个面板（单页网格布局）
        //   measured_20host_ms  —— 20 个独立宿主（缩略图各自成控件）
        // 外推值保留在 perf.json 里只作对照，门禁按实测值判。
        double measured_20panel_ms = -1.0;
        double measured_20host_ms = -1.0;
        {
            using Buf = std::shared_ptr<std::vector<double>>;
            std::vector<Buf> bufs;
            ui::PlotSpec spec20 = built.spec;
            spec20.header.panels.clear();
            spec20.header.series.clear();
            spec20.payload.series.clear();
            const domain::PanelSpec p_tmpl = built.spec.header.panels.at(0);
            const domain::SeriesSpec s_tmpl = built.spec.header.series.empty()
                    ? domain::SeriesSpec{}
                    : built.spec.header.series.at(0);
            for (int ch = 0; ch < 20; ++ch) {
                auto buf = std::make_shared<std::vector<double>>(3000);
                for (std::size_t i = 0; i < buf->size(); ++i) {
                    (*buf)[i] = std::sin(static_cast<double>(i) * 0.002 + ch * 0.3);
                }
                bufs.push_back(buf);
                domain::SeriesSpec ss = s_tmpl;
                ss.label = "CH " + std::to_string(ch + 1);
                spec20.header.series.push_back(ss);
                domain::PanelSpec ps = p_tmpl;
                ps.title = "CH " + std::to_string(ch + 1);
                ps.series_index = { static_cast<std::size_t>(ch) };
                ps.legend = false; // 20 个图例会把首屏成本算歪
                spec20.header.panels.push_back(ps);
                domain::SeriesData sd;
                sd.y = buf->data();
                sd.count = buf->size();
                sd.keep_alive = buf; // 保活令牌：domain 不认识 vector，只认"活着就有效"
                spec20.payload.series.push_back(sd);
            }
            spec20.header.layout.rows = 10;
            spec20.header.layout.cols = 2;

            // 单宿主 20 面板
            t.restart();
            std::unique_ptr<ui::IPlotHost> host20 = r->create_host(nullptr);
            const ui::PlotUpdateResult r20 = host20->set_spec(spec20, 1);
            measured_20panel_ms = t.nsecsElapsed() / 1.0e6;
            if (r20.status != ui::UpdateStatus::kApplied) {
                std::printf("[perf][FAIL] 20 面板装配被拒（status=%d），先看诊断\n",
                            static_cast<int>(r20.status));
                for (const auto &d : r20.diagnostics) {
                    std::printf("  %s: %s\n", d.code.c_str(), d.detail.c_str());
                }
                return 1;
            }

            // 20 个独立宿主（缩略图模型）
            std::vector<std::unique_ptr<ui::IPlotHost>> hosts;
            t.restart();
            for (int ch = 0; ch < 20; ++ch) {
                ui::PlotSpec one = spec20;
                one.header.panels = { spec20.header.panels[static_cast<std::size_t>(ch)] };
                one.header.series = { spec20.header.series[static_cast<std::size_t>(ch)] };
                one.payload.series = { spec20.payload.series[static_cast<std::size_t>(ch)] };
                one.header.layout.rows = 1;
                one.header.layout.cols = 1;
                one.header.panels[0].series_index = { 0 };
                auto h = r->create_host(nullptr);
                const ui::PlotUpdateResult rr = h->set_spec(one, 1);
                if (rr.status != ui::UpdateStatus::kApplied) {
                    std::printf("[perf][FAIL] 第 %d 个缩略图装配被拒\n", ch + 1);
                    return 1;
                }
                hosts.push_back(std::move(h));
            }
            measured_20host_ms = t.nsecsElapsed() / 1.0e6;

            perf.insert(QStringLiteral("measured_20panel_ms"), measured_20panel_ms);
            perf.insert(QStringLiteral("measured_20host_ms"), measured_20host_ms);
            std::printf("[perf] 20 通道**实测**：单宿主 20 面板 %.0f ms；20 个独立宿主 %.0f ms\n",
                        measured_20panel_ms, measured_20host_ms);

            // **必须把一次性初始化加回去**：上面这两个数字是在"进程内已经建过
            // QwtPlot"之后量的。单独报「20 通道 37 ms」是**谎报**——首屏恰恰是
            // 进程启动后第一次显示，那次初始化跑不掉。这和"拿导出当首帧"是同一
            // 类错误：把成本挪到别的账上，然后宣布达标。
            const double init_ms = first_ms - host_first_ms;
            const double first_screen_20ch = init_ms + measured_20panel_ms;
            perf.insert(QStringLiteral("one_time_init_ms"), init_ms);
            perf.insert(QStringLiteral("first_screen_20ch_ms"), first_screen_20ch);
            std::printf("[perf] 20 通道**首屏**（实测）= 一次性初始化 %.0f + 20 面板 %.0f = %.0f ms"
                        "（预算 3000 ms）\n",
                        init_ms, measured_20panel_ms, first_screen_20ch);
            std::printf("[perf]   —— 仍**不含**磁盘读取（无 20 通道 200 kS/s 夹具，设计 R8）\n");
        }

        // ⑤ 20 通道外推（保留作对照）：冷启动只付一次，其余 19 页按热帧算。
        // 之前用"冷启动 × 20"，把一次性初始化重复算了 20 次——那是错的外推。
        const double extrap = first_ms + 19.0 * (warm_ms > 0.0 ? warm_ms : first_ms);
        perf.insert(QStringLiteral("extrapolated_20ch_ms"), extrap);
        std::printf("[perf] 20 通道外推（对照）：%.0f ms（冷 %.1f + 19×热 %.1f）\n", extrap,
                    first_ms, warm_ms);

        QFile f(outdir + QStringLiteral("/perf.json"));
        if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            f.write(QJsonDocument(perf).toJson());
        }
        std::printf("PERF_OK\n");
        return 0;
    }

    const QString png_path =
            argc > 1 ? QString::fromLocal8Bit(argv[1]) : QStringLiteral("plot_probe.png");
    const QString json_path =
            argc > 2 ? QString::fromLocal8Bit(argv[2]) : QStringLiteral("plot_probe.json");

    QJsonObject report;

    // ---------------------------------------------------------------- ① 离屏出图
    const int w = 960;
    const int h = 540;
    const double dpr = 1.0;

    QwtPlot plot;
    apply_theme(&plot, false);

    std::vector<double> mag_x;
    std::vector<double> mag_y;
    std::vector<double> ph_x;
    std::vector<double> ph_y;
    fill_magnitude(&mag_x, &mag_y, 4000);
    fill_phase(&ph_x, &ph_y, 4000);

    QwtPlotCurve mag_curve;
    mag_curve.setTitle(QStringLiteral("幅值"));
    mag_curve.setPen(QPen(QColor(0x1f, 0x77, 0xb4), 1.0));
    mag_curve.setSamples(mag_x.data(), mag_y.data(), static_cast<int>(mag_x.size()));
    mag_curve.attach(&plot);

    QwtPlotCurve ph_curve;
    ph_curve.setTitle(QStringLiteral("相位"));
    ph_curve.setPen(QPen(QColor(0xd6, 0x27, 0x28), 1.0));
    ph_curve.setSamples(ph_x.data(), ph_y.data(), static_cast<int>(ph_x.size()));
    ph_curve.attach(&plot);

    plot.setAxisTitle(QwtPlot::xBottom, QStringLiteral("频率(Hz)"));
    plot.setAxisTitle(QwtPlot::yLeft, QStringLiteral("幅值(dB)"));
    plot.setAxisScale(QwtPlot::xBottom, 1.0, 1000.0);
    plot.setAxisScale(QwtPlot::yLeft, -100.0, 40.0);

    // 关键：**不 show()**。只 resize + activate + updateAxes。
    // **必须给底部留边距**：`QwtPlotRenderer::render()` 会把 `contentsMargins()`
    // 从布局矩形里减掉（qwt_plot_renderer.cpp:510-511），而默认是 0 —— 于是
    // 底部轴标题被画到图像外，实测裁掉约 10 px。这是 S0 探针抓到的第一条
    // "设计 §11.1 的配方不完整"。
    plot.setContentsMargins(4, 4, 4, 16);
    plot.resize(w, h);
    // 先 replot 一次把布局/字体度量落实（未 show 时它画不出东西，但会走一遍 layout）；
    // 再 activate 定死矩形。少了这一步，轴标题会被画到图像外——
    // 第一次跑出来的 PNG 底部「频率(Hz)」被裁掉一半，就是这么发现的。
    plot.replot();
    plot.plotLayout()->activate(&plot, QRectF(0, 0, w, h));
    plot.updateAxes();

    QImage img(static_cast<int>(w * dpr), static_cast<int>(h * dpr),
               QImage::Format_ARGB32_Premultiplied);
    img.setDevicePixelRatio(dpr);
    img.fill(QColor(0xff, 0xff, 0xff));

    {
        QPainter painter(&img);
        QwtPlotRenderer renderer;
        renderer.setDiscardFlag(QwtPlotRenderer::DiscardBackground, false);
        renderer.render(&plot, &painter, QRectF(0, 0, w, h));
    }

    const bool saved = img.save(png_path, "PNG");

    // 对照路径：`renderDocument()` 自带文档级边距（毫米 + dpi），
    // 用来验证"轴标题被裁"是 render() 的矩形语义问题还是布局问题。
    // 960x540 px @96 dpi ≈ 254x143 mm。
    {
        QString doc_path = png_path;
        doc_path.replace(QStringLiteral(".png"), QStringLiteral("-doc.png"));
        QwtPlotRenderer doc_renderer;
        doc_renderer.setDiscardFlag(QwtPlotRenderer::DiscardBackground, false);
        doc_renderer.renderDocument(&plot, doc_path, QSizeF(254.0, 143.0), 96);
        std::printf("[offscreen][doc] %s bytes=%lld\n", qPrintable(doc_path),
                    static_cast<long long>(QFileInfo(doc_path).size()));
    }
    const qint64 bytes = QFileInfo(png_path).size();
    const std::size_t colors = saved ? count_colors(img, 4) : 0;
    const QString digest = saved ? sha256_of_file(png_path) : QString();

    std::printf("[offscreen] png=%s bytes=%lld colors=%zu sha256=%s\n", qPrintable(png_path),
                static_cast<long long>(bytes), colors, qPrintable(digest));
    // 边缘检测：内容被裁的典型症状是"最外 2 像素就有墨迹"。
    // 这条断言是上面那个 contentsMargins 问题的机器判据——没有它，
    // 轴标题被裁掉一半的 PNG 照样"保存成功、颜色够多"。
    bool edge_ink = false;
    for (int y : { 0, 1, img.height() - 2, img.height() - 1 }) {
        for (int x = 0; x < img.width(); ++x) {
            if (img.pixel(x, y) != img.pixel(0, 0)) {
                edge_ink = true;
                break;
            }
        }
    }
    for (int x : { 0, 1, img.width() - 2, img.width() - 1 }) {
        for (int y = 0; y < img.height(); ++y) {
            if (img.pixel(x, y) != img.pixel(0, 0)) {
                edge_ink = true;
                break;
            }
        }
    }

    check(saved, "① 不 show() 能保存 PNG");
    check(bytes > 2048, "① PNG 不是空壳（> 2 KB）");
    check(colors > 3, "① PNG 有多于 3 种颜色（不是纯色块）");
    check(!edge_ink, "① 图像四边 2px 内没有墨迹（否则说明有内容被裁）");

    report.insert(QStringLiteral("offscreen"),
                  QJsonObject{ { QStringLiteral("path"), png_path },
                               { QStringLiteral("bytes"), static_cast<double>(bytes) },
                               { QStringLiteral("colors"), static_cast<double>(colors) },
                               { QStringLiteral("sha256"), digest },
                               { QStringLiteral("size"), QStringLiteral("%1x%2").arg(w).arg(h) } });

    // ---------------------------------------------------------------- ② 交互类实测
    // zoomer：默认右键 = 退一级（MouseSelect2）。这条不实测就会在 P9 联调时
    // 变成"右键想弹菜单，结果图缩回去了"。
    QwtPlotAxisZoomer zoomer(QwtPlot::xBottom, QwtPlot::yLeft, plot.canvas());
    const QVector<QwtEventPattern::MousePattern> &patterns = zoomer.mousePattern();
    const Qt::MouseButton select2 = patterns.size() > QwtEventPattern::MouseSelect2
            ? patterns[QwtEventPattern::MouseSelect2].button
            : Qt::NoButton;

    QwtPlotMagnifier magnifier(plot.canvas());
    const double wheel_factor = magnifier.wheelFactor();

    QwtPlotPanner panner(plot.canvas());
    Qt::MouseButton panner_button = Qt::NoButton;
    Qt::KeyboardModifiers panner_mods = Qt::NoModifier;
    panner.getMouseButton(panner_button, panner_mods);

    QwtPlotPicker picker(QwtPlot::xBottom, QwtPlot::yLeft, QwtPicker::CrossRubberBand,
                         QwtPicker::AlwaysOff, plot.canvas());
    const int picker_mode = static_cast<int>(picker.rubberBand());
    Q_UNUSED(picker_mode);

    const double cp_small = time_closest_point(7680, 200);
    const double cp_big = time_closest_point(768000, 20);
    const double replot_ms = median_replot_ms(21); // 只作"是否退化"的观测，不作性能证据
    const double render_ms = median_render_ms(&plot, w, h, 21);

    std::printf("[interaction] zoomer.MouseSelect2=%s magnifier.wheelFactor=%.4f "
                "panner.mouseButton=%s picker.rubberBand=CrossRubberBand\n",
                qPrintable(mouse_button_name(select2)), wheel_factor,
                qPrintable(mouse_button_name(panner_button)));
    std::printf("[perf] closestPoint(n=7680)=%.2f us/call closestPoint(n=768000)=%.2f us/call "
                "render(960x540,median)=%.2f ms\n",
                cp_small, cp_big, render_ms);
    if (replot_ms < 0.1) {
        // 这不是"很快"，是"没画"：未 show() 的退化画布。写出来免得下一个人拿它当性能证据。
        std::printf("[perf][WARN] replot(median)=%.3f ms —— 未 show() 的退化画布，"
                    "该数字不可用作性能证据（设计 §11.1）\n",
                    replot_ms);
    }

    check(select2 == Qt::RightButton, "② zoomer 的 MouseSelect2 默认是右键（退一级）");
    check(wheel_factor > 0.0 && wheel_factor < 1.0, "② magnifier 的 wheelFactor 在 (0,1)");
    check(panner_button != Qt::NoButton, "② panner 有默认鼠标键");
    // closestPoint 是 O(n)：点数 ×100 时单次耗时应当明显上升（不是常数）。
    check(cp_big > cp_small * 5.0, "② closestPoint 随点数线性上升（证明 O(n)，不能用于 7.68M 点）");
    // 只断言 render：replot 在未 show() 时是退化路径，断言它等于自欺。
    check(render_ms < 100.0, "② 离屏 render(960x540) 中位数 < 100 ms");

    report.insert(
            QStringLiteral("interaction"),
            QJsonObject{ { QStringLiteral("zoomer_select2"), mouse_button_name(select2) },
                         { QStringLiteral("magnifier_wheel_factor"), wheel_factor },
                         { QStringLiteral("panner_button"), mouse_button_name(panner_button) },
                         { QStringLiteral("closest_point_us_7680"), cp_small },
                         { QStringLiteral("closest_point_us_768000"), cp_big },
                         { QStringLiteral("render_ms_median"), render_ms },
                         { QStringLiteral("replot_ms_median_degenerate"), replot_ms } });

    // ---------------------------------------------------------------- ③ 字体与 DPI
    const QStringList families = QFontDatabase().families();
    const QStringList candidates = { QStringLiteral("Microsoft YaHei"),
                                     QStringLiteral("SimHei"),
                                     QStringLiteral("SimSun"),
                                     QStringLiteral("Noto Sans CJK SC"),
                                     QStringLiteral("WenQuanYi Micro Hei"),
                                     QStringLiteral("Source Han Sans CN") };
    QJsonArray found;
    QString chosen;
    for (const QString &c : candidates) {
        if (families.contains(c, Qt::CaseInsensitive)) {
            found.append(c);
            if (chosen.isEmpty()) {
                chosen = c;
            }
        }
    }

    // 判"能画中文"只能用 inFont：family 存在但缺字形时，宽度仍然是正的，画出来是方块。
    bool has_glyph = false;
    int advance = 0;
    if (!chosen.isEmpty()) {
        QFont f(chosen, 10);
        QFontMetrics fm(f);
        has_glyph = fm.inFont(QChar(0x9891)) && fm.inFont(QChar(0x7387));
        advance = fm.horizontalAdvance(QString::fromUtf8("频率"));
    }

    const QString qpa = QGuiApplication::platformName();
    double logical_dpi = 0.0;
    double physical_dpi = 0.0;
    if (QScreen *screen = QGuiApplication::primaryScreen()) {
        logical_dpi = screen->logicalDotsPerInch();
        physical_dpi = screen->physicalDotsPerInch();
        report.insert(
                QStringLiteral("screen_size_px"),
                QStringLiteral("%1x%2").arg(screen->size().width()).arg(screen->size().height()));
    }

    std::printf("[env] qpa=%s qt=%s dpr=%.2f logical_dpi=%.1f physical_dpi=%.1f\n", qPrintable(qpa),
                qPrintable(QString::fromLatin1(qVersion())), dpr, logical_dpi, physical_dpi);
    std::printf("[font] chosen=%s cjk_glyph=%d advance(频率)=%d candidates_found=%d\n",
                qPrintable(chosen), has_glyph ? 1 : 0, advance, static_cast<int>(found.size()));

    check(!chosen.isEmpty(), "③ 至少有一个候选中文字体族存在");
    check(has_glyph, "③ 选中的字体真的含中文字形（inFont 为真）");
    check(advance > 0, "③ 「频率」两个字的排版宽度 > 0");

    report.insert(QStringLiteral("font"),
                  QJsonObject{ { QStringLiteral("chosen"), chosen },
                               { QStringLiteral("cjk_glyph"), has_glyph },
                               { QStringLiteral("advance_px"), advance },
                               { QStringLiteral("candidates_found"), found } });
    report.insert(QStringLiteral("env"),
                  QJsonObject{ { QStringLiteral("qpa"), qpa },
                               { QStringLiteral("qt"), QString::fromLatin1(qVersion()) },
                               { QStringLiteral("dpr"), dpr },
                               { QStringLiteral("logical_dpi"), logical_dpi },
                               { QStringLiteral("physical_dpi"), physical_dpi } });

    // ---------------------------------------------------------------- ④ 绑定表驱动：装配 + 离屏
    //
    // 这一段是 S2 的核心链路验证：绑定表 → Builder → 注册表 → 渲染器 → PNG。
    // 数据是**合成的**（见 `make_synthetic_result` 的注释），JSON 里标了
    // `data_source:"synthetic"`。
    QJsonArray rendered;
    if (argc > 3) {
        const QString bindings_path = QString::fromLocal8Bit(argv[3]);
        const QString catalog_path = argc > 4 ? QString::fromLocal8Bit(argv[4]) : QString();
        const QString outdir = argc > 5 ? QString::fromLocal8Bit(argv[5]) : QStringLiteral(".");

        const QByteArray bindings_text = read_all(bindings_path);
        const QByteArray catalog_text =
                catalog_path.isEmpty() ? QByteArray() : read_all(catalog_path);

        ui::PlotBindingTable table;
        std::string why;
        const bool loaded = !bindings_text.isEmpty() && !catalog_text.isEmpty()
                && dva::app::load_bindings(
                        std::string(bindings_text.constData(),
                                    static_cast<std::size_t>(bindings_text.size())),
                        std::string(catalog_text.constData(),
                                    static_cast<std::size_t>(catalog_text.size())),
                        &table, &why);
        std::printf("[bindings] ops=%zu err=%s\n", table.bindings.size(), why.c_str());
        check(loaded, "④ 绑定表能解析，且 claim 的输出名能换成目录下标");
        if (!loaded) {
            std::printf("[bindings][FATAL] %s\n", why.c_str());
        } else {
            ui::PlotRendererRegistry registry;
            for (auto &r : ui::make_builtin_renderers()) {
                registry.add(std::move(r));
            }
            const std::vector<domain::RenderForm> missing = registry.missing_forms();
            std::printf("[registry] 已注册 %zu 种，缺 %zu 种（S5 补齐热力/极坐标/参数/柱状）\n",
                        registry.size(), missing.size());
            check(registry.size() == 6 && missing.empty(),
                  "④ 注册表自检：6 种形态齐全（missing_forms 为空）");

            const char *demo[] = { "spectrum.bode", "spectrum.envelope" };
            for (const char *op : demo) {
                const ui::PlotBinding *b = table.find(op);
                if (b == nullptr) {
                    check(false, "④ 绑定表里能找到演示算子");
                    continue;
                }
                auto result = make_synthetic_result(*b);
                const ui::BuildResult built = ui::build_plot_spec(result, *b);
                if (!built.ok) {
                    std::printf("[build][FAIL] %s：%zu 条诊断\n", op, built.diagnostics.size());
                    for (const domain::PlotDiagnostic &d : built.diagnostics) {
                        std::printf("    - %s [%s] %s\n", d.code.c_str(),
                                    d.level == domain::DiagLevel::kError ? "error" : "warn",
                                    d.detail.c_str());
                    }
                }
                check(built.ok, "④ Builder 产出的 PlotSpec 通过不变量校验");

                ui::IPlotRenderer *r = registry.find(b->form);
                check(r != nullptr, "④ 注册表能按 form 找到渲染器");
                if (r == nullptr || !built.ok) {
                    continue;
                }

                const int panels =
                        std::max<int>(1, static_cast<int>(built.spec.header.panels.size()));
                const int iw = 960;
                const int ih = 300 * panels;
                QImage img(iw, ih, QImage::Format_ARGB32_Premultiplied);
                img.fill(Qt::white);
                QString err;
                const bool ok = r->render_offscreen(built.spec, ui::PlotTheme::light(), &img, &err);
                if (!ok) {
                    std::printf("[render][FAIL] %s：%s\n", op, qPrintable(err));
                }
                check(ok, "④ 离屏渲染成功（kLine / kMultiPanelLine）");

                const QString png =
                        outdir + QStringLiteral("/spec_%1.png").arg(QString::fromLatin1(op));
                const bool saved = ok && img.save(png, "PNG");
                check(saved, "④ 渲染结果能落盘为 PNG");

                const qint64 bytes = saved ? QFileInfo(png).size() : 0;
                const QString digest = saved ? sha256_of_file(png) : QString();
                std::printf("[render] %-20s form=%d panels=%d png=%s bytes=%lld sha256=%s\n", op,
                            static_cast<int>(b->form), panels, qPrintable(png),
                            static_cast<long long>(bytes), qPrintable(digest.left(16)));

                QJsonObject rec;
                rec.insert(QStringLiteral("op"), QString::fromLatin1(op));
                rec.insert(QStringLiteral("form"), static_cast<int>(b->form));
                rec.insert(QStringLiteral("panels"), panels);
                rec.insert(QStringLiteral("png"), png);
                rec.insert(QStringLiteral("bytes"), static_cast<double>(bytes));
                rec.insert(QStringLiteral("sha256"), digest);
                rec.insert(QStringLiteral("data_source"), QStringLiteral("synthetic"));
                rendered.append(rec);
            }
        }
        report.insert(QStringLiteral("rendered"), rendered);
    }

    // ---------------------------------------------------------------- ④ JSON + 结论
    report.insert(QStringLiteral("failures"), failures);
    {
        QFile out(json_path);
        if (out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            out.write(QJsonDocument(report).toJson(QJsonDocument::Indented));
        }
    }
    std::printf("[json] %s\n", qPrintable(json_path));

    if (failures == 0) {
        std::printf("PLOT_PROBE_OK\n");
        return 0;
    }
    std::printf("PLOT_PROBE_FAILED (%d)\n", failures);
    return 1;
}
