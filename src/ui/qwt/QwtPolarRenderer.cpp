// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 极坐标渲染器（P6-S5，设计 §5.3）
//
// `QwtPolarPlot` 是**另一个绘图类**，不是 `QwtPlot` 的一个 flag——所以它有自己
// 的宿主，而不是往 `QwtPlotHost` 里塞分支（那会让那个类同时承担两种坐标系）。
//
// 数据来自绑定表：`phases`（角度，role=x）→ 极角，`f_r`（半径，role=y）→ 极径。

#include "QwtThemeAdapter.h"

#include "display/PlotHoverReadout.h"

#include "dva/ui/IPlotRenderer.h"
#include "dva/ui/PlotTheme.h"

#include <qwt_legend.h>
#include <qwt_polar_canvas.h>
#include <qwt_polar_curve.h>
#include <qwt_point_polar.h>
#include <qwt_series_data.h>
#include <qwt_polar_grid.h>
#include <qwt_polar_plot.h>
#include <qwt_polar_renderer.h>
#include <qwt_scale_div.h>
#include <qwt_scale_engine.h>

#include <QFile>
#include <QImage>
#include <QPainter>
#include <QVBoxLayout>
#include <QWidget>

#include <cmath>
#include <memory>

namespace dva {
namespace ui {

namespace {

/// `QwtArraySeriesData<QwtPointPolar>` 的极坐标版本。
///
/// **为什么需要这个子类**（qwt7 7.5.2 的破坏性变化）：
/// 6.3.0 的 `QwtSeriesData::boundingRect()` 有默认实现（内部走 `qwtBoundingRect`），
/// 所以 `QwtArraySeriesData<T>` 是可直接实例化的具体类。7.5.2 把 `boundingRect()`
/// 改成了**纯虚**，而数组容器只 override 了 `size()`/`sample()`——于是
/// `new QwtArraySeriesData<QwtPointPolar>(pts)` 直接 `C2259: 无法实例化抽象类`。
///
/// 这里补上极坐标的包围盒。**必须照 6.3.0 的语义：矩形的 x = 方位角（度）、
/// y = 极径**，不是直角坐标 (r·cosθ, r·sinθ)。
///
/// 为什么这条如此要命：`QwtPolarCurve::boundingInterval(scaleId)` 直接把
/// `boundingRect().left()/right()` 当方位区间、`top()/bottom()` 当极径区间
/// （6.3.0 `qwt_polar_curve.cpp:587` / 7.5.2 `:577`），而 `QwtPolarPlot` 只对
/// 极径轴 auto-scale。2026-11-24 补这个 override 时误用了直角坐标，于是极径
/// 区间从 `[0, rmax]` 变成 `[-rmax, +rmax]`，r=0 被搬到半径轴中点，所有点挤在
/// 外半圈并互相交叉——现场看到的就是"一整块实心蓝盘"（11-25 的回归）。
///
/// 6.3.0 的默认实现（`qwt_series_data.cpp:23`）逐点返回
/// `QRectF(azimuth, radius, 0, 0)`，`qwtBoundingRectT` 再取并集：等价在这里。
/// 缓存写进基类的 `cachedBoundingRect`，空集的形状也照抄（`width() < 0`）。
class PolarSeriesData : public QwtArraySeriesData<QwtPointPolar>
{
public:
    explicit PolarSeriesData(const QVector<QwtPointPolar> &samples)
        : QwtArraySeriesData<QwtPointPolar>(samples)
    {
    }

