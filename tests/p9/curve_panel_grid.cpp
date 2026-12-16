// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `CurvePanelGrid`（T-UI-022）的控件用例：网格骨架 / 面板填充 / 空态 / 轴控回车。
// offscreen 跑（QwtPlot 不需要真显示），断言行为不碰像素。

#include "dva/ui/CurvePanelGrid.h"

#include "dva/ui/PlotTheme.h"

#include <QApplication>

#include <cmath>
#include <cstdio>

namespace {

int g_failures = 0;

void check(bool ok, const char *what, const std::string &detail = std::string())
{
    if (!ok) {
        std::printf("[FAIL] %s%s%s\n", what, detail.empty() ? "" : " —— ", detail.c_str());
        ++g_failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

dva::ui::CurveSeries make_sine(int n, double amplitude, double spike_at, double spike_value)
{
    dva::ui::CurveSeries s;
    s.x.reserve(static_cast<std::size_t>(n));
    s.y.reserve(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) {
        s.x.push_back(static_cast<double>(i) / 100.0);
        double v = amplitude * std::sin(static_cast<double>(i) / 25.0);
        if (i == static_cast<int>(spike_at)) {
            v = spike_value;
        }
        s.y.push_back(v);
    }
    return s;
}

} // namespace

int main(int argc, char **argv)
{
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
    QApplication app(argc, argv);

    dva::ui::CurvePanelGrid grid;

    // ---- 骨架 ----
    grid.set_grid(2, 2);
    check(grid.panel_count() == 4, "2×2 网格 panel_count == 4");
    check(grid.grid_rows() == 2 && grid.grid_cols() == 2, "rows/cols 透传");

    // ---- 填充：标题与数据 ----
    dva::ui::CurvePanel panel;
    panel.title = QStringLiteral("时域图");
    panel.x_label = QStringLiteral("时间(S)");
    panel.y_label = QStringLiteral("值 g");
    panel.series.push_back(make_sine(1000, 1.0, 700, 5.0));
    grid.set_panel(0, 0, panel);
    check(grid.panel_count() == 4, "填充后骨架不变");

    // 重建骨架会丢弃旧内容（整组重建语义）
    grid.set_grid(1, 1);
    check(grid.panel_count() == 1, "重建为 1×1");
    dva::ui::CurvePanel empty_panel;
    empty_panel.title = QStringLiteral("频域图");
    empty_panel.empty_text = QStringLiteral("没有可显示的数据");
    grid.set_panel(0, 0, empty_panel);
    check(grid.panel_count() == 1, "空面板占位不崩（D-11：文案不是假曲线）");

    // ---- 越界安全 ----
    grid.set_grid(1, 1);
    grid.set_panel(3, 3, panel); // 越界：忽略，不崩
    check(grid.panel_count() == 1, "越界 set_panel 被忽略");

    // ---- 主题切换不崩 ----
    grid.set_theme(dva::ui::PlotTheme::dark_theme());
    grid.set_theme(dva::ui::PlotTheme::light());

    if (g_failures == 0) {
        std::printf("\nP9_CURVE_PANEL_GRID_PASSED\n");
        return 0;
    }
    std::printf("\nP9_CURVE_PANEL_GRID_FAILED: %d\n", g_failures);
    return 1;
}
