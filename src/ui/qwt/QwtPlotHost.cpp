// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu

#include "QwtPlotHost.h"

#include "display/DisplaySampler.h"
#include "display/ReadoutHit.h"

#include <qwt_picker.h>
#include <qwt_plot.h>
#include <qwt_plot_magnifier.h>
#include <qwt_color_map.h>
#include <qwt_matrix_raster_data.h>
#include <qwt_plot_legenditem.h>
#include <qwt_plot_textlabel.h>
#include <qwt_column_symbol.h>
#include <qwt_plot_barchart.h>
#include <qwt_plot_spectrogram.h>
#include <qwt_plot_panner.h>
#include <qwt_plot_axis_zoomer.h>
#include <qwt_plot_curve.h>
#include <qwt_plot_layout.h>
#include <qwt_plot_renderer.h>
#include <qwt_scale_widget.h>
#include <qwt_text.h>

#include <QFileInfo>
#include <QImage>
#include <QPainter>
#include <QElapsedTimer>
#include <QEvent>
#include <QFontInfo>
#include <QMouseEvent>
#include <QScrollArea>
#include <QFrame>
#include <QTimer>
#include <QGridLayout>
#include <QVBoxLayout>

#include <algorithm>
#include <cstdio>
#include <cmath>
#include <limits>
#include <map>
#include <vector>

namespace dva {
namespace ui {

namespace {

domain::PlotDiagnostic make(const char *code, domain::DiagLevel level, std::string subject,
                            std::string detail)
{
    domain::PlotDiagnostic d;
    d.code = code;
    d.level = level;
    d.stage = domain::DiagStage::kBuild;
    d.subject = std::move(subject);
    d.detail = std::move(detail);
    return d;
}

/// 单面板最小绘制高度（像素）。多面板图**不再挤成一屏**：每个格子有下限，
/// 超出宿主高度时由外层滚动区滚（`container_` 里的 `QScrollArea`）。
constexpr int kPanelMinHeight = 220;

/// 隐式 x：按轴规格推导。**只有 `uniform_time` 与 `frequency` 允许**（I-4 已判过），
/// 这里再判一次是因为 Host 可以被直接调用（不经 Builder）。
bool implicit_x(const domain::AxisSpec &axis, std::size_t n, std::vector<double> *out)
{
    out->resize(n);
    switch (axis.kind) {
    case domain::AxisSpec::Kind::uniform_time: {
        const double fs = axis.uniform.sample_rate_hz;
        if (!(fs > 0.0)) {
            return false;
        }
        for (std::size_t i = 0; i < n; ++i) {
            (*out)[i] = static_cast<double>(i) / fs;
        }
        return true;
    }
    case domain::AxisSpec::Kind::frequency: {
        const double f0 = axis.freq.f_min_hz;
        const double f1 = axis.freq.f_max_hz;
        const double df = (n > 1) ? (f1 - f0) / static_cast<double>(n - 1) : 0.0;
        for (std::size_t i = 0; i < n; ++i) {
            (*out)[i] = f0 + df * static_cast<double>(i);
        }
        return true;
    }
    default:
        return false;
    }
}

/// 画布事件过滤器。只做一件事：把 MouseMove 转给宿主。
class CanvasWatcher : public QObject
{
public:
    std::function<void(const QPoint &, QwtPlot *)> on_move;
    QwtPlot *plot = nullptr;

    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (event->type() == QEvent::MouseMove && on_move != nullptr) {
            auto *me = static_cast<QMouseEvent *>(event);
            on_move(me->pos(), plot);
        }
        return QObject::eventFilter(watched, event); // 不吞事件
    }
};

} // namespace

QwtPlotHost::QwtPlotHost(QWidget *parent)
{
    // 控件层级：container_（对外就是 `widget()`）→ scroll_（滚动条）→ page_（面板竖排/网格）。
    // **为什么要滚动区**：分解类算子（EMD / EEMD / VMD）一张图就有十几个到二十几个
    // 面板，竖排下来比窗口高得多。以前 `layout_->addWidget(plot, 1)` 把它们平均压缩，
    // 窗口最小高度被面板数乘出来，图谱越算越多、窗口越长，最后超出屏幕且没有滚动条。
    // 现在每个面板有固定下限、page_ 的高度跟着面板数长，宿主高度不变，多出来的靠滚。
    container_ = new QWidget(parent);
    auto *outer = new QVBoxLayout(container_);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);

    scroll_ = new QScrollArea(container_);
    scroll_->setWidgetResizable(true);
    scroll_->setFrameShape(QFrame::NoFrame);
    page_ = new QWidget(scroll_);
    layout_ = new QVBoxLayout(page_);
    layout_->setContentsMargins(0, 0, 0, 0);
    layout_->setSpacing(2);
    scroll_->setWidget(page_);
    outer->addWidget(scroll_);

    // §9.3.3 规则 L-3：控件被销毁后，host 的方法必须能报 kHostInvalid 而不是崩溃。
    // §9.3.3 规则 L-3 + 用例 2（**页面先销毁**）：
    // 控件被外部 delete 之后，host 的析构**不得再 delete 一次**——否则是双重释放
    // （实测：`STATUS_HEAP_CORRUPTION 0xC0000374`，第一版就是这么崩的）。
    // 所以这里不仅置失效标志，还要把指针清空、把面板列表清空（它们随控件一起死了）。
    QObject::connect(container_, &QObject::destroyed, container_, [this]() {
        widget_alive_ = false;
        container_ = nullptr;
        scroll_ = nullptr;
        page_ = nullptr;
        layout_ = nullptr;
        plots_.clear();
        curves_.clear();
        display_.clear();
        owned_x_.clear();
        zoomers_.clear();
        panners_.clear();
        magnifiers_.clear();
        watchers_.clear();
        readouts_.clear(); // 随面板一起死了，不能再碰
    });
    throttle_ = new QTimer(container_);
    throttle_->setSingleShot(true);
    throttle_->setInterval(16); // ≈60 Hz
    QObject::connect(throttle_, &QTimer::timeout, container_, [this]() {
        if (!plots_.empty()) {
            update_readout(pending_pos_, plots_[0]);
        }
    });
    ensure_panels(1);
}