    QRectF boundingRect() const override
    {
        if (cachedBoundingRect.width() < 0.0) {
            if (m_samples.isEmpty()) {
                // 与基类构造时的初值同形：一个"空"矩形，调用方据此判定无数据。
                cachedBoundingRect = QRectF(0.0, 0.0, -1.0, -1.0);
            } else {
                double a0 = 0.0;
                double a1 = 0.0;
                double r0 = 0.0;
                double r1 = 0.0;
                bool first = true;
                for (const QwtPointPolar &p : m_samples) {
                    const double a = p.azimuth();
                    const double r = p.radius();
                    if (first) {
                        a0 = a1 = a;
                        r0 = r1 = r;
                        first = false;
                    } else {
                        a0 = std::min(a0, a);
                        a1 = std::max(a1, a);
                        r0 = std::min(r0, r);
                        r1 = std::max(r1, r);
                    }
                }
                cachedBoundingRect = QRectF(QPointF(a0, r0), QPointF(a1, r1));
            }
        }
        return cachedBoundingRect;
    }
};

/// 把 spec 画到一个 `QwtPolarPlot` 上。交互式与离屏共用这一份。
void build_polar(QwtPolarPlot *plot, const PlotSpec &spec, const PlotTheme &theme)
{
    plot->setAutoReplot(false);
    plot->setPlotBackground(QBrush(theme.canvas));

    auto *grid = new QwtPolarGrid();
    grid->setPen(QPen(theme.grid_major, 1.0));
    grid->showGrid(QwtPolar::AxisLeft, true);
    grid->showGrid(QwtPolar::AxisRight, true);
    grid->showGrid(QwtPolar::AxisTop, true);
    grid->showGrid(QwtPolar::AxisBottom, true);
    grid->attach(plot);

    for (std::size_t si = 0; si < spec.payload.series.size(); ++si) {
        const domain::SeriesData &sd = spec.payload.series[si];
        if (sd.x == nullptr || sd.y == nullptr || sd.count == 0) {
            continue;
        }
        // **角度按 X 轴的单位原样传，不换算。**
        //
        // `QwtPointPolar` 的 azimuth 不是弧度，而是**方位刻度的刻度值**：
        // `QwtPolarPlot` 把方位轴写死成 `0…360`、步长 30（`qwt_polar_plot.cpp:814-819`），
        // 只对 Radius 轴做 auto-scale（`:1051`），刻度映射再把 `[0,360]` 打到绘制角
        // `[0, 2π]`（`:741-745`）。上游 `examples/polardemo/Plot.cpp:155` 传的也是度
        // （`QwtPointPolar(57.3, 4.72)`）。
        //
        // 2026-11-11 之前这里有一句 `(xu == "deg") ? M_PI/180 : 1.0`，注释写着
        // "QwtPolarPlot 只吃弧度"——那句话是错的：真实数据是弧度（引擎当时没换算），
        // 又被除了一次 57.3，2049 个点全挤进 3° 的缝里，现场看到的就是"一根横线"。
        // 现在端口契约（`unit:"deg"`）由引擎侧兑现（`plot.polar` 的适配层乘 180/π），
        // 渲染器只负责**不擅自改单位**。
        QVector<QwtPointPolar> pts;
        pts.reserve(static_cast<int>(sd.count));
        for (std::size_t i = 0; i < sd.count; ++i) {
            pts.push_back(QwtPointPolar(sd.x[i], sd.y[i]));
        }
        auto *curve = new QwtPolarCurve();
        curve->setStyle(QwtPolarCurve::Lines);
        curve->setPen(QPen(theme.series_color(static_cast<std::uint8_t>(si)), 1.0));
        // `QwtPolarCurve` 没有 `setSamples`，只有 `setData(QwtSeriesData*)`；
        // 极坐标没有专门的数组容器，用泛型 `QwtArraySeriesData<QwtPointPolar>` 的
        // 极坐标子类（7.5.2 起基类抽象，见 `PolarSeriesData` 的注释）。
        curve->setData(new PolarSeriesData(pts));
        curve->attach(plot);
    }
}

class QwtPolarHost final : public IPlotHost
{
public:
    explicit QwtPolarHost(QWidget *parent)
    {
        container_ = new QWidget(parent);
        auto *layout = new QVBoxLayout(container_);
        layout->setContentsMargins(0, 0, 0, 0);
        plot_ = new QwtPolarPlot(container_);
        layout->addWidget(plot_);

        // §9.3.3 规则 L-3：控件被外部销毁后，host 必须能报 `kHostInvalid` 而不是
        // 解引用悬空指针（与 `QwtPlotHost` 同一套兜底）。
        QObject::connect(container_, &QObject::destroyed, container_, [this]() {
            widget_alive_ = false;
            container_ = nullptr;
            plot_ = nullptr;
            readout_ = nullptr; // 随 plot_ 一起死了，不能再碰
        });

        // 悬浮读数：极坐标的"x/y"是**角度/半径**，所以映射与格式都换掉。
        // 反变换用 `QwtPolarCanvas::invTransform()`——它是 Qwt 唯一公开的
        // 极坐标逆变换（`QwtPolarPlot` 自己没有），自己按圆心+半径算会与
        // `QwtPolarTransform` 的边距口径差几个像素。
        //
        // **azimuth 已经是度**（见 `build_polar` 的注释：方位刻度的刻度值就是度），
        // 所以这里不再乘 180/π——那样会报出 57.3 倍的角度。
        readout_ = new PlotHoverReadout(plot_->canvas(), plot_, theme_);
        readout_->set_mapper([this](const QPoint &pos, double *x, double *y) {
            if (generation_ == 0 || !widget_alive_) {
                return false; // 还没画过：变换未初始化，读数会是垃圾
            }
            const QwtPointPolar pp = plot_->canvas()->invTransform(pos);
            if (x != nullptr) {
                *x = pp.azimuth();
            }
            if (y != nullptr) {
                *y = pp.radius();
            }
            return true;
        });
        readout_->set_formatter([](double deg, double radius) {
            return QStringLiteral("角度:") + QString::number(deg, 'f', 1)
                    + QStringLiteral("°\n半径:") + QString::number(radius, 'f', 4);
        });
    }

