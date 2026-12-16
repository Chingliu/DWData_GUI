// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// rows×cols 的 Qwt 面板网格（T-UI-022，设计 `docs/design/ONLINE-ANALYSIS-WINDOW-DESIGN.md`
// §3.5）——`ChannelCurvesView`（T-UI-021，单列）的泛化。
//
// ## 为什么它在 `dva::ui` 而不在 `ui::shell`
//
// 与 T-UI-021 同一条铁律：`p9_gates --only forbidden` 禁止 `src/ui/shell` 出现任何
// `qwt` include（"图表只经 IPlotHost"），`dva_ui_shell` 也不链 `dva::qwt`（GATE-P9-06）。
// shell 只拿窄 API（`set_grid` / `set_panel` / `set_theme` / `panel_count`）。
//
// ## 为什么不走 PlotSpec / IPlotHost 契约
//
// 同 T-UI-021 §3.7 的论证：本网格吃**混源**显示序列（源波形 + 算子输出），其中
// 源波形一侧在 `validate_spec` 的 I-11 下没有真实 `channel_ref` 可填。主题走既有的
// `apply_theme()`（GATE-P6-06：全仓只有那里把主题落到 Qwt）。
//
// ## 每面板的轴控行（旧 `UcSignalPlotPlot` 的 X1/X2/Y1/Y2 语义）
//
//   * 数据刷新时按当前序列的 min/max **回填**四个输入框（用户没改过就看到全范围）；
//   * 用户改完**回车**才生效（`setAxisLimits`），非法输入（x1≥x2 / y1≥y2 / 非数字）
//     被忽略并恢复回填值——不静默画错轴；
//   * 这是纯**显示**控制，不动任何数据（T-VIEW-010 的语义边界在数据侧，不在此）。

#pragma once

#include "dva/ui/PlotTheme.h"

#include <QString>
#include <QWidget>

#include <vector>

class QGridLayout;
class QLabel;
class QLineEdit;
class QwtPlot;

namespace dva {
namespace ui {

class PlotHoverReadout;

/// 一条曲线的显示序列（与 `ChannelCurveChannel` 同口径：x/y 一一对应，已降采样）。
struct CurveSeries
{
    std::vector<double> x;
    std::vector<double> y;
};

/// 一个面板的内容。`series` 为空（或全部 x/y 为空）= 空面板，显示 `empty_text`
/// （D-11：空态是文案不是假曲线）。
struct CurvePanel
{
    QString title;
    QString x_label;
    QString y_label;
    QString empty_text;
    std::vector<CurveSeries> series;
};

class CurvePanelGrid final : public QWidget
{
    Q_OBJECT
public:
    explicit CurvePanelGrid(QWidget *parent = nullptr);

    /// 套主题（可重复调用：Ela 主题切换时页面重新填 ThemeTokens 再传进来）。
    void set_theme(const PlotTheme &theme);

    /// 重建 rows×cols 面板骨架（原有内容全部丢弃）。非法参数（≤0）按 1 处理。
    void set_grid(int rows, int cols);

    /// 填一个面板。数据**拷贝**进控件（Qwt 的 raw samples 指向这份拷贝，
    /// 调用方不必保活）。`row/col` 越界 = 编程错误，忽略并记日志。
    void set_panel(int row, int col, const CurvePanel &panel);

    /// 面板总数（rows × cols）。测试/探针用。
    int panel_count() const;
    int grid_rows() const { return rows_; }
    int grid_cols() const { return cols_; }

private:
    /// 一个格子的控件集合（QwtPlot + 空态文案 + X1/X2/Y1/Y2 轴控行）。
    struct Cell
    {
        QwtPlot *plot = nullptr;
        /// 悬浮读数（十字线 + `X:…/Y:…`）。父对象是 `plot`，随格子销毁。
        PlotHoverReadout *readout = nullptr;
        QLabel *hint = nullptr;
        QLineEdit *x1 = nullptr;
        QLineEdit *x2 = nullptr;
        QLineEdit *y1 = nullptr;
        QLineEdit *y2 = nullptr;
        CurvePanel data; ///< Qwt raw samples 指向这里
        bool has_data = false;
    };

    void clear_cells();
    Cell *cell_at(int row, int col);
    /// 把一个格子的曲线/标题/轴刻度画上去（set_panel 与轴控回车共用）。
    void apply_cell(Cell &cell);
    /// 按当前数据回填四个轴控输入框。
    void refill_axis_edits(Cell &cell);

    QGridLayout *grid_ = nullptr;
    std::vector<Cell> cells_;
    PlotTheme theme_ = PlotTheme::light();
    int rows_ = 0;
    int cols_ = 0;
};

} // namespace ui
} // namespace dva
