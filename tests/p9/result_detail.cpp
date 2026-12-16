// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果明细窗的用例：点上屏、t/value 二次筛选、载荷直读标注、35 列透视。
// 用假端口，不碰数据库——SQL 侧由 p7.feature_query 覆盖。

#include "ResultDetailDialog.h"
#include "ResultView.h"

#include <QApplication>
#include <QLineEdit>
#include <QPushButton>

#include <cstdio>
#include <vector>

using namespace dva;
using namespace dva::ui::shell;

namespace {

int failures = 0;

void check(bool ok, const char *what, const std::string &detail = {})
{
    if (!ok) {
        std::printf("[FAIL] %s%s%s\n", what, detail.empty() ? "" : " —— ", detail.c_str());
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

class FakeFeatureQuery final : public application::IFeatureQuery
{
public:
    bool payload = false;
    std::vector<application::FeaturePointRow> points = {
        { 42, 11, 0.1, 1.0 }, { 42, 11, 0.2, 2.0 }, { 42, 11, 0.3, 3.0 }, { 42, 11, 0.4, 4.0 }
    };

    application::FeatureQueryPage list(const application::FeatureQueryFilter &f) override
    {
        application::FeatureQueryPage out;
        out.from_payload = payload;
        for (const auto &p : points) {
            if (f.result_id != 0 && p.result_id != f.result_id) {
                continue;
            }
            if (f.feature_id != 0 && p.feature_id != f.feature_id) {
                continue;
            }
            if (f.t_from_s && p.t_s < *f.t_from_s) {
                continue;
            }
            if (f.t_to_s && p.t_s > *f.t_to_s) {
                continue;
            }
            if (f.value_from && p.value < *f.value_from) {
                continue;
            }
            if (f.value_to && p.value > *f.value_to) {
                continue;
            }
            out.rows.push_back(p);
        }
        out.truncated = out.rows.size() > f.limit;
        if (out.truncated) {
            out.rows.resize(f.limit);
            out.next_cursor = "fake";
        }
        return out;
    }

    application::FeatureSummary summary(const application::FeatureQueryFilter &f) override
    {
        application::FeatureSummary out;
        const auto page = list(f);
        if (page.rows.empty()) {
            return out;
        }
        out.has_data = true;
        out.count = page.rows.size();
        out.min = page.rows.front().value;
        out.max = page.rows.front().value;
        for (const auto &p : page.rows) {
            out.min = std::min(out.min, p.value);
            out.max = std::max(out.max, p.value);
            out.last = p.value;
        }
        return out;
    }
};

ResultRow make_row()
{
    ResultRow r;
    r.id = 42;
    r.op_id = QStringLiteral("feature.analysis");
    r.run = 7;
    r.channel = 0;
    r.feature_id = 11;
    r.operator_name = QStringLiteral("admin");
    r.file_display_name = QStringLiteral("my_data.dxd");
    r.engine_id = QStringLiteral("org.dva.engine.m2c");
    r.output_count = 4;
    r.finished_unix_ms = 1'767'225'600'000LL;
    r.bytes = 8192;
    return r;
}

} // namespace

int main(int argc, char **argv)
{
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
    QApplication app(argc, argv);

    {
        FakeFeatureQuery query;
        ResultDetailDialog dialog(make_row(), &query);
        check(dialog.point_row_count() == 4, "特征点全部上屏（4 点）");
        check(dialog.point_cell_text(0, 1) == QStringLiteral("0.100000"), "第一个 t 值正确",
              dialog.point_cell_text(0, 1).toStdString());
        check(dialog.point_cell_text(3, 2) == QStringLiteral("4.000000"), "最后一个特征值正确",
              dialog.point_cell_text(3, 2).toStdString());
        check(dialog.status_text().contains(QStringLiteral("共 4 点")), "状态行显示点数",
              dialog.status_text().toStdString());
        check(!dialog.is_from_payload(), "库里有特征点时不得标成载荷直读");

        // 二次筛选：值区间 [2,3] 只剩两点。
        auto *v_from = dialog.findChild<QLineEdit *>(QStringLiteral("resultDetailVFrom"));
        auto *v_to = dialog.findChild<QLineEdit *>(QStringLiteral("resultDetailVTo"));
        auto *apply = dialog.findChild<QPushButton *>(QStringLiteral("resultDetailApply"));
        check(v_from != nullptr && v_to != nullptr && apply != nullptr, "筛选控件可定位");
        if (v_from && v_to && apply) {
            v_from->setText(QStringLiteral("2"));
            v_to->setText(QStringLiteral("3"));
            apply->click();
            check(dialog.point_row_count() == 2, "按特征值区间二次筛选后剩 2 点");
        }

        // 非法输入不许静默变成"没有点"。
        if (v_from && apply) {
            v_from->setText(QStringLiteral("not-a-number"));
            apply->click();
            check(dialog.status_text().contains(QStringLiteral("不是数字")),
                  "非法筛选值给出原因，不是空表");
        }
    }

    {
        FakeFeatureQuery query;
        query.payload = true;
        ResultDetailDialog dialog(make_row(), &query);
        check(dialog.is_from_payload(), "端口标注载荷直读时窗口如实标注");
        check(dialog.status_text().contains(QStringLiteral("来自载荷直读")),
              "状态行写出" "来自载荷直读", dialog.status_text().toStdString());
    }

    {
        FakeFeatureQuery query;
        ResultDetailDialog dialog(make_row(), &query);
        auto *refresh =
                dialog.findChild<QPushButton *>(QStringLiteral("resultDetailPivotRefresh"));
        check(refresh != nullptr, "透视刷新按钮可定位");
        if (refresh) {
            refresh->click();
            check(dialog.pivot_column_count() == 2,
                  "透视只显示实际有值的特征列（t + 特征 11）");
            check(dialog.pivot_header_text(1) == QStringLiteral("11 · 峭度"),
                  "透视列头来自特征注册表", dialog.pivot_header_text(1).toStdString());
        }
    }

    {
        ResultDetailDialog dialog(make_row(), nullptr);
        check(dialog.point_row_count() == 0 && dialog.status_text().contains(QStringLiteral("未装配")),
              "明细服务未装配时如实提示，不伪装成\"没有特征\"");
    }

    std::printf("\n%s: %d failures\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