    // 规则 L-1：host 是图谱实例的**唯一逻辑所有者**，所以控件由这里销毁。
    // 漏了这一条时，`clear_plot()` 里的 `host_.reset()` 之后控件还活着——
    // 每次"开极坐标、再开别的图"都会把旧极坐标留在窗口里当背景（2026-11-10 实测）。
    ~QwtPolarHost() override { delete container_; }

    QWidget *widget() override { return container_; }

    PlotUpdateResult set_spec(PlotSpec spec, std::uint64_t generation) override
    {
        PlotUpdateResult r;
        if (!widget_alive_) {
            r.status = UpdateStatus::kHostInvalid; // §9.3.3 规则 L-3
            return r;
        }
        const auto diags = domain::validate_spec(spec.header, spec.payload);
        for (const domain::PlotDiagnostic &d : diags) {
            if (d.level == domain::DiagLevel::kError) {
                r.status = UpdateStatus::kRejectedInvalid;
                r.diagnostics = diags;
                return r;
            }
        }
        spec_ = std::move(spec);
        generation_ = generation;
        build_polar(plot_, spec_, theme_);
        plot_->replot();
        r.diagnostics = diags;
        return r;
    }

    PlotUpdateResult update_series(std::size_t, SeriesData, std::uint64_t) override
    {
        PlotUpdateResult r;
        r.status = UpdateStatus::kRejectedInvalid;
        return r; // 极坐标首版不支持增量
    }

    std::uint64_t generation() const override { return generation_; }
    InteractionFlags supported() const override { return 0; } // 极坐标交互归 P10
    void set_interaction(InteractionFlags) override { }
    PlotViewport viewport() const override { return {}; }
    void set_viewport(const PlotViewport &) override { }
    void reset_viewport() override
    {
        if (plot_ != nullptr) {
            plot_->replot();
        }
    }
    void set_readout_handler(std::function<void(const ReadoutSample &)>) override { }
    void set_range_handler(std::function<void(const PlotRange &)>) override { }
    void set_viewport_handler(std::function<void(const PlotViewport &)>) override { }
    void set_capabilities_handler(std::function<void(InteractionFlags)>) override { }

    bool export_image(const ExportRequest &req, std::string *err) override
    {
        if (!widget_alive_) {
            if (err != nullptr) {
                *err = QStringLiteral("宿主已失效").toStdString();
            }
            return false;
        }
        QImage img(req.width, req.height, QImage::Format_ARGB32_Premultiplied);
        img.fill(Qt::white);
        QPainter painter(&img);
        QwtPolarRenderer renderer;
        renderer.render(plot_, &painter, QRectF(0, 0, req.width, req.height));
        painter.end();
        if (!img.save(req.path, "PNG")) {
            if (err != nullptr) {
                *err = "保存失败";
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

    void set_theme(const PlotTheme &t)
    {
        theme_ = t;
        if (readout_ != nullptr) {
            readout_->set_theme(theme_);
        }
    }

private:
    QWidget *container_ = nullptr;
    QwtPolarPlot *plot_ = nullptr;
    PlotHoverReadout *readout_ = nullptr; ///< 父对象是 plot_，随图销毁
    PlotSpec spec_;
    PlotTheme theme_ = PlotTheme::light();
    std::uint64_t generation_ = 0;
    bool widget_alive_ = true; ///< 控件被销毁后置 false（§9.3.3 规则 L-3）
};

class QwtPolarRenderer final : public IPlotRenderer
{
public:
    domain::RenderForm form() const override { return domain::RenderForm::kPolar; }
    bool can_render(const PlotSpecHeader &h) const override
    {
        return h.form == domain::RenderForm::kPolar;
    }
    std::unique_ptr<IPlotHost> create_host(QWidget *parent) override
    {
        return std::make_unique<QwtPolarHost>(parent);
    }
    bool render_offscreen(const PlotSpec &spec, const PlotTheme &theme, QImage *out,
                          QString *err) override
    {
        QwtPolarHost host(nullptr);
        host.set_theme(theme);
        const PlotUpdateResult r = host.set_spec(spec, 1);
        if (r.status != UpdateStatus::kApplied) {
            if (err != nullptr) {
                *err = QStringLiteral("极坐标装配失败");
            }
            return false;
        }
        ExportRequest req;
        req.width = out->width();
        req.height = out->height();
        const QString tmp = QStringLiteral("p6_polar_tmp.png");
        req.path = tmp;
        std::string e;
        if (!host.export_image(req, &e)) {
            if (err != nullptr) {
                *err = QString::fromStdString(e);
            }
            return false;
        }
        if (!out->load(tmp)) {
            if (err != nullptr) {
                *err = QStringLiteral("极坐标渲染结果读不回");
            }
            return false;
        }
        QFile::remove(tmp);
        return true;
    }
};

} // namespace

std::unique_ptr<IPlotRenderer> make_polar_renderer()
{
    return std::make_unique<QwtPolarRenderer>();
}

} // namespace ui
} // namespace dva