QwtPlotHost::~QwtPlotHost()
{
    // 先删曲线再删 plot：QwtPlot 的析构会删自己的 item，但显式清一遍更安全，
    // 也避免 `curves_` 里留下悬空指针（§9.3 规则 L-2 的精神）。
    detach_interaction();
    clear_curves();
    // 控件已经被外部销毁时 `container_` 为空：面板也随之销毁了，不能再碰。
    for (QwtPlot *p : plots_) {
        delete p;
    }
    delete container_;
}

QWidget *QwtPlotHost::widget()
{
    return container_;
}

void QwtPlotHost::set_theme(const PlotTheme &theme)
{
    theme_ = theme;
    check_font();
    for (std::size_t i = 0; i < plots_.size(); ++i) {
        apply_theme(plots_[i], theme_, i == 0);
    }
    for (PlotHoverReadout *r : readouts_) {
        if (r != nullptr) {
            r->set_theme(theme_); // 十字线/浮层跟着明暗走
        }
    }
    for (QwtPlot *p : plots_) {
        p->replot();
    }
}

void QwtPlotHost::check_font()
{
    // **cjk_font_missing**：字体存在但缺中文字形时，宽度仍是正的、画出来是方块。
    // 所以判据只能是 `inFont()`，不能是"family 存在"。
    const QFontMetrics fm(theme_.font);
    if (!fm.inFont(QChar(0x9891)) || !fm.inFont(QChar(0x7387))) {
        note("cjk_font_missing", domain::DiagLevel::kWarn, "theme.font",
             "当前字体缺中文字形（U+9891 频 / U+7387 率）");
    }
    // **font_fallback**：请求的族与 Qt 实际选中的族不一致（跨平台常见）。
    const QFontInfo info(theme_.font);
    if (info.family() != theme_.font.family()) {
        note("font_fallback", domain::DiagLevel::kWarn, "theme.font",
             "请求 " + theme_.font.family().toStdString() + "，实际 "
                     + info.family().toStdString());
    }
}

void QwtPlotHost::note(const char *code, domain::DiagLevel level, std::string subject,
                       std::string detail)
{
    // **同一 (code, subject) 只记一次。**
    // `rebuild()` 每次 `update_series()` 都会跑；实时刷新 60 Hz 下，同一句
    // "字体回落" 会被追加几千遍——诊断数组无限长，信息量却只有一条。
    // 保留**首次**（连同首次的 detail 数值）：`render_timeout` 记的是第一次
    // 超时那次的毫秒数，可复现；若保留末次，"同一份数据跑两次结论不同"。
    auto &ds = spec_.header.trace.plot_diagnostics;
    for (const auto &d : ds) {
        if (d.code == code && d.subject == subject) {
            return;
        }
    }
    ds.push_back(make(code, level, std::move(subject), std::move(detail)));
}

void QwtPlotHost::ensure_panels(std::size_t n)
{
    if (n == 0) {
        n = 1;
    }
    // **render_budget_exceeded**（§4.3）：单页面板数超过显示预算。
    // 32 是经验值：再多就不该一屏显示，而应分页——继续建只会让首屏更慢。
    static const std::size_t kMaxPanelsPerPage = 32;
    if (n > kMaxPanelsPerPage) {
        note("render_budget_exceeded", domain::DiagLevel::kError, "panels",
             std::to_string(n) + " 个面板超过单页预算 " + std::to_string(kMaxPanelsPerPage));
    }
    while (plots_.size() < n) {
        auto *plot = new QwtPlot(page_);
        // 离屏渲染的配方（S0 实测）：底部要留边距，否则轴标题被画到图像外。
        plot->setContentsMargins(4, 4, 4, 16);
        // **面板高度有下限**：以前这里没有下限，面板越多每格越扁，最后被压成
        // 一条细线（而且窗口最小高度被撑到屏幕外）。有了下限，多出来的高度
        // 交给 `scroll_` 滚，格子本身不再变形。
        plot->setMinimumHeight(kPanelMinHeight);
        plots_.push_back(plot);
        curves_.emplace_back();
        // **读数随面板生、随面板死**（父对象是这张 QwtPlot）。
        // 不放在 `attach_interaction()` 里：那一步在 `rebuild()` 每次
        // `update_series()` 都会跑到，60 Hz 下反复 new/delete 浮层纯属浪费。
        readouts_.push_back(new PlotHoverReadout(plot, theme_));
    }
    // **每次重排**：`cols>1` 用网格（P0 的分解图是 2 列），否则单列。
    // 不在建的时候加进布局，因为列数要到 rebuild 才知道。
    const std::size_t cols = std::max<std::size_t>(1, spec_.header.layout.cols);
    for (std::size_t i = 0; i < plots_.size(); ++i) {
        layout_->removeWidget(plots_[i]);
    }
    if (grid_ != nullptr) {
        delete grid_;
        grid_ = nullptr;
    }
    const std::size_t rows = (plots_.size() + cols - 1) / cols;
    if (cols > 1) {
        grid_ = new QGridLayout();
        grid_->setContentsMargins(0, 0, 0, 0);
        grid_->setSpacing(2);
        for (std::size_t i = 0; i < plots_.size(); ++i) {
            grid_->addWidget(plots_[i], static_cast<int>(i / cols), static_cast<int>(i % cols));
        }
        layout_->addLayout(grid_);
    } else {
        for (QwtPlot *pl : plots_) {
            layout_->addWidget(pl, 1);
        }
    }
    // **一屏放得下就撑满，放不下就按下限排、由滚动区滚**：行数 × 格高下限就是
    // `page_` 的最小高度，窗口更高时各行平分多出来的高度，窗口更矮时
    // `QScrollArea` 出纵向滚动条。两种情形都不用判"是不是单行"——
    // 每格的 `kPanelMinHeight` 已经保证了格子不会被压扁。
    if (grid_ != nullptr) {
        for (std::size_t r = 0; r < rows; ++r) {
            grid_->setRowStretch(static_cast<int>(r), 1);
        }
    }
    page_->setMinimumHeight(static_cast<int>(rows) * kPanelMinHeight);
    while (plots_.size() > n) {
        QwtPlot *plot = plots_.back();
        plots_.pop_back();
        layout_->removeWidget(plot);
        delete plot; // 读数是它的子对象，一并销毁
        curves_.pop_back();
        if (!readouts_.empty()) {
            readouts_.pop_back();
        }
    }
}

