// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu

#include "QwtThemeAdapter.h"

#include <qwt_abstract_scale_draw.h>
#include <qwt_plot.h>
#include <qwt_plot_grid.h>
#include <qwt_scale_widget.h>
#include <qwt_text.h>

#include <QFont>
#include <QPalette>
#include <QPen>

namespace dva {
namespace ui {

void apply_theme(QwtPlot *plot, const PlotTheme &theme, bool draw_title)
{
    if (plot == nullptr) {
        return;
    }

    // 1 画布
    plot->setCanvasBackground(QBrush(theme.canvas));

    // 2/3 网格：先摘掉旧的，避免换主题时叠出两层网格
    const QList<QwtPlotItem *> items = plot->itemList();
    for (QwtPlotItem *item : items) {
        if (item->rtti() == QwtPlotItem::Rtti_PlotGrid) {
            item->detach(); // QwtPlot 没有 detachItem；先摘再删，避免遍历中改容器
            delete item;
        }
    }
    auto *grid = new QwtPlotGrid();
    grid->setMajorPen(QPen(theme.grid_major, 1.0));
    grid->setMinorPen(QPen(theme.grid_minor, 1.0, Qt::DotLine));
    grid->enableXMin(true);
    grid->enableYMin(true);
    grid->setZ(-10.0); // 网格永远在曲线下面
    grid->attach(plot);

    // 4/5 轴线与刻度：颜色只能走调色板，宽度走 setPenWidthF
    for (int axis = QwtPlot::yLeft; axis <= QwtPlot::xBottom; ++axis) {
        QFont f = theme.font;
        f.setPointSize(theme.axis_pt);
        plot->setAxisFont(axis, f);

        if (QwtScaleWidget *w = plot->axisWidget(axis)) {
            QPalette pal = w->palette();
            pal.setColor(QPalette::Text, theme.tick_text);
            pal.setColor(QPalette::WindowText, theme.axis);
            w->setPalette(pal);
        }
        if (QwtAbstractScaleDraw *draw = plot->axisScaleDraw(axis)) {
            draw->setPenWidthF(1.0);
        }

        // 6 轴标题
        QwtText title = plot->axisTitle(axis);
        title.setColor(theme.axis_title);
        QFont tf = theme.font;
        tf.setPointSize(theme.axis_pt);
        title.setFont(tf);
        plot->setAxisTitle(axis, title);
    }

    // 7 图标题
    if (draw_title) {
        QwtText title = plot->title();
        title.setColor(theme.title);
        QFont tf = theme.font;
        tf.setPointSize(theme.title_pt);
        tf.setBold(true);
        title.setFont(tf);
        plot->setTitle(title);
    }
}

} // namespace ui
} // namespace dva
