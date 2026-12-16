// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 源数据页的**唯一入口**：那个"▶ 启动监控"按钮。
//
// ## 为什么要为一行按钮写用例
//
// 整条采集流水线（发现 → 准入 → 复制 → 解析 → 批次）在 `main.cpp` 里装配好之后
// **不会自己启动**——它是用户点这一下才开始的。而这一下之前没有任何用例覆盖：
// `p9.pipeline_host` 验的是 `PipelineHost::start()` 本身，`p9.shell_smoke` 只验
// 页面能建出来。于是"按钮没接线 / 文案没翻转 / 失败不提示"这三种情况全都测不出来，
// 而它们的共同症状是**用户点了没反应**——现场最难查的一类。
//
// ## 断言
//
//   ① 未装配（`ctx.pipeline() == nullptr`）→ 按钮禁用（点了也没用，别假装能点）；
//   ② 装配未运行 → 文案"▶ 启动监控"，点击 → `IPipeline::start()` 被调用一次；
//   ③ `running == true` → 文案"Ⅱ 暂停监控"，点击 → `pause()` 被调用；
//   ④ `start()` 返回 false → 状态栏出现"监控启动失败：<稳定码>"（**不静默**）。

#include "DvaWidgets.h"
#include "Pages.h"
#include "PipelineView.h"
#include "ShellContext.h"
#include "Strings.h"

#include "ElaApplication.h"
#include "ElaPushButton.h"
#include "ElaTableView.h"

#include <QApplication>
#include <QComboBox>
#include <QHeaderView>
#include <QPushButton>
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

/// 脚本化流水线：记录 `start/pause/resume` 调用，`running` 由用例摆。
class FakePipeline final : public IPipeline
{
public:
    PipelineStatus st;
    bool start_ok = true;
    QString start_err = QStringLiteral("directory_unreadable");
    int start_calls = 0;
    int pause_calls = 0;
    int select_calls = 0;
    int selected_index = -1;

    PipelineStatus status() const override { return st; }
    bool select_test_item(int test_item_index, QString *err) override
    {
        // 假流水线接受项目选择（真机行为：未运行时可切换并冻结）。记录下来，
        // 供用例断言"点击启动前确实选过项目"。拒绝路径由 ④ 的 start_ok=false 覆盖。
        ++select_calls;
        selected_index = test_item_index;
        Q_UNUSED(err);
        return true;
    }
    int active_test_item_index() const override { return selected_index; }
    bool start(QString *err) override
    {
        ++start_calls;
        if (!start_ok) {
            if (err != nullptr) {
                *err = start_err;
            }
            return false;
        }
        st.assembled = true;
        st.running = true;
        st.session_started = true;
        return true;
    }
    void pause() override
    {
        ++pause_calls;
        st.running = false;
    }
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
    /// 最近文件表（2026-11-09 反馈）：默认回空、范围由用例摆。
    dva::application::FileQueryPage recent;
    dva::application::FileQueryPage recent_files(std::size_t) override { return recent; }
    /// T-UI-021 接口扩展的连带（本用例只测监控按钮，快照恒空即可）。
    dva::ui::ChannelCurveSnapshot channel_curves() const override { return {}; }

    /// 统计卡数据。用例把它摆成"事故现场的正解"：1 个文件、2 次入队尝试。
    dva::ui::shell::DailyStatsView daily;
    dva::ui::shell::DailyStatsView daily_stats() const override { return daily; }
};

/// 找到页面上那个监控按钮。按文案前缀找，**不按控件下标**：下标会随布局变化漂移，
/// 而文案是用户看得见的东西（改了文案本来就该跟着改用例）。
ElaPushButton *monitor_button(QWidget *page)
{
    for (ElaPushButton *b : page->findChildren<ElaPushButton *>()) {
        if (b->text().contains(QStringLiteral("监控"))) {
            return b;
        }
    }
    return nullptr;
}