void QwtPlotHost::clear_curves()
{
    for (std::size_t i = 0; i < plots_.size(); ++i) {
        for (QwtPlotCurve *c : curves_[i]) {
            c->detach();
            delete c;
        }
        curves_[i].clear();
    }
    owned_x_.clear();
    display_.clear();
}

PlotUpdateResult QwtPlotHost::set_spec(PlotSpec spec, std::uint64_t generation)
{
    PlotUpdateResult r;
    if (!widget_alive_) {
        r.status = UpdateStatus::kHostInvalid; // §9.3.3 规则 L-3
        return r;
    }
    if (generation_ != 0 && generation < generation_) {
        r.status = UpdateStatus::kStaleGeneration;
        r.diagnostics.push_back(
                make("spec_digest_mismatch", domain::DiagLevel::kInfo, "host", "过期更新已丢弃"));
        return r;
    }

    // **先校验再替换**：失败时保留上一张图（§9.1）。
    const std::vector<domain::PlotDiagnostic> diags =
            domain::validate_spec(spec.header, spec.payload);
    bool bad = false;
    for (const domain::PlotDiagnostic &d : diags) {
        if (d.level == domain::DiagLevel::kError) {
            bad = true;
            break;
        }
    }
    if (bad) {
        r.status = UpdateStatus::kRejectedInvalid;
        r.diagnostics = diags;
        return r;
    }

    spec_ = std::move(spec);
    generation_ = generation;
    rebuild();
    r.diagnostics = diags;
    return r;
}

PlotUpdateResult QwtPlotHost::update_series(std::size_t index, SeriesData data,
                                            std::uint64_t generation)
{
    PlotUpdateResult r;
    if (index >= spec_.payload.series.size()) {
        r.status = UpdateStatus::kRejectedInvalid;
        r.diagnostics.push_back(make("series_contract_violation", domain::DiagLevel::kError,
                                     "series[" + std::to_string(index) + "]", "下标越界"));
        return r;
    }
    if (generation_ != 0 && generation < generation_) {
        r.status = UpdateStatus::kStaleGeneration;
        return r;
    }
    spec_.payload.series[index] = data;
    generation_ = generation;
    rebuild();
    return r;
}

