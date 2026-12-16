// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果记录页（S3b）的用例：索引行渲染 + 三种空态 + 重建按钮。
//
// ## 这条用例防什么
//
// 结果页最容易做成"永远绿"的形态：一张空表 + 一句"暂无结果"。那样
// `ResultIndex` 有没有接线、索引坏了会不会说、目录没配会不会误导，全都测不出来。
//
// 所以这里用脚本化 `IResultCatalog` 把四种状态分开断言：
//   ① 未装配 → `—` + "服务未装配"（不是"没有结果"）；
//   ② 没配结果目录 → 告诉用户**去设置里配**（这是"结果只在内存里"的唯一线索）；
//   ③ 配了但空 → 告诉用户"跑一次分析之后再来"；
//   ④ 有结果 → 行数/字段/坏文件计数都对；**重建失败要说原因**。
//
// 不碰真实 `.dvres`（那由 `p9.result_persistence` 覆盖）：这一条只验页面。

#include "ResultView.h"
#include "ResultsPage.h"
#include "ShellContext.h"

#include "ElaApplication.h"

#include <QApplication>
#include <QString>

#include <cstdio>
#include <string>
#include <vector>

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

using dva::ui::shell::IResultCatalog;
using dva::ui::shell::ResultCatalogStatus;
using dva::ui::shell::ResultFilterOptions;
using dva::ui::shell::ResultRow;

class FakeResultCatalog final : public IResultCatalog
{
public:
    ResultCatalogStatus st;
    std::vector<ResultRow> data;
    ResultFilterOptions options;
    int rebuild_calls = 0;
    bool rebuild_ok = true;

    ResultCatalogStatus status() const override { return st; }
    bool rebuild() override
    {
        ++rebuild_calls;
        st.indexed = rebuild_ok;
        if (!rebuild_ok) {
            st.error_code = QStringLiteral("index_rebuild_failed");
            st.error_message = QStringLiteral("目录不可读");
        }
        st.entries = data.size();
        return rebuild_ok;
    }
    std::vector<ResultRow> rows() override { return data; }
    ResultFilterOptions filter_options() override { return options; }
};

ResultRow make_row(std::uint64_t id, const QString &op, int channel, qint64 finished_ms)
{
    ResultRow r;
    r.id = id;
    r.op_id = op;
    r.run = 7;
    r.channel = channel;
    r.engine_id = QStringLiteral("org.dva.engine.m2c");
    r.finished_unix_ms = finished_ms;
    r.output_count = 5;
    r.bytes = 1024 * 1024 * 3;
    r.file_display_name = QStringLiteral("my_data.dxd");
    r.operator_name = QStringLiteral("admin");
    r.feature_id = 11;
    return r;
}

} // namespace

