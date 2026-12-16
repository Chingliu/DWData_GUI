// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// Qwt 实现的交互宿主（P6-S2）。S2 只做「装配 + 离屏」，交互留 S4。
//
// 装配只有一条代码路径：`set_spec()` 与 `render_to()` 都走 `rebuild()`。
// 分开写两条必然漂移——旧系统"导出的图和屏幕不一样"就是这么来的。

#pragma once

#include "QwtThemeAdapter.h"

#include "display/DisplaySeries.h"
#include "display/PlotHoverReadout.h"

#include "dva/ui/IPlotRenderer.h"
#include "dva/ui/PlotTheme.h"

#include <QImage>
#include <QString>
#include <QWidget>

#include <memory>
#include <vector>

class QTimer;
class QGridLayout;
class QScrollArea;
class QVBoxLayout;
class QwtPlot;
class QwtPlotCurve;
class QwtPlotMagnifier;
class QwtPlotPanner;
class QwtPlotAxisZoomer;

namespace dva {
namespace ui {

class QwtPlotHost final : public IPlotHost
{
public:
    explicit QwtPlotHost(QWidget *parent);
    ~QwtPlotHost() override;

    QWidget *widget() override;
    PlotUpdateResult set_spec(PlotSpec spec, std::uint64_t generation) override;
    PlotUpdateResult update_series(std::size_t index, SeriesData data,
                                   std::uint64_t generation) override;
    std::uint64_t generation() const override { return generation_; }

    /// **声明**能提供哪些交互（与数据无关）。实际支持还要过数据可用性，
    /// 但 S4 的形态只有线图，数据总能给，所以这里直接返回声明值。
    InteractionFlags supported() const override;
    void set_interaction(InteractionFlags flags) override;

    PlotViewport viewport() const override;
    void set_viewport(const PlotViewport &vp) override;
    void reset_viewport() override;

    void set_readout_handler(std::function<void(const ReadoutSample &)>) override;
    void set_range_handler(std::function<void(const PlotRange &)>) override;
    void set_viewport_handler(std::function<void(const PlotViewport &)>) override;
    void set_capabilities_handler(std::function<void(InteractionFlags)>) override;

    bool export_image(const ExportRequest &req, std::string *err) override;

    const PlotSpecHeader &header() const override { return spec_.header; }
    std::vector<domain::Diagnostic> diagnostics() const override
    {
        return spec_.header.trace.diagnostics;
    }

    // ---- S2 的离屏入口（不经 IPlotRenderer，避免循环依赖）----
    void set_theme(const PlotTheme &theme);
    /// 单次渲染预算（毫秒）。**只为测试而存在**：生产用默认 2000。
    void set_render_budget_ms(qint64 ms) { render_budget_ms_ = ms; }
    bool render_to(QImage *out, const PlotTheme &theme, QString *err);
    std::size_t panel_count() const { return plots_.size(); }

private:
    void ensure_panels(std::size_t n);
    /// 追加一条 render 期诊断（落到 `header.trace.plot_diagnostics`）。
    void note(const char *code, domain::DiagLevel level, std::string subject, std::string detail);
    /// 字体两查：缺中文字形（cjk_font_missing）/ 族被替换（font_fallback）。
    void check_font();
    void rebuild();
    void clear_curves();
    /// 装/拆交互（zoom/pan/wheel/十字光标）。`rebuild()` 末尾调用。
    void attach_interaction();
    void detach_interaction();
    /// 鼠标移动 → 读数（60 Hz 节流）。**只负责 `ReadoutSample` 回调**：
    /// 十字线与浮层由 `PlotHoverReadout` 自己管，不需要经过这里。
    void update_readout(const QPoint &pos, QwtPlot *plot);

    PlotSpec spec_;
    PlotTheme theme_ = PlotTheme::light();
    std::uint64_t generation_ = 0;
    InteractionFlags interaction_ = 0;

    QWidget *container_ = nullptr;
    /// 面板滚动区：面板数多时（分解类算子十几个起）宿主高度不变，纵向滚动查看。
    QScrollArea *scroll_ = nullptr;
    /// 面板页（`scroll_` 的内容），高度随面板数增长。
    QWidget *page_ = nullptr;
    QVBoxLayout *layout_ = nullptr;
    QGridLayout *grid_ = nullptr; ///< cols>1 时用它（P0 的分解图是 2 列）
    std::vector<QwtPlot *> plots_;
    std::vector<std::vector<QwtPlotCurve *>> curves_;

    /// 隐式 x 的存储：**用 shared_ptr 保证地址稳定**——`setRawSamples` 存的是裸指针，
    /// 若直接放在 `vector<double>` 里，扩容会让已挂上的指针全部悬空。
    std::vector<std::shared_ptr<std::vector<double>>> owned_x_;
    /// 显示序列：`setRawSamples` 存裸指针，必须用 shared_ptr 保证地址稳定。
    std::vector<std::shared_ptr<DisplaySeries>> display_;

    std::function<void(const ReadoutSample &)> readout_handler_;
    std::function<void(const PlotRange &)> range_handler_;
    std::function<void(const PlotViewport &)> viewport_handler_;
    std::function<void(InteractionFlags)> capabilities_handler_;

    // ---- 交互对象（S4）----
    // 每个面板一套：zoomer/panner/magnifier 都绑在**该面板的 canvas** 上，
    // 多面板时 x 范围由 `zoomed` 信号联动（Q1：伯德图上下两面板共享频率轴）。
    std::vector<QwtPlotAxisZoomer *> zoomers_;
    std::vector<QwtPlotPanner *> panners_;
    std::vector<QwtPlotMagnifier *> magnifiers_;
    /// 事件过滤器：**host 不是 QObject**（它只实现 IPlotHost），所以用一个
    /// 极小的 QObject 子类去装 filter，而不是让 host 继承 QObject——
    /// 那会把 Qt 的对象树语义塞进一个纯接口实现里。
    std::vector<QObject *> watchers_;
    /// 每个面板一份悬浮读数（十字线 + `X:/Y:` 浮层）。**随面板创建/销毁**，
    /// 与 `plots_` 同下标；它自己不再画十字线（那是 `PlotHoverReadout` 的事）。
    std::vector<PlotHoverReadout *> readouts_;
    QTimer *throttle_ = nullptr; ///< 60 Hz 合并（只用于 ReadoutSample 回调）
    QPoint pending_pos_;
    std::size_t pending_plot_index_ = 0;
    qint64 render_budget_ms_ = 2000;
    bool widget_alive_ = true; ///< 控件被销毁后置 false（§9.3.3 规则 L-3）
};

} // namespace ui
} // namespace dva