void QwtPlotHost::rebuild()
{
    // **在这里再查一次字体**：`set_theme()` 可能在 `set_spec()` 之前被调，
    // 那时 `spec_` 还是上一张（或默认）图，诊断会写进一个随后被覆盖的 header。
    // 第一次实现就踩了这个——断言红在"诊断不见了"，而字体其实查过了。
    check_font();
    // **theme_id_mismatch**（§4.3）：spec 声明的主题与实际用的不一致。
    // 以实际用的为准渲染，但要留痕——否则"图用了暗色但 spec 说是亮色"
    // 会让 P7 重建出来的图和当时那张不一样，而没人知道为什么。
    if (!spec_.header.theme_id.empty() && spec_.header.theme_id != theme_.id) {
        note("theme_id_mismatch", domain::DiagLevel::kWarn, "theme_id",
             "spec 声明 \"" + spec_.header.theme_id + "\"，实际用 \"" + theme_.id + "\"");
    }
    clear_curves();

    const std::size_t panel_n = std::max<std::size_t>(1, spec_.header.panels.size());
    ensure_panels(panel_n);

    // ---- 热力图（ADR-0035）：一条完全不同的装配路径 ----
    //
    // `QwtPlotSpectrogram` + `QwtMatrixRasterData`。**行列方向只从绑定表读**
    // （`matrix.row_axis`/`col_axis`）——猜错的表现是"图能出来但轴反了"，
    // 而那种图看起来完全正常。
    if (spec_.header.form == domain::RenderForm::kHeatmap && !plots_.empty()) {
        const domain::MatrixData &m = spec_.payload.matrix;
        QwtPlot *plot = plots_[0];
        if (m.z != nullptr && m.rows > 0 && m.cols > 0) {
            // `QVector::size()` 返回 int，直接拿它和 std::size_t 比在 GCC 上是
            // -Wsign-compare（-Werror 下直接编不过）。元素总数先按 size_t 算出来，
            // 循环变量与它同类型，只有 `resize`/下标那两处显式转 int。
            const std::size_t value_n =
                    static_cast<std::size_t>(m.rows) * static_cast<std::size_t>(m.cols);
            QVector<double> values;
            values.resize(static_cast<int>(value_n));
            double zmin = m.z[0];
            double zmax = m.z[0];
            for (std::size_t i = 0; i < value_n; ++i) {
                values[static_cast<int>(i)] = m.z[i];
                zmin = std::min(zmin, m.z[i]);
                zmax = std::max(zmax, m.z[i]);
            }
            auto *data = new QwtMatrixRasterData();
            data->setValueMatrix(values, static_cast<int>(m.cols));
            const double x0 = (m.x != nullptr) ? m.x[0] : 0.0;
            const double x1 = (m.x != nullptr) ? m.x[m.cols - 1] : static_cast<double>(m.cols - 1);
            const double y0 = (m.y != nullptr) ? m.y[0] : 0.0;
            const double y1 = (m.y != nullptr) ? m.y[m.rows - 1] : static_cast<double>(m.rows - 1);
            data->setInterval(Qt::XAxis, QwtInterval(std::min(x0, x1), std::max(x0, x1)));
            data->setInterval(Qt::YAxis, QwtInterval(std::min(y0, y1), std::max(y0, y1)));
            data->setInterval(Qt::ZAxis, QwtInterval(zmin, zmax));
            data->setResampleMode(QwtMatrixRasterData::BilinearInterpolation);

            auto *spec = new QwtPlotSpectrogram();
            spec->setData(data);
            auto *cmap = new QwtLinearColorMap(QColor(0x20, 0x30, 0x80), QColor(0xd0, 0x20, 0x20));
            cmap->addColorStop(0.5, QColor(0xf0, 0xd0, 0x40));
            spec->setColorMap(cmap);
            spec->attach(plot);
            plot->setAxisScale(QwtPlot::xBottom, std::min(x0, x1), std::max(x0, x1));
            plot->setAxisScale(QwtPlot::yLeft, std::min(y0, y1), std::max(y0, y1));
        }
        const domain::PanelSpec &panel = spec_.header.panels[0];
        plot->setAxisTitle(
                QwtPlot::xBottom,
                QwtText(QString::fromStdString(
                        panel.x_pres.label
                        + (panel.x_pres.unit.empty() ? "" : "(" + panel.x_pres.unit + ")"))));
        if (!panel.y_axes.empty()) {
            plot->setAxisTitle(
                    QwtPlot::yLeft,
                    QwtText(QString::fromStdString(
                            panel.y_axes[0].label
                            + (panel.y_axes[0].unit.empty() ? ""
                                                            : "(" + panel.y_axes[0].unit + ")"))));
        }
        plot->setTitle(QwtText(QString::fromStdString(spec_.header.title)));
        apply_theme(plot, theme_, true);
        attach_interaction();
        for (QwtPlot *pp : plots_) {
            pp->replot();
        }
        return;
    }

    // 1) 每面板建曲线
    //
    // **共享 x 范围按 x 输出分组（D3，§3.3）**：原来全局一个 shared_x_min/max，
    // 把 0..3385 的 order.track 面板 1 与 0..12000 的面板 0 拉成同一区间——
    // 一旦面板各有横轴（C1 起支持了），全局联动会把短轴压成头发丝。
    // 现在：**同一根 x 数组（sd.x 指针相同）的面板才联动**；不同 x 互不干扰。
    // 组键用 sd.x 的指针值：面板解析到同一 output_index → data.data() 同地址，
    // 于是"同一根轴"天然同组，不需要把 output 名 plumb 进 spec。
    //
    // **范围从采样后的曲线数据累计，不从原始 sd.x**（2026-11-11 实测修正）：
    // 第一版用 sd.x[0..n-1] 的 min/max，feature（36 面板共用 time_trends）因此
    // 在右边缘差了一点——旧实现累加的是 `d->sample()`（采样后的显示点）的 x，
    // 两者端点可能不同（抽样/分桶会截掉末点）。为了让"未受影响页逐字节不变"
    // （K3）成立，组内范围必须与旧实现同源：都在循环里从曲线采样数据累计。
    struct XRange
    {
        double xmin = std::numeric_limits<double>::max();
        double xmax = std::numeric_limits<double>::lowest();
        bool valid = false;
        std::vector<std::size_t> panels;
    };
    // **旧语义的全局并集**：逐面板把（采样后的）x 范围并起来，**包括空面板的
    // 0..1 回落**——旧实现正是这样，所以单 x 的页面必须继续走它才逐字节不变。
    double shared_x_min = std::numeric_limits<double>::max();
    double shared_x_max = std::numeric_limits<double>::lowest();
    bool shared_x_valid = false;
    // 面板 → 它的 x 组键（sd.x 指针；nullptr 表示该面板没有可联动的 x）。
    std::vector<const double *> panel_xkey(panel_n, nullptr);
    std::map<const double *, XRange> x_groups;
    for (std::size_t pi = 0; pi < panel_n; ++pi) {
        const domain::PanelSpec &panel = spec_.header.panels[pi];
        QwtPlot *plot = plots_[pi];
        // 该面板的组由第一根有 sd.x 的系列决定（同面板共享同一根 x）。
        for (std::size_t k = 0;
             k < panel.series_index.size() && spec_.header.form != domain::RenderForm::kBar; ++k) {
            const std::size_t si = panel.series_index[k];
            if (si < spec_.payload.series.size() && spec_.payload.series[si].x != nullptr
                && spec_.payload.series[si].count >= 1) {
                panel_xkey[pi] = spec_.payload.series[si].x;
                x_groups[spec_.payload.series[si].x].panels.push_back(pi);
                break;
            }
        }

        // 柱状（kBar）：`QwtPlotBarChart`，一个系列一根柱子
        if (spec_.header.form == domain::RenderForm::kBar) {
            for (std::size_t k = 0; k < panel.series_index.size(); ++k) {
                const std::size_t si = panel.series_index[k];
                if (si >= spec_.payload.series.size()) {
                    continue;
                }
                const domain::SeriesData &sd = spec_.payload.series[si];
                QVector<double> vals;
                vals.reserve(static_cast<int>(sd.count));
                for (std::size_t i = 0; i < sd.count; ++i) {
                    vals.push_back(sd.y[i]);
                }
                auto *bars = new QwtPlotBarChart();
                bars->setSamples(vals);
                // 6.3.0 的 `QwtPlotBarChart` **没有** `setBrush`/`setPen`——
                // 颜色走 `QwtColumnSymbol`（列符号）。这是查头文件确认的，不是猜。
                // qwt7：`QwtColumnSymbol::setPalette()` 被删了，改为 `setBrush()`/`setPen()`
                // （fork 的 ChangeLog 第 7 条「Bar-chart: expose pen/brush control」）。
                // 语义等价：原来是"整个调色板只有一个颜色"，现在直接给画刷。
                auto *symbol = new QwtColumnSymbol(QwtColumnSymbol::Box);
                symbol->setFrameStyle(QwtColumnSymbol::Raised);
                symbol->setBrush(QBrush(theme_.series_color(si)));
                bars->setSymbol(symbol);
                bars->attach(plot);
                curves_[pi].push_back(nullptr); // 占位：柱状不是 QwtPlotCurve
            }
        }

        for (std::size_t k = 0;
             k < panel.series_index.size() && spec_.header.form != domain::RenderForm::kBar; ++k) {
            const std::size_t si = panel.series_index[k];
            if (si >= spec_.payload.series.size() || si >= spec_.header.series.size()) {
                continue;
            }
            const domain::SeriesData &sd = spec_.payload.series[si];
            const domain::SeriesSpec &ss = spec_.header.series[si];

            auto *curve = new QwtPlotCurve(ss.label.c_str());
            curve->setPen(QPen(theme_.series_color(ss.style.color_slot),
                               std::max<int>(1, ss.style.line_width)));
            curve->setRenderHint(QwtPlotItem::RenderAntialiased, true);

            const double *x = sd.x;
            std::shared_ptr<std::vector<double>> synth;
            if (x == nullptr && sd.count > 0) {
                synth = std::make_shared<std::vector<double>>();
                if (!implicit_x(panel.x_axis, sd.count, synth.get())) {
                    synth.reset();
                } else {
                    x = synth->data();
                }
            }
            // **显示采样**（S3）：交给绘制引擎的是 DisplaySeries，不是源数组。
            // 源数据一个字节都不动——这是"显示降采样不污染分析"的落点（T-VIEW-010）。
            if (x != nullptr && sd.y != nullptr) {
                const int canvas_px = (plot->canvas() != nullptr) ? plot->canvas()->width() : 0;
                SampleRequest rq;
                rq.x = x;
                rq.y = sd.y;
                rq.count = sd.count;
                rq.first = 0;
                rq.last = sd.count - 1;
                rq.px_width = static_cast<std::size_t>(canvas_px > 0 ? canvas_px : 1200);
                rq.mode = ss.display.mode;
                std::vector<std::string> sample_diags;
                auto ds = std::make_shared<DisplaySeries>(sample(rq, &sample_diags));
                if (ds->size() >= 2) {
                    // raw samples：不拷贝载荷，地址由 shared_ptr 保证稳定
                    curve->setRawSamples(ds->x.data(), ds->y.data(), static_cast<int>(ds->size()));
                    // **display_points_adjusted**：采样之后、控件侧又改了点数。
                    // 当前渲染器不做二次简化，所以这条**今天不会发出**——但它是
                    // 未来有人加 `FilterPoints` 时的哨兵，比事后排查便宜。
                    if (curve->data() != nullptr
                        && curve->data()->size() != static_cast<std::size_t>(ds->size())) {
                        note("display_points_adjusted", domain::DiagLevel::kWarn,
                             "series[" + std::to_string(si) + "]",
                             "交给引擎 " + std::to_string(ds->size()) + " 点，控件实收 "
                                     + std::to_string(curve->data()->size()));
                    }
                    // **事实回写**（设计 §6.7）：display_points 是最终交给引擎的点数
                    if (spec_.header.runtime.size() <= si) {
                        spec_.header.runtime.resize(si + 1);
                    }
                    spec_.header.runtime[si].display.source_points = ds->source_points;
                    spec_.header.runtime[si].display.display_points = ds->size();
                    spec_.header.runtime[si].display.applied = ds->applied;
                    spec_.header.runtime[si].display.recomputed_for_viewport =
                            ds->recomputed_for_viewport;
                    // **不伪报完整性**（§6.7）：显示点数少于源点数就记一条 info，
                    // 让"图上是 2400 点、源有 60 万点"这件事有据可查。
                    if (ds->applied != domain::DisplayMode::kFull) {
                        spec_.header.trace.plot_diagnostics.push_back(
                                make("decimated_for_display", domain::DiagLevel::kInfo,
                                     "series[" + std::to_string(si) + "]",
                                     "显示 " + std::to_string(ds->size()) + " / 源 "
                                             + std::to_string(ds->source_points) + " 点"));
                    }
                    display_.push_back(ds); // 地址稳定
                }
            }
            if (synth) {
                owned_x_.push_back(synth); // 地址稳定（shared_ptr）
            }
            curve->attach(plot);
            curves_[pi].push_back(curve);
        }

        // **空面板占位（C3，设计 §3.4）**：该面板一条可画的曲线都没有（Builder 已把
        // 不可画的 series 剔除，所以正常情况这是"数据长度不一致"留下的空面板）。
        // 画一行居中文字，别让用户只看到一个空框。渲染器里 `x != nullptr` 的判断
        // 仍保留为纵深防御，但 Builder 的不变量已保证不再静默命中。
        {
            bool has_drawable = false;
            for (QwtPlotCurve *cc : curves_[pi]) {
                if (cc != nullptr && cc->data() != nullptr && cc->data()->size() >= 2) {
                    has_drawable = true;
                    break;
                }
            }
            if (!has_drawable && spec_.header.form != domain::RenderForm::kBar) {
                auto *label = new QwtPlotTextLabel();
                QwtText t(QString::fromUtf8("数据长度不一致，无法绘制"));
                t.setRenderFlags(Qt::AlignCenter);
                label->setText(t);
                label->attach(plot);
                note("axis_shape_mismatch", domain::DiagLevel::kWarn,
                     "panel[" + std::to_string(pi) + "]", "该面板没有可画的曲线，已画占位文字");
            }
        }

        // 轴范围：从数据算，不依赖 Qwt 自动缩放（离屏时它可能还没跑过 layout）
        double xmin = std::numeric_limits<double>::max();
        double xmax = std::numeric_limits<double>::lowest();
        double ymin = xmin;
        double ymax = xmax;
        bool any = false;
        for (QwtPlotCurve *c : curves_[pi]) {
            if (c == nullptr) {
                continue; // 柱状占位
            }
            const QwtSeriesData<QPointF> *d = c->data();
            if (d == nullptr || d->size() == 0) {
                continue;
            }
            for (std::size_t i = 0; i < d->size(); ++i) {
                const QPointF p = d->sample(i);
                xmin = std::min(xmin, p.x());
                xmax = std::max(xmax, p.x());
                ymin = std::min(ymin, p.y());
                ymax = std::max(ymax, p.y());
                any = true;
            }
        }
        if (!any) {
            xmin = 0.0;
            xmax = 1.0;
            ymin = 0.0;
            ymax = 1.0;
        }
        if (!(xmax > xmin)) {
            xmax = xmin + 1.0;
        }
        if (!(ymax > ymin)) {
            ymax = ymin + 1.0;
        }
        // 参数曲线必须等比例（设计 §5.3）：圆不能被画成椭圆
        if (spec_.header.form == domain::RenderForm::kParametric) {
            const double sx = xmax - xmin;
            const double sy = ymax - ymin;
            const double span = std::max(sx, sy);
            const double cx = (xmin + xmax) / 2.0;
            const double cy = (ymin + ymax) / 2.0;
            xmin = cx - span / 2.0;
            xmax = cx + span / 2.0;
            ymin = cy - span / 2.0;
            ymax = cy + span / 2.0;
        }

        const double ymargin = (ymax - ymin) * 0.05;
        plot->setAxisScale(QwtPlot::xBottom, xmin, xmax);
        plot->setAxisScale(QwtPlot::yLeft, ymin - ymargin, ymax + ymargin);

        // 把本面板从曲线采样得到的 x 范围累加进它的组（与旧实现的同源口径）。
        if (panel_xkey[pi] != nullptr) {
            XRange &grp = x_groups[panel_xkey[pi]];
            grp.xmin = std::min(grp.xmin, xmin);
            grp.xmax = std::max(grp.xmax, xmax);
            grp.valid = true;
        }
        // 旧语义的全局并集：**每个面板都并**（含空面板的 0..1 回落），供单 x 页面
        // 走逐像素一致的旧路径。
        shared_x_min = std::min(shared_x_min, xmin);
        shared_x_max = std::max(shared_x_max, xmax);
        shared_x_valid = true;

        // 标题与轴标题
        QwtText xt(panel.x_pres.label.c_str());
        if (!panel.x_pres.unit.empty()) {
            xt.setText(QString::fromStdString(panel.x_pres.label + "(" + panel.x_pres.unit + ")"));
        }
        plot->setAxisTitle(QwtPlot::xBottom, xt);

        QString ytitle;
        if (!panel.y_axes.empty()) {
            ytitle = QString::fromStdString(panel.y_axes[0].label);
            if (!panel.y_axes[0].unit.empty()) {
                ytitle += QStringLiteral("(%1)").arg(QString::fromStdString(panel.y_axes[0].unit));
            }
        }
        plot->setAxisTitle(QwtPlot::yLeft, QwtText(ytitle));

        // 图例（T-VIEW-020）：**只在一个面板有 ≥2 条系列时画**。
        // 单系列的面板加图例纯属占地方——旧系统"每条曲线都挂个图例"就是这样。
        if (panel.legend && panel.series_index.size() >= 2) {
            auto *legend = new QwtPlotLegendItem();
            legend->setRenderHint(QwtPlotItem::RenderAntialiased, true);
            legend->setAlignmentInCanvas(Qt::AlignTop | Qt::AlignRight); // 6.3.0 的名字带 InCanvas
            legend->setBackgroundBrush(QBrush(theme_.legend_bg));
            legend->setBorderPen(QPen(theme_.axis, 1.0));
            QFont lf = theme_.font;
            lf.setPointSize(theme_.axis_pt);
            legend->setFont(lf);
            legend->setTextPen(QPen(theme_.legend_text));
            legend->setMaxColumns(1);
            legend->attach(plot);
        }

        const bool first = (pi == 0);
        QwtText title(first ? QString::fromStdString(spec_.header.title) : QwtText());
        if (!first) {
            title = QwtText(QString::fromStdString(panel.title));
        }
        plot->setTitle(title);

        apply_theme(plot, theme_, true);
    }

    // 2) 多面板共享 x 范围（Q1：伯德图上下两面板）——**按 x 输出分组（D3）**
    //
    // 0/1 个 x 组 = 旧语义（全局一根）：与今天逐像素一致，含**空面板的 0..1 回落**
    // 参与并集——这正是 feature（36 面板 / 35 系列，空面板 0）等旧页面不变的前提。
    // ≥2 个 x 组 = 真正的按组联动：order.track 的 t_vib / t_theta / rpm_track
    // 各成一组、互不干扰。`setAxisScale()` 之后 `axisInterval()` 在 `replot()` 之前
    // 仍返回 Qwt 的默认 0..1000，所以只能用循环里累计的本地值，不能回读。
    if (x_groups.size() <= 1) {
        if (panel_n > 1 && shared_x_valid) {
            for (QwtPlot *p : plots_) {
                p->setAxisScale(QwtPlot::xBottom, shared_x_min, shared_x_max);
            }
        }
    } else {
        for (const auto &kv : x_groups) {
            const XRange &grp = kv.second;
            if (!grp.valid || grp.panels.size() <= 1) {
                continue; // 单面板组不联动
            }
            for (std::size_t pi : grp.panels) {
                if (pi < plots_.size()) {
                    plots_[pi]->setAxisScale(QwtPlot::xBottom, grp.xmin, grp.xmax);
                }
            }
        }
    }

    // **线图也要装交互**。这里曾经漏了：`attach_interaction()` 只在热力图分支
    // 调用过，于是所有折线图（通道曲线/谱图/包络/伯德……）既没有框选放大、
    // 也没有平移滚轮，更收不到 MouseMove —— 悬浮读数在三处图谱里全都不出现，
    // 根因就在这一行缺失。
    attach_interaction();

    for (QwtPlot *p : plots_) {
        p->replot();
    }
}

