// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu

#include "display/PlotHoverReadout.h"

#include <QEvent>
#include <QLabel>
#include <QMouseEvent>
#include <QPalette>
#include <QWidget>

#include <qwt_plot.h>

#include <algorithm>
#include <cmath>

namespace dva {
namespace ui {

namespace {

/// 旧系统的 4 位小数会把谱图里 1e-7 量级的幅值打成 `0.0000`（信息全丢）。
/// 所以定点只在**够用**时用：太小或太大退到 6 位有效数字。
QString format_value(double v, int decimals)
{
    if (!std::isfinite(v)) {
        return QStringLiteral("—");
    }
    const double a = std::fabs(v);
    if (a != 0.0 && (a < 1e-3 || a >= 1e6)) {
        return QString::number(v, 'g', 6);
    }
    return QString::number(v, 'f', decimals);
}

int clamp_into(int v, int lo, int hi)
{
    if (hi < lo) {
        return lo; // 浮层比画布还大：贴着左上角，不来回跳
    }
    return std::max(lo, std::min(v, hi));
}

} // namespace

QString PlotHoverReadout::format_xy(double x, double y)
{
    // 与旧系统逐字对齐：`X:{0.000}` 换行 `Y:{0.0000}`
    //（`UcSignalPlotPlot.cs:72` / `UcChannel.cs:251`）。
    return QStringLiteral("X:") + format_value(x, 3) + QLatin1Char('\n') + QStringLiteral("Y:")
            + format_value(y, 4);
}

PlotHoverReadout::PlotHoverReadout(QwtPlot *plot, const PlotTheme &theme)
    : PlotHoverReadout(plot != nullptr ? static_cast<QWidget *>(plot->canvas()) : nullptr,
                       static_cast<QWidget *>(plot), theme)
{
    if (plot == nullptr) {
        return;
    }
    set_mapper([plot](const QPoint &pos, double *x, double *y) {
        // 画布坐标 → 数据坐标。`QwtPlot::invTransform` 收的就是画布像素，
        // 与 `QwtScaleMap` 同口径，不需要再减画布原点。
        if (x != nullptr) {
            *x = plot->invTransform(QwtPlot::xBottom, pos.x());
        }
        if (y != nullptr) {
            *y = plot->invTransform(QwtPlot::yLeft, pos.y());
        }
        return true;
    });
}

PlotHoverReadout::PlotHoverReadout(QWidget *canvas, QWidget *overlay_parent, const PlotTheme &theme,
                                   bool watch_mouse)
    : QObject(overlay_parent), canvas_(canvas), overlay_(overlay_parent), theme_(theme)
{
    init(watch_mouse);
}

PlotHoverReadout::~PlotHoverReadout()
{
    // 过滤器随本对象析构自动摘除（QObject 的约定）；这里只把子控件收掉，
    // 免得图还活着时留下三条孤儿线。
    delete label_;
    delete vline_;
    delete hline_;
}

void PlotHoverReadout::init(bool watch_mouse)
{
    if (canvas_ == nullptr || overlay_ == nullptr) {
        return;
    }
    const auto make_line = [this]() {
        auto *w = new QWidget(overlay_);
        w->setAttribute(Qt::WA_TransparentForMouseEvents, true);
        w->setAutoFillBackground(true); // 纯色填充走调色板，不用 QSS
        w->setVisible(false);
        return w;
    };
    vline_ = make_line();
    hline_ = make_line();

    label_ = new QLabel(overlay_);
    label_->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    label_->setTextFormat(Qt::PlainText); // 通道名里可能出现 `<`（不解析富文本）
    label_->setVisible(false);

    set_theme(theme_);

    // **必须显式开**：QwtPlotCanvas 默认不开 mouse tracking，不开就收不到
    // 无按键的 MouseMove——这正是"鼠标放上去什么也不发生"的直接原因之一。
    canvas_->setMouseTracking(true);
    if (watch_mouse) {
        canvas_->installEventFilter(this);
    }
}

void PlotHoverReadout::set_theme(const PlotTheme &theme)
{
    theme_ = theme;
    if (vline_ != nullptr) {
        // 十字线：1px 实线，颜色取主题的交互笔（与旧系统的红圈同语义）。
        vline_->setPalette(QPalette(theme_.cursor));
        hline_->setPalette(QPalette(theme_.cursor));
    }
    if (label_ != nullptr) {
        // 底 = 画布色、字 = 交互笔色：暗色主题下自动反色，不会白底刺眼。
        label_->setStyleSheet(QStringLiteral("QLabel{background:%1;color:%2;border:1px solid %3;"
                                            "padding:1px 3px;}")
                                      .arg(theme_.canvas.name(), theme_.cursor.name(),
                                           theme_.cursor.name()));
        QFont f = theme_.font;
        f.setPointSize(theme_.axis_pt);
        label_->setFont(f);
    }
}

void PlotHoverReadout::set_mapper(std::function<bool(const QPoint &, double *, double *)> mapper)
{
    mapper_ = std::move(mapper);
}

void PlotHoverReadout::set_formatter(std::function<QString(double, double)> formatter)
{
    formatter_ = std::move(formatter);
}

void PlotHoverReadout::hover_at(const QPoint &canvas_pos)
{
    if (vline_ == nullptr || hline_ == nullptr || label_ == nullptr || canvas_ == nullptr) {
        return;
    }
    if (!canvas_->rect().contains(canvas_pos)) {
        hide_readout();
        return;
    }
    double x = 0.0;
    double y = 0.0;
    if (mapper_ != nullptr && !mapper_(canvas_pos, &x, &y)) {
        hide_readout();
        return;
    }

    // 画布坐标 → 容器坐标。画布是容器的**直接子控件**（QwtPlot 的约定），
    // 所以一次 `geometry().topLeft()` 平移就够。
    const QRect canvas_rect = canvas_->geometry();
    const QPoint at = canvas_pos + canvas_rect.topLeft();

    vline_->setGeometry(at.x(), canvas_rect.top(), 1, canvas_rect.height());
    hline_->setGeometry(canvas_rect.left(), at.y(), canvas_rect.width(), 1);

    const QString t = (formatter_ != nullptr) ? formatter_(x, y) : format_xy(x, y);
    if (t != text_) {
        text_ = t;
        label_->setText(t);
        label_->adjustSize();
    }

    // 旧系统的位置：光标 + (16, 读数框高)——即右下角稍微让开一点。
    // 出界就往里贴（旧系统会画到图外面去）。
    const int lw = label_->width();
    const int lh = label_->height();
    int lx = at.x() + 16;
    int ly = at.y() + lh;
    if (lx + lw > canvas_rect.right()) {
        lx = at.x() - lw - 16;
    }
    if (ly + lh > canvas_rect.bottom()) {
        ly = at.y() - lh - 16;
    }
    lx = clamp_into(lx, canvas_rect.left(), canvas_rect.right() - lw);
    ly = clamp_into(ly, canvas_rect.top(), canvas_rect.bottom() - lh);
    label_->move(lx, ly);

    vline_->raise();
    hline_->raise();
    label_->raise(); // 画布是本对象创建前就在的兄弟，不 raise 会被盖住
    vline_->setVisible(true);
    hline_->setVisible(true);
    label_->setVisible(true);

    anchor_ = canvas_pos;
    active_ = true;
}

void PlotHoverReadout::hide_readout()
{
    if (vline_ != nullptr) {
        vline_->setVisible(false);
        hline_->setVisible(false);
        label_->setVisible(false);
    }
    active_ = false;
}

bool PlotHoverReadout::eventFilter(QObject *watched, QEvent *event)
{
    if (watched != canvas_) {
        return QObject::eventFilter(watched, event);
    }
    switch (event->type()) {
    case QEvent::MouseMove: {
        auto *me = static_cast<QMouseEvent *>(event);
        hover_at(me->pos());
        break;
    }
    case QEvent::Leave:
    case QEvent::Hide:
        hide_readout();
        break;
    default:
        break;
    }
    return QObject::eventFilter(watched, event); // **不吞**事件：缩放/平移还要用
}

} // namespace ui
} // namespace dva
