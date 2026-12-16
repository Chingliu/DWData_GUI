// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 图谱悬浮读数（P6-S4 的可见部分，T-VIEW-016）
//
// ## 它补的是哪一段
//
// 旧系统（`DWDataReaderE/Net.ProjectPcNh/UCDefine/UcSignalPlotPlot.cs:58`）在**每张图**
// 上都挂了 `MouseMove`：鼠标进图 → 两行 `X:{0.000}` / `Y:{0.0000}` 跟着光标走，
// `MouseLeave` 即隐藏。DVA 的 P6 只在 `QwtPlotHost` 里写了一半，而且那一半
// 只在**热力图**分支被装配过（见 `QwtPlotHost::rebuild()`），源数据页的
// `ChannelCurvesView` 与在线分析的 `CurvePanelGrid` 是两套自绘图，连一行读数代码都没有。
// 于是三处图谱全都没有读数——本控件是它们共用的那一份。
//
// ## 为什么是「三个小控件」而不是「一个透明浮层」
//
// 十字线与读数框若画在一个覆盖整张图的透明 QWidget 上，每次移动都要重绘整块画布
// （Qt 会先把父级重绘一遍）。而 `QwtPlot::replot()` 更贵（重算 + 重画全部曲线）。
// 三条 1px 线 + 一个 QLabel 只改**几何**，一次移动零重绘：
//   * `vline_` / `hline_` —— 1px 宽的普通 QWidget，`setGeometry()` 摆位；
//   * `label_` —— QLabel，`adjustSize()` 后摆位。
// 三者的父级都是画布所在的容器（`QwtPlot`），所以画布坐标只需平移一次。
//
// ## 坐标口径
//
// 读数取**光标处的数据坐标**（`invTransform`），不是最近采样点的 y——
// 旧系统用的也是 `Plot.GetCoordinate(mouseLocation)`，即光标位置本身。
// 最近点命中（`hit_test`）是另一件事，服务于 `ReadoutSample` 回调。

#pragma once

#include "dva/ui/PlotTheme.h"

#include <QObject>
#include <QPoint>
#include <QString>

#include <functional>

class QLabel;
class QWidget;
class QwtPlot;

namespace dva {
namespace ui {

/// 一张图的悬浮读数。**一个画布一个实例**（多面板图每面板各一个）。
///
/// 生命周期：父对象是 `overlay_parent`（通常是 `QwtPlot`），所以图被销毁时
/// 读数跟着销毁；调用方**不要**自己 delete，也不要让它比图活得久。
class PlotHoverReadout : public QObject
{
    Q_OBJECT
public:
    /// `QwtPlot` 的默认口径：`xBottom` / `yLeft` 反变换。
    explicit PlotHoverReadout(QwtPlot *plot, const PlotTheme &theme);

    /// 通用口径（极坐标等）：`canvas` 是观察鼠标的控件，`overlay_parent` 是
    /// 摆浮层的容器（必须**直接**包含 `canvas`）。坐标映射由 `set_mapper()` 给，
    /// 默认映射恒失败 → 一直不显示（不猜坐标）。
    ///
    /// `watch_mouse=false` 时不装事件过滤器，由调用方自己在合适的时机调
    /// `hover_at()`（Qwt 的 `QwtPicker::moved` 只在**选择中**才发，悬停不发）。
    PlotHoverReadout(QWidget *canvas, QWidget *overlay_parent, const PlotTheme &theme,
                     bool watch_mouse = true);
    ~PlotHoverReadout() override;

    /// 换主题（Ela 切明暗时调用）。只改配色，不动位置。
    void set_theme(const PlotTheme &theme);

    /// 画布坐标 → 数据坐标。返回 false = 该位置没有读数（例如落在图外）。
    void set_mapper(std::function<bool(const QPoint &, double *, double *)> mapper);
    /// 文本格式。默认 `format_xy()`。
    void set_formatter(std::function<QString(double, double)> formatter);

    /// 在画布坐标 `canvas_pos` 处显示读数（等价于一次鼠标移动）。
    void hover_at(const QPoint &canvas_pos);
    /// 隐藏（等价于鼠标离开）。
    void hide_readout();

    bool active() const { return active_; }
    QString text() const { return text_; }
    /// 最后一次读数处的**画布**坐标（测试用）。
    QPoint anchor() const { return anchor_; }
    /// 被观察的画布（`QwtPlotCanvas` / `QwtPolarCanvas`）。测试要往它发合成事件。
    QWidget *canvas() const { return canvas_; }

    /// `X:{x:0.000}` / `Y:{y:0.0000}`——与旧系统逐字对齐。
    static QString format_xy(double x, double y);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void init(bool watch_mouse);

    QWidget *canvas_ = nullptr;
    QWidget *overlay_ = nullptr;
    QWidget *vline_ = nullptr;
    QWidget *hline_ = nullptr;
    QLabel *label_ = nullptr;
    PlotTheme theme_ = PlotTheme::light();
    std::function<bool(const QPoint &, double *, double *)> mapper_;
    std::function<QString(double, double)> formatter_;
    QString text_;
    QPoint anchor_;
    bool active_ = false;
};

} // namespace ui
} // namespace dva