void QwtPlotHost::set_interaction(InteractionFlags flags)
{
    // S2：能力为 0，任何位都是越界 → 忽略并记诊断（不静默）
    if (flags != 0) {
        spec_.header.trace.plot_diagnostics.push_back(make("no_binding", domain::DiagLevel::kWarn,
                                                           "host",
                                                           "S2 尚未实现交互，请求的能力位被忽略"));
    }
    interaction_ = 0;
}

PlotViewport QwtPlotHost::viewport() const
{
    PlotViewport vp;
    if (plots_.empty()) {
        return vp;
    }
    const QwtInterval x = plots_[0]->axisInterval(QwtPlot::xBottom);
    const QwtInterval y = plots_[0]->axisInterval(QwtPlot::yLeft);
    vp.x_min = x.minValue();
    vp.x_max = x.maxValue();
    vp.y_min = y.minValue();
    vp.y_max = y.maxValue();
    vp.valid = true;
    return vp;
}

void QwtPlotHost::set_viewport(const PlotViewport &vp)
{
    if (!vp.valid) {
        return;
    }
    for (QwtPlot *p : plots_) {
        p->setAxisScale(QwtPlot::xBottom, vp.x_min, vp.x_max);
    }
    if (!plots_.empty()) {
        plots_[0]->setAxisScale(QwtPlot::yLeft, vp.y_min, vp.y_max);
    }
    for (QwtPlot *p : plots_) {
        p->replot();
    }
}

