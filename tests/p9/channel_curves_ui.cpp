// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 源数据页"通道曲线"卡的页面行为（T-UI-021 设计 §6.2 的 U1–U4）：
//
//   U1 脚本化快照（generation > 0，2 通道）→ 子图数量 == 2，tag 写文件名；
//   U2 generation == 0 → 空态（0 张子图，**不画假曲线**，D-11）；
//   U3 未装配（pipeline == nullptr）→ "未装配"文案，不是空文件的口径；
//   U4 健康卡存在但不可见（隐藏被布局重构弄丢 = 退回原型空间占用）。
//
// 页面只有 500ms 轮询这一个入口：用例直接调 `page.refresh()`（公开方法），
// 与定时器走同一条路径——定时器若断线，这里测不出来（与 source_monitor 的
// 按钮用例互为补集）。

#include "Pages.h"
#include "PipelineView.h"
#include "ShellContext.h"

#include "ElaApplication.h"

#include <QApplication>
#include <QString>

#include <cstdio>
#include <string>
#include <utility>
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

using dva::ui::shell::IPipeline;
using dva::ui::shell::PipelineStatus;

/// 脚本化流水线：`status()` 与 `channel_curves()` 都由用例摆。
class FakePipeline final : public IPipeline
{
public:
    PipelineStatus st;
    dva::ui::ChannelCurveSnapshot curves;

    PipelineStatus status() const override { return st; }
    bool select_test_item(int /*test_item_index*/, QString *err) override
    {
        // 假流水线不承载项目语义：如实拒绝（页面会显示"切换失败"，不假绿）。
        if (err != nullptr) {
            *err = QStringLiteral("not_configured");
        }
        return false;
    }
    int active_test_item_index() const override { return -1; }
    bool start(QString *err) override
    {
        Q_UNUSED(err);
        st.assembled = true;
        st.running = true;
        st.session_started = true;
        return true;
    }
    void pause() override { st.running = false; }
    bool resume(QString *err) override
    {
        Q_UNUSED(err);
        st.running = true;
        return true;
    }
    std::pair<int, int> scan_once() override { return { 0, 0 }; }
    dva::application::FileQueryPage files(const dva::application::FileFilter &,
                                          dva::application::FileSortKey, const std::string &,
                                          std::size_t) override
    {
        return {};
    }
    dva::ui::ChannelCurveSnapshot channel_curves() const override { return curves; }
};

dva::ui::ChannelCurveChannel make_channel(const QString &name, const QString &unit)
{
    dva::ui::ChannelCurveChannel ch;
    ch.name = name;
    ch.unit = unit;
    ch.sample_count = 100;
    ch.x = { 0.0, 1.0, 2.0 };
    ch.y = { 0.0, 1.0, 0.0 };
    return ch;
}

} // namespace

int main(int argc, char **argv)
{
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
    QApplication app(argc, argv);
    eApp->init();

    // ======================================================= U4 + U3 未装配
    {
        dva::ui::shell::ShellContext ctx;
        dva::ui::shell::SourceDataPage page(ctx);
        page.refresh();
        check(!page.health_card_visible(), "健康卡存在但不可见（T-UI-021 隐藏）");
        check(page.curve_plot_count() == 0, "未装配：0 张子图（不画假曲线）");
    }

    // ======================================================= U2 装配但尚无解析完成
    {
        FakePipeline pipeline;
        dva::ui::shell::ShellContext ctx;
        ctx.set_pipeline(&pipeline);
        dva::ui::shell::SourceDataPage page(ctx);
        page.refresh();
        check(page.curve_plot_count() == 0, "generation == 0：空态，0 张子图");
    }

    // ======================================================= U1 快照在位
    {
        FakePipeline pipeline;
        pipeline.st.assembled = true;
        pipeline.st.curves_generation = 2;
        pipeline.curves.generation = 2;
        pipeline.curves.display_name = QStringLiteral("a.dxd");
        pipeline.curves.channels.push_back(
                make_channel(QStringLiteral("中减输入水平"), QStringLiteral("g")));
        pipeline.curves.channels.push_back(
                make_channel(QStringLiteral("输入转速"), QStringLiteral("rpm")));

        dva::ui::shell::ShellContext ctx;
        ctx.set_pipeline(&pipeline);
        dva::ui::shell::SourceDataPage page(ctx);
        page.refresh();
        check(page.curve_plot_count() == 2, "2 通道 → 2 张子图（全部通道，无增删交互）",
              std::to_string(page.curve_plot_count()));

        // generation 不变 → 再 refresh() 不重拉快照（500ms 轮询的节流纪律）。
        pipeline.st.curves_generation = 2;
        page.refresh();
        check(page.curve_plot_count() == 2, "generation 不变：刷新后子图数量不变");
    }

    // ======================================================= 最新文件切换（T5 的页面侧）
    {
        FakePipeline pipeline;
        pipeline.st.assembled = true;
        pipeline.st.curves_generation = 1;
        pipeline.curves.generation = 1;
        pipeline.curves.display_name = QStringLiteral("a.dxd");
        pipeline.curves.channels.push_back(
                make_channel(QStringLiteral("CH0"), QStringLiteral("g")));

        dva::ui::shell::ShellContext ctx;
        ctx.set_pipeline(&pipeline);
        dva::ui::shell::SourceDataPage page(ctx);
        page.refresh();
        check(page.curve_plot_count() == 1, "切换前：显示 a.dxd 的曲线");

        // B 解析完成 → generation 前进 → 下一次 refresh() 原子换组。
        pipeline.st.curves_generation = 2;
        pipeline.curves.generation = 2;
        pipeline.curves.display_name = QStringLiteral("b.dxd");
        pipeline.curves.channels.clear();
        pipeline.curves.channels.push_back(
                make_channel(QStringLiteral("CH0"), QStringLiteral("g")));
        pipeline.curves.channels.push_back(
                make_channel(QStringLiteral("输入转速"), QStringLiteral("rpm")));
        page.refresh();
        check(page.curve_plot_count() == 2, "generation 前进后：换到 b.dxd 的全部通道");
    }

    if (g_failures == 0) {
        std::printf("\nP9_CHANNEL_CURVES_UI_PASSED\n");
        return 0;
    }
    std::printf("\nP9_CHANNEL_CURVES_UI_FAILED: %d\n", g_failures);
    return 1;
}