int main(int argc, char **argv)
{
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
    QApplication app(argc, argv);
    eApp->init();

    // ======================================================= ① 未装配
    {
        dva::ui::shell::ShellContext ctx;
        dva::ui::shell::ResultsPage page(ctx);
        check(page.row_count() == 0, "未装配：0 行");
        check(page.stat_count_text() == QStringLiteral("—"), "未装配：统计卡显示 —（不是 0）",
              page.stat_count_text().toStdString());
        check(page.hint_text().contains(QStringLiteral("未装配")),
              "未装配：提示说明是服务问题，不是\"没有结果\"", page.hint_text().toStdString());
    }

    // ======================================================= ② 没配结果目录
    {
        FakeResultCatalog catalog;
        catalog.st.configured = false;
        dva::ui::shell::ShellContext ctx;
        ctx.set_results(&catalog);
        dva::ui::shell::ResultsPage page(ctx);
        check(page.row_count() == 0, "没配目录：0 行");
        check(page.stat_count_text() == QStringLiteral("0"), "没配目录：统计卡是 0（不是 —）",
              page.stat_count_text().toStdString());
        check(page.hint_text().contains(QStringLiteral("没有配置结果目录")),
              "没配目录：提示指路到设置页", page.hint_text().toStdString());
        check(catalog.rebuild_calls == 1, "构造时重建了一次索引");
    }

    // ======================================================= ③ 配了但空
    {
        FakeResultCatalog catalog;
        catalog.st.configured = true;
        catalog.st.directory = QStringLiteral("D:/data/results");
        dva::ui::shell::ShellContext ctx;
        ctx.set_results(&catalog);
        dva::ui::shell::ResultsPage page(ctx);
        check(page.row_count() == 0, "配了但空：0 行");
        check(page.hint_text().contains(QStringLiteral(".dvres")),
              "配了但空：提示说\"跑一次分析之后再来\"", page.hint_text().toStdString());
    }

    // ======================================================= ④ 有结果
    {
        FakeResultCatalog catalog;
        catalog.st.configured = true;
        catalog.st.directory = QStringLiteral("D:/data/results");
        catalog.st.bad_files = 1;
        // 适配器按完成时间降序给，页面**不再排**（两处排序必然分叉）。
        catalog.data.push_back(
                make_row(12, QStringLiteral("feature.analysis"), 1, 1760000000000LL));
        catalog.data.push_back(
                make_row(11, QStringLiteral("spectrum.envelope"), 0, 1759990000000LL));

        dva::ui::shell::ShellContext ctx;
        ctx.set_results(&catalog);
        dva::ui::shell::ResultsPage page(ctx);

        check(page.row_count() == 2, "两条结果：2 行");
        check(page.stat_count_text() == QStringLiteral("2"), "统计卡：结果条数 = 2");
        check(page.stat_bad_text() == QStringLiteral("1"), "统计卡：读不出的文件 = 1");
        check(page.hint_text().isEmpty(), "有结果时不再显示空态提示",
              page.hint_text().toStdString());

        check(page.cell_text(0, 0) == QStringLiteral("#12"), "第一行是最新结果（id 降序）",
              page.cell_text(0, 0).toStdString());
        // 列布局（12 列）：0 结果 1 项目 2 方法 3 数据集 4 文件 5 通道 6 来源
        // 7 试验员 8 输出 9 特征 10 完成时间 11 大小。
        // **没有引擎列**（2026-12-01 用户要求：读表的人不需要它，明细里能看）。
        // "未记录" = 写入时没记；"—" = 不适用/无归属，两者不能混。
        check(page.cell_text(0, 1) == QStringLiteral("—"), "无项目归属显示 —（不拿旧索引反推）",
              page.cell_text(0, 1).toStdString());
        check(page.cell_text(0, 2) == QStringLiteral("feature.analysis"), "第一行显示方法名");
        check(page.cell_text(0, 4) == QStringLiteral("my_data.dxd"), "第一行显示数据文件名");
        check(page.cell_text(0, 5) == QStringLiteral("1"), "第一行显示通道号");
        check(page.cell_text(0, 6) == QStringLiteral("—"), "无来源事件显示 —",
              page.cell_text(0, 6).toStdString());
        check(page.cell_text(0, 7) == QStringLiteral("admin"), "试验员列显示操作人");
        check(page.cell_text(0, 8) == QStringLiteral("5"), "输出列显示真值（不是恒 0）");
        check(page.cell_text(0, 9) == QStringLiteral("11"), "特征列显示 feature_id");
        check(page.cell_text(1, 2) == QStringLiteral("spectrum.envelope"), "第二行方法名");
        check(!page.cell_text(0, 10).isEmpty() && page.cell_text(0, 10) != QStringLiteral("—"),
              "完成时间被格式化出来", page.cell_text(0, 10).toStdString());
        check(page.cell_text(0, 11).contains(QStringLiteral("MB")), "大小显示为人读形态",
              page.cell_text(0, 11).toStdString());

        // 时间 0 是"未记录"，不能显示 —（那是无归属），更不能显示 1970。
        ResultRow missing = make_row(13, QStringLiteral("plot.orbit"), 0, 0);
        missing.operator_name.clear();
        missing.output_count = 0;
        FakeResultCatalog missing_catalog;
        missing_catalog.st.configured = true;
        missing_catalog.data.push_back(missing);
        dva::ui::shell::ShellContext missing_ctx;
        missing_ctx.set_results(&missing_catalog);
        dva::ui::shell::ResultsPage missing_page(missing_ctx);
        check(missing_page.cell_text(0, 7) == QStringLiteral("未记录"), "缺试验员显示\"未记录\"",
              missing_page.cell_text(0, 7).toStdString());
        check(missing_page.cell_text(0, 8) == QStringLiteral("未记录"),
              "输出 0 显示\"未记录\"（0 不是事实）", missing_page.cell_text(0, 8).toStdString());
        check(missing_page.cell_text(0, 10) == QStringLiteral("未记录"),
              "时间 0 显示\"未记录\"，不是 — / 1970", missing_page.cell_text(0, 10).toStdString());

        // 重建按钮：再点一次 → 又扫一遍（索引不会自己更新）。
        page.rebuild_and_refresh();
        check(catalog.rebuild_calls == 2, "点\"重建索引\"会再扫一次目录");
        check(page.row_count() == 2, "重建后行数不变（同两份文件）");
    }

    // ======================================================= ⑤ 重建失败
    {
        FakeResultCatalog catalog;
        catalog.st.configured = true;
        catalog.st.directory = QStringLiteral("D:/data/results");
        catalog.rebuild_ok = false;
        dva::ui::shell::ShellContext ctx;
        ctx.set_results(&catalog);
        dva::ui::shell::ResultsPage page(ctx);

        check(page.hint_text().contains(QStringLiteral("索引重建失败")),
              "重建失败：提示带\"索引重建失败\"", page.hint_text().toStdString());
        check(page.hint_text().contains(QStringLiteral("index_rebuild_failed")),
              "重建失败：带稳定错误码", page.hint_text().toStdString());
        check(page.hint_text().contains(QStringLiteral("目录不可读")), "重建失败：带具体原因",
              page.hint_text().toStdString());
    }

    // ======================================================= ⑥ 版面装得进窗口
    //
    // 2026-12-01 现场：整页比窗口宽，右侧被裁掉（过滤条的"质量/应用"、表格的
    // "大小"列、卡片头的目录标签），只能拖表格自己的横向滚动条。
    //
    // 根因是**最小宽度**：过滤条单行摆放十一个控件、下拉的最小宽度跟着最长
    // 候选值（文件名可以很长），`ElaScrollPage` 又把页面级横向滚动条关掉了，
    // 于是超出部分直接消失。这条用例把"装得下"变成可断言的事实：
    //   * 表格横向滚动条最大值为 0（没有溢出）；
    //   * 项目/文件两列真的分到了剩余宽度（不是被挤成默认 100px）。
    {
        FakeResultCatalog catalog;
        catalog.st.configured = true;
        // 长路径：不加省略的话，它一个人就能把卡片的最小宽度撑出去。
        catalog.st.directory =
                QStringLiteral("D:/private_work/16/demo/results/payloads/2026-12-01");
        ResultRow long_row = make_row(21, QStringLiteral("feature.analysis"), 0, 1760000000000LL);
        long_row.test_item_name = QStringLiteral("主减速器翻修间隔期试验");
        long_row.file_display_name = QStringLiteral("my_data_zhongjian.dxd");
        catalog.data.push_back(long_row);
        // 候选值里塞一条长文件名：下拉若按候选值定宽，页面最小宽度就爆了。
        // `files` 是 (identity_key, 显示名)。
        catalog.options.files.emplace_back(
                QStringLiteral("f-long"),
                QStringLiteral("file_2026-12-01_093015_long_name_sample.dxd"));

        dva::ui::shell::ShellContext ctx;
        ctx.set_results(&catalog);
        dva::ui::shell::ResultsPage page(ctx);
        page.resize(1280, 800);
        page.show();
        QApplication::processEvents();

        check(page.content_fits_width(), "版面：整页装得进视口宽度（右侧不被裁掉）");
        check(page.horizontal_scroll_max() == 0, "版面：1280 宽下表格没有横向溢出（不需要拖）",
              std::to_string(page.horizontal_scroll_max()));
        // 项目列要装得下"主减速器翻修间隔期试验"（11 个汉字，13px ≈ 145px）。
        check(page.column_width(1) >= 140, "版面：项目列宽够放完整项目名",
              std::to_string(page.column_width(1)));
        check(page.column_width(4) >= 140, "版面：文件列宽够放完整文件名",
              std::to_string(page.column_width(4)));
        check(page.cell_text(0, 1) == QStringLiteral("主减速器翻修间隔期试验"),
              "版面：项目列显示完整项目名", page.cell_text(0, 1).toStdString());
    }

    if (g_failures == 0) {
        std::printf("\nP9_RESULTS_PAGE_PASSED\n");
        return 0;
    }
    std::printf("\nP9_RESULTS_PAGE_FAILED: %d\n", g_failures);
    return 1;
}