void QwtPlotHost::reset_viewport()
{
    rebuild();
}

void QwtPlotHost::set_readout_handler(std::function<void(const ReadoutSample &)> h)
{
    readout_handler_ = std::move(h);
}
void QwtPlotHost::set_range_handler(std::function<void(const PlotRange &)> h)
{
    range_handler_ = std::move(h);
}
void QwtPlotHost::set_viewport_handler(std::function<void(const PlotViewport &)> h)
{
    viewport_handler_ = std::move(h);
}
void QwtPlotHost::set_capabilities_handler(std::function<void(InteractionFlags)> h)
{
    capabilities_handler_ = std::move(h);
}

InteractionFlags QwtPlotHost::supported() const
{
    // 渲染器**声明**的能力（与数据无关）。S4 只做线图，所以这些位都能给。
    // 页面必须只按 `supported()` 启用按钮——不得自己判断 PlotKind（§8.6）。
    return static_cast<InteractionFlags>(InteractionFlag::kZoomRect)
            | static_cast<InteractionFlags>(InteractionFlag::kZoomWheel)
            | static_cast<InteractionFlags>(InteractionFlag::kPan)
            | static_cast<InteractionFlags>(InteractionFlag::kCursorRead)
            | static_cast<InteractionFlags>(InteractionFlag::kExport);
}

