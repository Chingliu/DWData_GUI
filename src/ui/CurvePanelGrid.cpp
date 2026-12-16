// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu

#include "dva/ui/CurvePanelGrid.h"

#include "display/PlotHoverReadout.h"
#include "qwt/QwtThemeAdapter.h"

#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QVBoxLayout>

#include <qwt_plot.h>
#include <qwt_plot_curve.h>
#include <qwt_text.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace dva {
namespace ui {
namespace {

/// 单个面板绘图区的最小高度（与 ChannelCurvesView 的 kPlotMinHeight 同口径：
/// 2×2 网格里四张各 ~200px，窗口 1380×820 放得下）。
constexpr int kPanelMinHeight = 200;

bool parse_axis_edit(QLineEdit *edit, double *out)
{
    bool ok = false;
    const double v = edit->text().toDouble(&ok);
    if (!ok || !std::isfinite(v)) {
        return false;
    }
    *out = v;
    return true;
}

} // namespace

CurvePanelGrid::CurvePanelGrid(QWidget *parent) : QWidget(parent)
{
    grid_ = new QGridLayout(this);
    grid_->setContentsMargins(0, 0, 0, 0);
    grid_->setHorizontalSpacing(12);
    grid_->setVerticalSpacing(12);
}

void CurvePanelGrid::set_theme(const PlotTheme &theme)
{
    theme_ = theme;
    for (Cell &cell : cells_) {
        if (cell.readout != nullptr) {
            cell.readout->set_theme(theme_);
        }
        apply_cell(cell);
    }
}

void CurvePanelGrid::set_grid(int rows, int cols)
{
    clear_cells(); // 它会把 rows_/cols_ 归零——必须先清再赋
    rows_ = rows > 0 ? rows : 1;
    cols_ = cols > 0 ? cols : 1;
    for (int r = 0; r < rows_; ++r) {
        for (int c = 0; c < cols_; ++c) {
            Cell cell;
            auto *body = new QVBoxLayout();
            body->setContentsMargins(0, 0, 0, 0);
            body->setSpacing(2);

            cell.plot = new QwtPlot(this);
            cell.plot->setMinimumHeight(kPanelMinHeight);
            // 悬浮读数（旧 `UcSignalPlotPlot` 的同款行为）：每格一份，父对象是该格子图。
            cell.readout = new PlotHoverReadout(cell.plot, theme_);
            body->addWidget(cell.plot, 1);

            cell.hint = new QLabel(this);
            cell.hint->setWordWrap(true);
            cell.hint->setAlignment(Qt::AlignCenter);
            cell.hint->setVisible(false);
            body->addWidget(cell.hint);

            auto *axis_row = new QHBoxLayout();
            axis_row->setContentsMargins(0, 0, 0, 0);
            const auto add_edit = [&axis_row, this](const char *label) {
                axis_row->addWidget(new QLabel(QString::fromUtf8(label), this));
                auto *edit = new QLineEdit(this);
                edit->setMaximumWidth(72);
                axis_row->addWidget(edit);
                return edit;
            };
            cell.x1 = add_edit("X1:");
            cell.x2 = add_edit("X2:");
            cell.y1 = add_edit("Y1:");
            cell.y2 = add_edit("Y2:");
            // 回车生效（旧 UcSignalPlotPlot 的 tstb 语义）；非法输入在 apply 里被
            // 忽略并回填，不静默画错轴。
            const int index = static_cast<int>(cells_.size());
            const auto apply = [this, index]() {
                if (index >= 0 && index < static_cast<int>(cells_.size())) {
                    apply_cell(cells_[static_cast<std::size_t>(index)]);
                }
            };
            connect(cell.x1, &QLineEdit::returnPressed, this, apply);
            connect(cell.x2, &QLineEdit::returnPressed, this, apply);
            connect(cell.y1, &QLineEdit::returnPressed, this, apply);
            connect(cell.y2, &QLineEdit::returnPressed, this, apply);
            body->addLayout(axis_row);

            auto *host = new QWidget(this);
            host->setLayout(body);
            grid_->addWidget(host, r, c);
            cells_.push_back(std::move(cell));
        }
    }
}

void CurvePanelGrid::set_panel(int row, int col, const CurvePanel &panel)
{
    Cell *cell = cell_at(row, col);
    if (cell == nullptr) {
        return;
    }
    cell->data = panel;
    cell->has_data = true;
    apply_cell(*cell);
}

int CurvePanelGrid::panel_count() const
{
    return rows_ * cols_;
}

CurvePanelGrid::Cell *CurvePanelGrid::cell_at(int row, int col)
{
    if (row < 0 || col < 0 || row >= rows_ || col >= cols_) {
        return nullptr;
    }
    const std::size_t index = static_cast<std::size_t>(row * cols_ + col);
    if (index >= cells_.size()) {
        return nullptr;
    }
    return &cells_[index];
}

void CurvePanelGrid::apply_cell(Cell &cell)
{
    QwtPlot *plot = cell.plot;
    if (plot == nullptr) {
        return;
    }
    // 清旧曲线（attach 的 item 由 QwtPlot 拥有并析构）。
    const QwtPlotItemList items = plot->itemList();
    for (QwtPlotItem *item : items) {
        item->detach();
    }

    const bool empty = cell.data.series.empty()
            || std::all_of(cell.data.series.cbegin(), cell.data.series.cend(),
                           [](const CurveSeries &s) { return s.x.empty() || s.y.empty(); });
    plot->setTitle(cell.data.title);
    plot->setAxisTitle(QwtPlot::xBottom, QwtText(cell.data.x_label));
    plot->setAxisTitle(QwtPlot::yLeft, QwtText(cell.data.y_label));
    apply_theme(plot, theme_, true);

    double x_lo = 0.0;
    double x_hi = 0.0;
    double y_lo = 0.0;
    double y_hi = 0.0;
    bool has_x = false;
    bool has_y = false;
    std::size_t slot = 0;
    if (!empty) {
        for (const CurveSeries &s : cell.data.series) {
            if (s.x.empty() || s.x.size() != s.y.size()) {
                continue;
            }
            auto *curve = new QwtPlotCurve();
            QPen pen(theme_.series_color(static_cast<std::uint8_t>(slot % 8)));
            pen.setWidthF(1.0);
            curve->setPen(pen);
            curve->setRawSamples(s.x.data(), s.y.data(), static_cast<int>(s.x.size()));
            curve->attach(plot);
            ++slot;
            for (std::size_t i = 0; i < s.x.size(); ++i) {
                if (!has_x || s.x[i] < x_lo) {
                    x_lo = s.x[i];
                }
                if (!has_x || s.x[i] > x_hi) {
                    x_hi = s.x[i];
                }
                if (!has_y || s.y[i] < y_lo) {
                    y_lo = s.y[i];
                }
                if (!has_y || s.y[i] > y_hi) {
                    y_hi = s.y[i];
                }
                has_x = true;
                has_y = true;
            }
        }
    }

    // 空面板：文案上屏 + 轴控行隐藏（D-11：不画假数据；标题与空轴如实显示）。
    cell.hint->setVisible(empty);
    cell.hint->setText(empty ? cell.data.empty_text : QString());
    for (QLineEdit *edit : { cell.x1, cell.x2, cell.y1, cell.y2 }) {
        edit->setVisible(!empty);
        edit->setEnabled(!empty);
    }
    plot->setVisible(true);

    if (empty) {
        plot->setAxisAutoScale(QwtPlot::xBottom);
        plot->setAxisAutoScale(QwtPlot::yLeft);
        refill_axis_edits(cell);
        plot->replot();
        return;
    }

    // 用户输入优先（回车已写入的情况）：只有四个框都合法且 x1<x2 / y1<y2 才按输入设轴，
    // 否则按数据回填并自动缩放——非法输入不静默画错轴。
    double in_x1 = 0.0;
    double in_x2 = 0.0;
    double in_y1 = 0.0;
    double in_y2 = 0.0;
    const bool user_axis = parse_axis_edit(cell.x1, &in_x1) && parse_axis_edit(cell.x2, &in_x2)
            && parse_axis_edit(cell.y1, &in_y1) && parse_axis_edit(cell.y2, &in_y2) && in_x1 < in_x2
            && in_y1 < in_y2;
    if (user_axis) {
        plot->setAxisScale(QwtPlot::xBottom, in_x1, in_x2);
        plot->setAxisScale(QwtPlot::yLeft, in_y1, in_y2);
    } else {
        plot->setAxisScale(QwtPlot::xBottom, x_lo, x_hi);
        plot->setAxisScale(QwtPlot::yLeft, y_lo - 1.0, y_hi + 1.0);
        refill_axis_edits(cell);
    }
    plot->replot();
}

void CurvePanelGrid::refill_axis_edits(Cell &cell)
{
    double x_lo = 0.0;
    double x_hi = 0.0;
    double y_lo = 0.0;
    double y_hi = 0.0;
    bool has_x = false;
    bool has_y = false;
    for (const CurveSeries &s : cell.data.series) {
        for (std::size_t i = 0; i < s.x.size() && i < s.y.size(); ++i) {
            if (!has_x || s.x[i] < x_lo) {
                x_lo = s.x[i];
            }
            if (!has_x || s.x[i] > x_hi) {
                x_hi = s.x[i];
            }
            if (!has_y || s.y[i] < y_lo) {
                y_lo = s.y[i];
            }
            if (!has_y || s.y[i] > y_hi) {
                y_hi = s.y[i];
            }
            has_x = true;
            has_y = true;
        }
    }
    if (has_x) {
        cell.x1->setText(QString::number(x_lo, 'g', 6));
        cell.x2->setText(QString::number(x_hi, 'g', 6));
    }
    if (has_y) {
        cell.y1->setText(QString::number(y_lo, 'g', 6));
        cell.y2->setText(QString::number(y_hi, 'g', 6));
    }
}

void CurvePanelGrid::clear_cells()
{
    // 先 hide 再 deleteLater：DeferredDelete 生效前不再 paint（ChannelCurvesView 同款）。
    while (QLayoutItem *item = grid_->takeAt(0)) {
        if (QWidget *w = item->widget()) {
            w->hide();
            w->deleteLater();
        }
        delete item;
    }
    cells_.clear();
    rows_ = 0;
    cols_ = 0;
}

} // namespace ui
} // namespace dva
