// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 在线分析页（S2）的用例：批次表 + 失败明细 + 空态。
//
// ## 这条用例防什么
//
// 页面在 S2 之前是两张恒 `—` 的统计卡 + 一句"当前没有分析任务"。那种页面
// **永远绿**——它没有任何输入，所以没有任何断言能红。这里给一个脚本化的
// `IBatchQuery`，把"页面有没有真的把批次显示出来"变成可判的：
//
//   ① 未装配 → 统计卡 `—`、行数 0、明细说"未装配"（不是"0 批"）；
//   ② 装配 → 统计卡数字来自 `stats()`，表格行数 == `recent()` 条数；
//   ③ **新的在前**：第一行是 id 最大的那一批（用户最关心刚跑完的）；
//   ④ 选中一行 → 明细写出"哪个通道的哪一项、为什么"（SC-04b）；
//   ⑤ 内容没变时刷新**不丢选中行**（500 ms 轮询下这是最容易踩的坑）。
//
// 不碰插件、不碰文件系统：这些判据与"文件能不能读"无关，混在一起失败原因不可分辨。

#include "BatchView.h"
#include "Pages.h"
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

using dva::ui::shell::BatchFailureRow;
using dva::ui::shell::BatchRow;
using dva::ui::shell::BatchStats;
using dva::ui::shell::IBatchQuery;

/// 脚本化批次源：`rows` / `stats` 由用例直接摆。
class FakeBatchQuery final : public IBatchQuery
{
public:
    std::vector<BatchRow> rows;
    BatchStats summary;

    std::vector<BatchRow> recent(std::size_t limit) override
    {
        std::vector<BatchRow> out;
        for (const BatchRow &r : rows) {
            if (out.size() >= limit) {
                break;
            }
            out.push_back(r);
        }
        return out;
    }
    BatchStats stats() override { return summary; }
};

BatchRow make_row(std::uint64_t id, bool live, std::uint32_t planned, std::uint32_t ok,
                  std::uint32_t failed)
{
    BatchRow r;
    r.id = id;
    r.label = QStringLiteral("项目 0 · 20 项特征");
    r.state = live ? QStringLiteral("运行中")
                   : (failed == 0 ? QStringLiteral("已完成") : QStringLiteral("部分成功"));
    r.live = live;
    r.planned = planned;
    r.accepted = ok + failed;
    r.succeeded = ok;
    r.failed = failed;
    if (failed > 0) {
        r.first_error_code = QStringLiteral("engine_error");
        r.first_error_message = QStringLiteral("引擎返回非零状态");
        for (std::uint32_t i = 0; i < failed; ++i) {
            BatchFailureRow f;
            f.channel = 1;
            f.feature = 11 + static_cast<int>(i);
            f.code = QStringLiteral("engine_error");
            f.message = QStringLiteral("engine.invoke 返回 status=6");
            r.failures.push_back(f);
        }
        r.failures_total = failed;
    }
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
        dva::ui::shell::OnlineAnalysisPage page(ctx);

        check(page.batch_row_count() == 0, "未装配：没有批次行");
        check(page.stat_running_text() == QStringLiteral("—"), "未装配：统计卡显示 —（不是 0）",
              page.stat_running_text().toStdString());
        const QString detail = page.failure_detail_of(0);
        check(detail.contains(QStringLiteral("未装配")), "未装配：明细说明原因，而不是\"没有失败\"",
              detail.toStdString());
    }

    // ======================================================= ②③ 装配 + 三批
    {
        FakeBatchQuery source;
        // 页面拿到的顺序是"新的在前"（适配器保证），这里照样摆。
        source.rows.push_back(make_row(3, true, 20, 12, 0)); // 运行中
        source.rows.push_back(make_row(2, false, 20, 20, 0)); // 已完成
        source.rows.push_back(make_row(1, false, 20, 17, 3)); // 部分成功
        source.summary.live = 1;
        source.summary.total = 3;
        source.summary.succeeded = 49;
        source.summary.failed = 3;

        dva::ui::shell::ShellContext ctx;
        ctx.set_batches(&source);
        dva::ui::shell::OnlineAnalysisPage page(ctx);

        check(page.batch_row_count() == 3, "装配：表格 3 行");
        check(page.stat_running_text() == QStringLiteral("1"), "统计卡：运行中批次 = 1",
              page.stat_running_text().toStdString());
        check(page.stat_features_text() == QStringLiteral("49"), "统计卡：成功特征项 = 49",
              page.stat_features_text().toStdString());
        check(page.current_row() == 0, "刷新后默认选中第一行（最新的批次）");

        // ④ 失败明细：写出通道 + 特征 + 原因，且"另有 N 项"要说出来。
        const QString failed_detail = page.failure_detail_of(2);
        check(failed_detail.contains(QStringLiteral("通道 1"))
                      && failed_detail.contains(QStringLiteral("特征 11")),
              "失败明细：带通道号与特征号", failed_detail.toStdString());
        check(failed_detail.contains(QStringLiteral("engine_error")), "失败明细：带稳定错误码");
        check(failed_detail.contains(QStringLiteral("另有 0 项")) == false,
              "失败明细：没有省略时不写\"另有\"");

        const QString ok_detail = page.failure_detail_of(1);
        check(ok_detail == QStringLiteral("这一批没有失败项。"),
              "成功批次：明细明确说\"没有失败项\"", ok_detail.toStdString());

        // ⑤ 内容没变 → 刷新不重填模型，选中行保持。
        page.select_row(2);
        check(page.current_row() == 2, "选中第 3 行");
        page.refresh();
        check(page.current_row() == 2, "内容没变时刷新不丢选中行（500 ms 轮询的坑）");

        // 内容变了（运行中那批多算完 5 项）→ 行数不变但数字更新，选中仍保持。
        source.rows[0].succeeded = 17;
        page.refresh();
        check(page.current_row() == 2, "内容变化后刷新仍停在原来那一批");
    }

    // ======================================================= 空态（装配但没批次）
    {
        FakeBatchQuery source;
        dva::ui::shell::ShellContext ctx;
        ctx.set_batches(&source);
        dva::ui::shell::OnlineAnalysisPage page(ctx);

        check(page.batch_row_count() == 0, "装配但没文件：0 批");
        check(page.stat_running_text() == QStringLiteral("0"), "装配但没文件：统计卡是 0（不是 —）",
              page.stat_running_text().toStdString());
        const QString detail = page.failure_detail_of(0);
        check(detail.contains(QStringLiteral("还没有批次")),
              "装配但没文件：明细告诉用户下一步做什么", detail.toStdString());
    }

    if (g_failures == 0) {
        std::printf("\nP9_ONLINE_BATCHES_PASSED\n");
        return 0;
    }
    std::printf("\nP9_ONLINE_BATCHES_FAILED: %d\n", g_failures);
    return 1;
}