void QwtPlotHost::detach_interaction()
{
    for (QwtPlotAxisZoomer *z : zoomers_) {
        z->setEnabled(false);
        delete z;
    }
    zoomers_.clear();
    for (QwtPlotPanner *p : panners_) {
        p->setEnabled(false);
        delete p;
    }
    panners_.clear();
    for (QwtPlotMagnifier *m : magnifiers_) {
        m->setEnabled(false);
        delete m;
    }
    magnifiers_.clear();
    for (QObject *w : watchers_) {
        delete w; // 已随 canvas 装过 filter，析构会自动摘除
    }
    watchers_.clear();
}

void QwtPlotHost::attach_interaction()
{
    if (!widget_alive_ || plots_.empty()) {
        return;
    }
    // **幂等**：`rebuild()` 每次 `update_series()` 都会调到这里（实时刷新 60 Hz），
    // 每次都 new/delete 一整套 zoomer/panner/magnifier/watcher 是纯浪费，
    // 而且会把手上的缩放栈悄悄清掉。面板数没变就直接返回。
    if (watchers_.size() == plots_.size() && zoomers_.size() == plots_.size()) {
        return;
    }
    detach_interaction();

    for (QwtPlot *plot : plots_) {
        if (plot->canvas() == nullptr) {
            continue;
        }
        // 框选放大：**右键退一级是 Qwt 的默认语义**（S0 实测 MouseSelect2=右键），
        // 所以这里不改它，只把 tracker 关掉（读数由自建十字光标负责）。
        auto *zoomer = new QwtPlotAxisZoomer(QwtPlot::xBottom, QwtPlot::yLeft, plot->canvas());
        zoomer->setRubberBand(QwtPicker::RectRubberBand);
        zoomer->setTrackerMode(QwtPicker::AlwaysOff);
        zoomer->setMaxStackDepth(32);
        zoomers_.push_back(zoomer);

        // 平移：**显式中键**。S0 实测 panner 默认是左键，与 zoomer 的左键框选冲突——
        // 不显式改就会"想框选结果平移了"。
        auto *panner = new QwtPlotPanner(plot->canvas());
        panner->setMouseButton(Qt::MiddleButton);
        panner->setOrientations(Qt::Horizontal | Qt::Vertical);
        panners_.push_back(panner);

        auto *magnifier = new QwtPlotMagnifier(plot->canvas());
        magnifier->setWheelFactor(0.9); // S0 实测默认就是 0.9，显式写出来免得被"优化"掉
        magnifiers_.push_back(magnifier);

        auto *watcher = new CanvasWatcher();
        watcher->plot = plot;
        watcher->on_move = [this](const QPoint &pos, QwtPlot *pl) {
            if (!widget_alive_) {
                return;
            }
            pending_pos_ = pos;
            for (std::size_t i = 0; i < plots_.size(); ++i) {
                if (plots_[i] == pl) {
                    pending_plot_index_ = i;
                    break;
                }
            }
            // 60 Hz 节流：合并到下一次 timeout，避免每帧重算两次
            if (throttle_ != nullptr && !throttle_->isActive()) {
                throttle_->start();
            }
        };
        plot->canvas()->installEventFilter(watcher);
        watchers_.push_back(watcher);
    }

    // 多面板共享 x：任一面板缩放后把其余面板的 x 同步过去（Q1）
    for (std::size_t i = 0; i < zoomers_.size(); ++i) {
        QwtPlotAxisZoomer *z = zoomers_[i];
        QObject::connect(z, &QwtPlotAxisZoomer::zoomed, plots_[i], [this, i](const QRectF &rect) {
            for (std::size_t k = 0; k < plots_.size(); ++k) {
                if (k == i) {
                    continue;
                }
                plots_[k]->setAxisScale(QwtPlot::xBottom, rect.left(), rect.right());
                plots_[k]->replot();
            }
        });
    }
}