/// 注入试验项目条目（设计 D-1：Start 前必须选项目）。**必须在页面构造前调用**：
/// 下拉在构造函数里从 `ctx_.test_items()` 一次性建表，构造后再注入只会得到
/// 一个只有占位项的下拉——这正是本用例第一版 7 条全红的根因。
void inject_test_items(dva::ui::shell::ShellContext &ctx)
{
    std::vector<dva::ui::shell::ShellContext::TestItemEntry> entries;
    dva::ui::shell::ShellContext::TestItemEntry e;
    e.index = 0;
    e.id = QStringLiteral("main_reducer_fatigue");
    e.name = QStringLiteral("主减速器整机疲劳试验");
    entries.push_back(e);
    ctx.set_test_items(std::move(entries));
}

/// 在已建好的下拉里选中第一个真实项目（0 是"请选择…"占位）。
/// 与真实用户操作一致：选项目 → `IPipeline::select_test_item()` → 再点启动。
void pick_test_item(QWidget *page)
{
    if (QComboBox *combo = page->findChild<QComboBox *>()) {
        combo->setCurrentIndex(1);
    }
}

/// 试验项目下拉（页面上唯一的 combo）。
QComboBox *monitor_combo(QWidget *page)
{
    return page->findChild<QComboBox *>();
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
        dva::ui::shell::SourceDataPage page(ctx);
        ElaPushButton *button = monitor_button(&page);
        check(button != nullptr, "未装配：页面上有监控按钮");
        check(button != nullptr && !button->isEnabled(), "未装配：按钮禁用（不假装能点）");
    }

    // ======================================================= ② 启动
    {
        FakePipeline pipeline;
        dva::ui::shell::ShellContext ctx;
        ctx.set_pipeline(&pipeline);
        inject_test_items(ctx);
        dva::ui::shell::SourceDataPage page(ctx);
        QComboBox *combo = monitor_combo(&page);
        ElaPushButton *button = monitor_button(&page);
        // D-1 的**初始态**：下拉可选（用户得能选项目），启动按钮灰（没选就不许启动）。
        check(combo != nullptr && combo->isEnabled(), "未选项目：下拉可选（不能一上来就锁死）");
        check(button != nullptr && !button->isEnabled(), "未选项目：启动按钮置灰");

        pick_test_item(&page);

        check(button != nullptr && button->isEnabled(), "装配后：按钮可点");
        check(combo != nullptr && combo->isEnabled(), "选完项目：下拉仍可切换");
        check(button != nullptr && button->text().contains(QStringLiteral("启动监控")),
              "装配未运行：文案是\"启动监控\"",
              button != nullptr ? button->text().toStdString() : "(没有按钮)");
        check(pipeline.select_calls == 1, "选项目 → IPipeline::select_test_item() 被调用一次",
              std::to_string(pipeline.select_calls));

        if (button != nullptr) {
            button->click();
        }
        check(pipeline.start_calls == 1, "点击 → IPipeline::start() 被调用一次",
              std::to_string(pipeline.start_calls));
        check(button != nullptr && button->text().contains(QStringLiteral("暂停监控")),
              "启动后：文案翻成\"暂停监控\"",
              button != nullptr ? button->text().toStdString() : "(没有按钮)");
        // 监控进行中：快照已冻结，下拉锁死（改项目必须走"暂停 → 换 → 再启动"）。
        check(combo != nullptr && !combo->isEnabled(), "监控中：下拉置灰（快照已冻结）");

        // ③ 再点一次 = 暂停（不是"再启动一次"）
        if (button != nullptr) {
            button->click();
        }
        check(pipeline.pause_calls == 1, "再点一次 → IPipeline::pause() 被调用");
        check(pipeline.start_calls == 1, "暂停不会再调一次 start()");
        check(button != nullptr && button->text().contains(QStringLiteral("恢复监控")),
              "暂停后：文案是\"恢复监控\"（与\"从没启动过\"区分开）",
              button != nullptr ? button->text().toStdString() : "(没有按钮)");
        // 暂停后**必须**能换项目：`session_started` 在暂停后仍为真，早先拿它当锁
        // 会导致暂停后下拉永久灰掉（用户 2026-11-04 报的缺陷）。
        check(combo != nullptr && combo->isEnabled(), "暂停后：下拉重新可用（能换项目）");
    }

    // ======================================================= ④ 启动失败要说出来
    {
        FakePipeline pipeline;
        pipeline.start_ok = false;
        dva::ui::shell::ShellContext ctx;
        ctx.set_pipeline(&pipeline);
        inject_test_items(ctx);
        dva::ui::shell::SourceDataPage page(ctx);
        pick_test_item(&page);

        ElaPushButton *button = monitor_button(&page);
        if (button != nullptr) {
            button->click();
        }
        const QString status = ctx.status_text();
        check(status.contains(QStringLiteral("监控启动失败")), "启动失败：状态栏说明失败",
              status.toStdString());
        check(status.contains(QStringLiteral("directory_unreadable")),
              "启动失败：带稳定错误码（不是\"未知错误\"）", status.toStdString());
        check(button != nullptr && button->text().contains(QStringLiteral("启动监控")),
              "启动失败：文案回到\"启动监控\"（不假装在跑）",
              button != nullptr ? button->text().toStdString() : "(没有按钮)");
    }

    // ======================================================= ⑤ 统计卡口径
    //
    // 三个可证伪的判据，对应事故的第 3、4 步：
    //   ① "今日发现文件"读的是**文件数**，不是 `status().pushed`。
    //      用例故意把 `pushed` 摆成 2、文件数摆成 1——绑错口径就会显示 2；
    //   ② `kUnavailable`（没有可查的来源）显示 `—`，不是 0。
    //      "重启后四张卡全 0"就是这么来的；
    //   ③ 脚注写出统计范围（今日 / 本次运行），用户才不会把"本次"读成"今日"。
    {
        using dva::ui::shell::DailyStatsView;
        using dva::ui::shell::DvaStatCard;

        FakePipeline pipeline;
        pipeline.st.assembled = true;
        pipeline.st.pushed = 2; // 尝试次数：事故里被当成文件数显示
        pipeline.st.parsed = 1;
        pipeline.daily.scope = DailyStatsView::Scope::kSession;
        pipeline.daily.discovered = 1; // 文件数
        pipeline.daily.parsed = 1;
        pipeline.daily.attention = 0;
        pipeline.daily.scope_note = QStringLiteral("本次运行");

        dva::ui::shell::ShellContext ctx;
        ctx.set_pipeline(&pipeline);
        inject_test_items(ctx);
        dva::ui::shell::SourceDataPage page(ctx);

        auto *discovered = page.findChild<DvaStatCard *>(QStringLiteral("stat_discovered"));
        auto *parsed = page.findChild<DvaStatCard *>(QStringLiteral("stat_parsed"));
        check(discovered != nullptr, "cards: 有「今日发现文件」卡（按对象名找）");
        check(parsed != nullptr, "cards: 有「解析完成」卡");
        if (discovered != nullptr) {
            check(discovered->valueText() == QStringLiteral("1"),
                  "cards: 发现数 = 文件数 1（不是入队尝试次数 2）",
                  discovered->valueText().toStdString());
        }
        if (parsed != nullptr) {
            check(parsed->valueText() == QStringLiteral("1"), "cards: 解析完成 = 1",
                  parsed->valueText().toStdString());
        }

        // 没有可查的来源 → `—`（不是 0）。
        pipeline.daily = DailyStatsView{};
        page.refresh();
        if (discovered != nullptr) {
            check(discovered->valueText() == QString::fromUtf8("—"),
                  "cards: 没有来源时显示 —（不是 0）", discovered->valueText().toStdString());
        }

        // 持久域：范围说明必须如实说"今日"。
        pipeline.daily.scope = DailyStatsView::Scope::kToday;
        pipeline.daily.discovered = 3;
        pipeline.daily.scope_note = QStringLiteral("今日 00:00 起（跨重启）");
        page.refresh();
        if (discovered != nullptr) {
            check(discovered->valueText() == QStringLiteral("3"), "cards: 今日口径的发现数",
                  discovered->valueText().toStdString());
        }
    }

    // =========================================== ⑥ 最近文件表（2026-11-09 反馈）
    //
    // 三件事都是**用户看得见的**，且都可以在"没接好"时静默退化：
    //   ① 范围标签：持久域可用写"今日"，否则写"仅本次运行"——写死一个就是撒谎；
    //   ② 文件/项目两列要吃掉剩余宽度（窄列会把名字截断成"看不出是哪个文件"）；
    //   ③ "详情"按钮固定尺寸并居中（拉伸填满整格时，它看起来像一条分隔条）。
    {
        FakePipeline pipe;
        dva::application::FileRow row;
        row.id = "v1|/d/a.dxd|1|1";
        row.display_name = "a_很长很长的文件名_副减速器干运转试验.dxd";
        row.path = "/d/a.dxd";
        row.test_item_name = "主减速器翻修间隔期试验";
        row.test_item_index = 0;
        row.parse_state = dva::application::FileParseState::kParsed;
        row.archive_state = dva::application::FileArchiveState::kArchived;
        row.discovered_at_unix_ns = 1767000000LL * 1000000000LL;
        row.bytes = 104 * 1024 * 1024;
        pipe.recent.rows.push_back(row);

        dva::ui::shell::ShellContext ctx;
        ctx.set_pipeline(&pipe);
        inject_test_items(ctx);
        dva::ui::shell::SourceDataPage page(ctx);
        page.refresh();

        using dva::ui::shell::DvaTag;
        DvaTag *scope_tag = nullptr;
        for (DvaTag *tag : page.findChildren<DvaTag *>()) {
            if (tag->text() == QStringLiteral("今日 00:00 起")
                || tag->text() == QStringLiteral("仅本次运行")) {
                scope_tag = tag;
            }
        }
        check(scope_tag != nullptr, "recent: 表头有范围标签");
        check(scope_tag != nullptr && scope_tag->text() == QStringLiteral("仅本次运行"),
              "recent: 会话域时标签写「仅本次运行」",
              scope_tag != nullptr ? scope_tag->text().toStdString() : "(缺)");

        pipe.recent.scope = dva::application::QueryScope::kPersistent;
        page.refresh();
        check(scope_tag != nullptr && scope_tag->text() == QStringLiteral("今日 00:00 起"),
              "recent: 持久域时标签改写成「今日 00:00 起」（跟着数据走，不是构造时写死）",
              scope_tag != nullptr ? scope_tag->text().toStdString() : "(缺)");

        auto *table = page.findChild<ElaTableView *>();
        check(table != nullptr, "recent: 表格在位");
        if (table != nullptr) {
            QHeaderView *header = table->horizontalHeader();
            check(header->sectionResizeMode(0) == QHeaderView::Stretch,
                  "recent: 文件列吃剩余宽度（Stretch）");
            check(header->sectionResizeMode(1) == QHeaderView::Stretch,
                  "recent: 项目列吃剩余宽度（Stretch）");
            check(header->sectionResizeMode(6) == QHeaderView::Fixed,
                  "recent: 在线分析列固定宽度（不被拉伸）");
            check(!header->stretchLastSection(),
                  "recent: 不再 stretchLastSection（否则按钮列会被撑满）");
        }

        // 详情按钮：固定 80×28、且**不是**表格的直接子控件（套了居中容器）。
        ElaPushButton *detail = nullptr;
        for (ElaPushButton *b : page.findChildren<ElaPushButton *>()) {
            if (b->text() == QString::fromUtf8(dva::ui::shell::str::kBtnDetail)) {
                detail = b;
            }
        }
        check(detail != nullptr, "recent: 已解析行有详情按钮");
        if (detail != nullptr) {
            check(detail->width() == 72 && detail->height() == 28,
                  "recent: 详情按钮是固定尺寸（不是铺满整格）",
                  std::to_string(detail->width()) + "x" + std::to_string(detail->height()));
            check(detail->parentWidget() != table,
                  "recent: 详情按钮套了居中容器（直接 setIndexWidget 会铺满单元格）");
        }
    }

    if (g_failures == 0) {
        std::printf("\nP9_SOURCE_MONITOR_PASSED\n");
        return 0;
    }
    std::printf("\nP9_SOURCE_MONITOR_FAILED: %d\n", g_failures);
    return 1;
}
