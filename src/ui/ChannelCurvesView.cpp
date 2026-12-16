// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu

#include "dva/ui/ChannelCurvesView.h"

#include "display/PlotHoverReadout.h"
#include "qwt/QwtThemeAdapter.h"

#include <QLabel>
#include <QPen>
#include <QVBoxLayout>

#include <qwt_plot.h>
#include <qwt_plot_curve.h>
#include <qwt_text.h>

#include <utility>

namespace dva {
namespace ui {
namespace {

/// 单张子图的最小高度（设计评审 #3：180px 起步，体验后调；旧版 GroupBox 约 246px）。
constexpr int kPlotMinHeight = 180;

/// 轴标题。图表常量而非 Strings.h 文案：PlotSpec 路径里它由调用方给
/// （`PanelSpec.x_axis/y_axis`），本控件是自己那份"调用方"。
const char *kXAxisTitle = "时间S";

QString y_axis_title(const ChannelCurveChannel &channel)
{
    return channel.unit.isEmpty() ? QStringLiteral("值")
                                  : QStringLiteral("值 %1").arg(channel.unit);
}

/// 标题 = 通道名（+ 括注说明）。旧版是"名称(描述)"；dva 的 Channel 没有
/// description 字段，括注让给 axis_note（非等间隔/无样本的降级说明）。
QString plot_title(const ChannelCurveChannel &channel)
{
    return channel.axis_note.isEmpty()
            ? channel.name
            : QStringLiteral("%1（%2）").arg(channel.name, channel.axis_note);
}

} // namespace

ChannelCurvesView::ChannelCurvesView(QWidget *parent) : QWidget(parent)
{
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(12);

    // 空态说明（D-11：空态是文案不是空图）。文案由 set_snapshot 传入。
    hint_ = new QLabel(this);
    hint_->setWordWrap(true);
    hint_->setAlignment(Qt::AlignCenter);
    outer->addWidget(hint_);

    stack_ = new QVBoxLayout();
    stack_->setContentsMargins(0, 0, 0, 0);
    stack_->setSpacing(12);
    outer->addLayout(stack_);
    outer->addStretch(1);
}

void ChannelCurvesView::set_theme(const PlotTheme &theme)
{
    theme_ = theme;
    for (PlotHoverReadout *r : readouts_) {
        if (r != nullptr) {
            r->set_theme(theme_); // 读数浮层跟着明暗走
        }
    }
    // 已建出的子图跟着换：曲线 pen 逐条重设，画布/网格/标题色走 apply_theme
    //（GATE-P6-06：全仓只有那里把主题落到 Qwt）。
    int slot = 0;
    for (int i = 0; i < stack_->count(); ++i) {
        auto *plot = qobject_cast<QwtPlot *>(stack_->itemAt(i)->widget());
        if (plot == nullptr) {
            continue;
        }
        apply_theme(plot, theme_, true);
        const QwtPlotItemList items = plot->itemList();
        for (QwtPlotItem *item : items) {
            if (item->rtti() != QwtPlotItem::Rtti_PlotCurve) {
                continue;
            }
            auto *curve = static_cast<QwtPlotCurve *>(item);
            QPen pen(theme_.series_color(static_cast<std::uint8_t>(slot % 8)));
            pen.setWidthF(1.0);
            curve->setPen(pen);
            ++slot;
        }
    }
}

void ChannelCurvesView::set_snapshot(const ChannelCurveSnapshot &snapshot,
                                     const QString &empty_text)
{
    clear_plots();
    data_ = snapshot;

    if (data_.generation == 0 || data_.channels.empty()) {
        // 空态是文案不是假曲线（D-11）。generation == 0 与"文件没有通道"都落这里，
        // 文案由页面区分（未装配 / 尚无解析完成的文件 / 无可显示通道）。
        hint_->setText(empty_text);
        hint_->setVisible(true);
        plot_count_ = 0;
        return;
    }
    hint_->setVisible(false);

    for (std::size_t i = 0; i < data_.channels.size(); ++i) {
        const ChannelCurveChannel &channel = data_.channels[static_cast<std::size_t>(i)];

        auto *plot = new QwtPlot(this);
        plot->setMinimumHeight(kPlotMinHeight);
        plot->setTitle(plot_title(channel));
        plot->setAxisTitle(QwtPlot::xBottom, QwtText(QString::fromUtf8(kXAxisTitle)));
        plot->setAxisTitle(QwtPlot::yLeft, QwtText(y_axis_title(channel)));
        apply_theme(plot, theme_, true);
        // 悬浮读数：鼠标进图 → 十字线 + `X:…/Y:…`（旧 `UcChannel` 的同款行为）。
        readouts_.push_back(new PlotHoverReadout(plot, theme_));

        if (!channel.x.empty() && channel.x.size() == channel.y.size()) {
            // QwtPlot 拥有 attach 进来的 item（析构时统一删除），curve 不用我们管。
            auto *curve = new QwtPlotCurve();
            QPen pen(theme_.series_color(static_cast<std::uint8_t>(i % 8)));
            pen.setWidthF(1.0);
            curve->setPen(pen);
            curve->setRawSamples(channel.x.data(), channel.y.data(),
                                 static_cast<int>(channel.x.size()));
            curve->attach(plot);
        }
        // 空序列的通道照常建子图（空轴 + 标题里的说明）——0 样本是合法状态。
        stack_->addWidget(plot);
    }
    plot_count_ = static_cast<int>(data_.channels.size());
}

int ChannelCurvesView::plot_count() const
{
    return plot_count_;
}

void ChannelCurvesView::clear_plots()
{
    while (QLayoutItem *item = stack_->takeAt(0)) {
        QWidget *widget = item->widget();
        if (widget != nullptr) {
            widget->hide(); // 先隐藏：DeferredDelete 生效前不再 paint（见类注释）
            widget->deleteLater();
        }
        delete item;
    }
    // 读数是子图的子对象，随子图一起销毁；这里只清指针。
    readouts_.clear();
    data_ = ChannelCurveSnapshot{};
    plot_count_ = 0;
}

} // namespace ui
} // namespace dva