void QwtPlotHost::update_readout(const QPoint &pos, QwtPlot * /*plot*/)
{
    // 这里**只**产出 `ReadoutSample` 给回调（设计 §8.5 的 P9 状态栏）。
    // 十字线与 `X:/Y:` 浮层由每面板的 `PlotHoverReadout` 自己画——它不需要
    // 本函数、也不需要 replot，所以没有回调时这里直接返回（省掉一次命中扫描）。
    if (!widget_alive_ || plots_.empty() || readout_handler_ == nullptr) {
        return;
    }
    const std::size_t pi = std::min(pending_plot_index_, plots_.size() - 1);
    QwtPlot *p = plots_[pi];
    if (p->canvas() == nullptr || !p->canvas()->rect().contains(pos)) {
        return;
    }

    const double x_data = p->invTransform(QwtPlot::xBottom, pos.x());

    // 命中：**只对显示序列**，绝不调 `QwtPlotCurve::closestPoint`（O(7.68M)）
    ReadoutSample sample;
    const domain::PanelSpec &panel = spec_.header.panels[pi];
    for (std::size_t k = 0; k < panel.series_index.size(); ++k) {
        const std::size_t si = panel.series_index[k];
        if (si >= display_.size() || display_[si] == nullptr) {
            continue;
        }
        const bool alive =
                spec_.payload.series.size() > si && spec_.payload.series[si].keep_alive != nullptr;
        const HitResult hit = hit_test(*display_[si], x_data, alive);
        if (!hit.found) {
            continue;
        }
        sample.valid = true;
        sample.series_index = si;
        sample.src_index = hit.src_index;
        sample.x = hit.x;
        sample.y = hit.y;
        sample.x_unit = panel.x_pres.unit;
        sample.y_unit = (si < spec_.header.series.size()) ? spec_.header.series[si].unit : "";
        sample.series_label =
                (si < spec_.header.series.size()) ? spec_.header.series[si].label : "";
        break; // 首版取第一个可见系列
    }

    if (sample.valid) {
        readout_handler_(sample);
    }
}

bool QwtPlotHost::render_to(QImage *out, const PlotTheme &theme, QString *err)
{
    if (out == nullptr || out->isNull()) {
        if (err != nullptr) {
            *err = QStringLiteral("目标图像为空");
        }
        return false;
    }
    if (plots_.empty()) {
        if (err != nullptr) {
            *err = QStringLiteral("没有面板");
        }
        return false;
    }

    const int w = out->width();
    const int h = out->height();
    const int n = static_cast<int>(plots_.size());
    // **按布局的列数切格子**，不是一律竖排：2 列网格时
    // `rect` 要按 (i%cols, i/cols) 算。第一版只按竖排切，于是 20 个面板
    // 还是被压成一条 3400px 的长条（P0 是 2 列网格）。
    const int cols = std::max(1, static_cast<int>(spec_.header.layout.cols));
    const int rows = std::max(1, (n + cols - 1) / cols);
    const int cw = std::max(1, w / cols);
    const int ch = std::max(1, h / rows);

    QElapsedTimer render_timer;
    render_timer.start();
    QPainter painter(out);
    QwtPlotRenderer renderer;
    renderer.setDiscardFlag(QwtPlotRenderer::DiscardBackground, false);

    for (int i = 0; i < n; ++i) {
        QwtPlot *plot = plots_[static_cast<std::size_t>(i)];
        const int cx = (i % cols) * cw;
        const int cy = (i / cols) * ch;
        const QRectF rect(cx, cy, cw, ch);
        // 先按切片尺寸走一遍 layout，否则 activate 用的是旧尺寸
        plot->resize(w, static_cast<int>(rect.height()));
        apply_theme(plot, theme, true);
        renderer.render(plot, &painter, rect);
    }
    painter.end();

    // **render_timeout**（§4.3）：单次渲染超预算。不中止（已经画完了），
    // 但要留痕——超时的图仍然可用，只是用户要知道"慢在哪"。
    const qint64 took_ns = render_timer.nsecsElapsed();
    const qint64 budget_ns = render_budget_ms_ * 1000000LL;
    const qint64 took = took_ns / 1000000LL;
    if (took_ns > budget_ns) {
        note("render_timeout", domain::DiagLevel::kError, "render",
             "单次渲染 " + std::to_string(took) + " ms 超过预算 "
                     + std::to_string(render_budget_ms_) + " ms");
    }
    return true;
}

bool QwtPlotHost::export_image(const ExportRequest &req, std::string *err)
{
    QImage img(req.width, req.height, QImage::Format_ARGB32_Premultiplied);
    img.fill(Qt::white);
    QString why;
    if (!render_to(&img, theme_, &why)) {
        if (err != nullptr) {
            *err = why.toStdString();
        }
        return false;
    }
    if (!img.save(req.path, "PNG")) {
        if (err != nullptr) {
            *err = "保存失败：" + req.path.toStdString();
        }
        return false;
    }
    return true;
}

} // namespace ui
} // namespace dva
