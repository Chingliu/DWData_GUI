// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 系统设置页「数据接入」卡片：标题 + 三个目录浏览按钮。
//
// ## 这条用例防什么
//
//   * 标题被写成"数据接入（迁移自原系统…）"，或者只是"界面上有数据接入四个字"
//     ——判据读的是**标题标签的完整文本**，多一个括号都算红；
//   * 三个目录项还挂着"重启后生效"标签、按钮只是个摆设（没接对话框）；
//   * 三个按钮接错输入框（都回填到第一个）、或点"取消"把原有路径清空。
//
// ## 为什么注入目录选择器
//
// 原生/模态目录对话框在 offscreen CI 上弹不出来也没法点，用例会挂死或假绿。
// `SettingsPage::set_directory_picker()` 把这一层**外部边界**换成脚本化实现，
// 于是"点按钮 → 选目录 → 路径回填"是可证伪的行为，不是"界面上有个按钮"。
//
// ## DVA_MUTATION（改哪一行会红）
//
//   * 把 DvaCard 标题加回括号说明 → ① 红；
//   * 把 add_dir 换回 field_tag(kTagRestart) → ② 红；
//   * 把三个 connect 都指向 source_dir_ → ③ 红；
//   * 删掉 `if (!dir.isEmpty())` 的判空 → ④ 红（取消时路径被清空）。

#include "SettingsPage.h"
#include "ShellContext.h"

#include <ElaApplication.h>
#include <ElaPushButton.h>

#include <QApplication>
#include <QComboBox>
#include <QLabel>
#include <QLineEdit>
#include <QSpinBox>
#include <QString>
#include <QWidget>

#include <cstdio>
#include <string>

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

struct Pick
{
    int calls = 0;
    QString caption;
    QString start;
    QString result;
};

Pick g_pick;

QString scripted_picker(QWidget *, const QString &caption, const QString &start)
{
    ++g_pick.calls;
    g_pick.caption = caption;
    g_pick.start = start;
    return g_pick.result;
}

int count_label(const QWidget &root, const QString &text)
{
    int n = 0;
    const auto labels = root.findChildren<QLabel *>();
    for (auto *label : labels) {
        if (label->text() == text) {
            ++n;
        }
    }
    return n;
}

} // namespace

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    ElaApplication::getInstance()->init();

    dva::ui::shell::SettingsPage::set_directory_picker(&scripted_picker);

    dva::ui::shell::ShellContext ctx;
    dva::ui::shell::SettingsPage page(ctx);

    // ---- ① 卡片标题：恰好是「数据接入」，不带说明性括号 -------------------
    {
        bool exact = false;
        bool with_note = false;
        const auto labels = page.findChildren<QLabel *>();
        for (auto *label : labels) {
            const QString text = label->text();
            if (text == QStringLiteral("数据接入")) {
                exact = true;
            }
            if (text.contains(QStringLiteral("数据接入（"))
                || text.contains(QStringLiteral("迁移自原系统"))) {
                with_note = true;
            }
        }
        check(exact, "title: 标题标签应为「数据接入」");
        check(!with_note, "title: 标题不得残留括号及内部说明");
    }

    // ---- ② 三个目录项不再挂"重启后生效"；后 4 项的标签仍在 --------------
    check(count_label(page, QStringLiteral("重启后生效")) == 0,
          "tag: 三个目录项不应再挂「重启后生效」标签");
    check(count_label(page, QStringLiteral("本版不生效")) == 4, "tag: 后 4 项仍标注「本版不生效」");

    // ---- ③④ 三个浏览按钮：真点击 → 路径回填到各自的输入框 ---------------
    struct Row
    {
        const char *edit_name;
        const char *button_name;
        const char *caption_hint;
    };
    const Row rows[] = {
        { "data_source_dir", "data_source_dir_browse", "源数据文件夹" },
        { "data_local_dir", "data_local_dir_browse", "本地数据文件夹" },
        { "data_result_dir", "data_result_dir_browse", "本地结果文件夹" },
    };

    QString chosen[3];
    for (std::size_t i = 0; i < 3; ++i) {
        const Row &row = rows[i];
        const std::string tag = std::string("browse[") + std::to_string(i) + "] ";

        auto *edit = page.findChild<QLineEdit *>(QString::fromUtf8(row.edit_name));
        auto *button = page.findChild<ElaPushButton *>(QString::fromUtf8(row.button_name));
        check(edit != nullptr, (tag + "应能找到目录输入框").c_str());
        check(button != nullptr, (tag + "应能找到「浏览…」按钮").c_str());
        if (edit == nullptr || button == nullptr) {
            continue;
        }
        check(button->isEnabled() && button->text().contains(QStringLiteral("浏览")),
              (tag + "按钮应可点击且标注「浏览」").c_str());

        // 起始目录必须是输入框当前值（对话框从现有路径打开）。
        const QString before = QStringLiteral("D:/config/dir_%1").arg(i);
        edit->setText(before);
        chosen[i] = QStringLiteral("D:/picked/dir_%1").arg(i);
        g_pick = Pick{};
        g_pick.result = chosen[i];
        button->click();

        check(g_pick.calls == 1, (tag + "点击应调用一次目录选择").c_str());
        check(g_pick.start == before, (tag + "目录选择应从输入框当前路径开始").c_str());
        check(g_pick.caption.contains(QString::fromUtf8(row.caption_hint)),
              (tag + "对话框标题应说明选的是哪个目录").c_str());
        check(edit->text() == chosen[i], (tag + "选中的目录应回填到输入框").c_str());

        // 取消（空串）不能把已配置的路径清掉。
        g_pick = Pick{};
        button->click();
        check(edit->text() == chosen[i], (tag + "取消选择不应清空原路径").c_str());
    }

    // 三个按钮各写各的：把全部点击跑完之后再核一次，防止"都接到第一个"。
    for (std::size_t i = 0; i < 3; ++i) {
        auto *edit = page.findChild<QLineEdit *>(QString::fromUtf8(rows[i].edit_name));
        const std::string tag = std::string("isolate[") + std::to_string(i) + "] ";
        check(edit != nullptr && edit->text() == chosen[i],
              (tag + "三个按钮应各自回填自己的输入框").c_str());
    }

    // ---- 监控启动策略（2026-11-06 事故：策略写死在代码里、界面上没有开关）----
    //
    // 判据不是"界面上有个下拉框"，而是三件可证伪的事：
    //   ① 两个选项的**配置值**必须是 only_new / backfill（拼错就等于"配了不生效"）；
    //   ② 默认选中 only_new（ADR-P5-J，不能因为界面上有回补就默认回补）；
    //   ③ 回补天数只在 backfill 下可编辑（否则"天"这个单位挂在只新文件上误导）。
    {
        auto *policy = page.findChild<QComboBox *>(QStringLiteral("data_start_policy"));
        check(policy != nullptr, "policy: 应有「监控启动策略」下拉框");
        if (policy != nullptr) {
            check(policy->count() == 2, "policy: 恰好两个选项（只新文件 / 回补历史）");
            check(policy->itemData(0).toString() == QStringLiteral("only_new"),
                  "policy: 第一个选项的配置值是 only_new");
            check(policy->itemData(1).toString() == QStringLiteral("backfill"),
                  "policy: 第二个选项的配置值是 backfill");
            check(policy->currentData().toString() == QStringLiteral("only_new"),
                  "policy: 默认选中只新文件（ADR-P5-J）");
        }
        auto *days = page.findChild<QSpinBox *>(QStringLiteral("data_backfill_days"));
        check(days != nullptr, "policy: 应有回补天数输入框");
        if (days != nullptr) {
            check(!days->isEnabled(), "policy: 只新文件策略下回补天数不可编辑");
            check(days->specialValueText() == QStringLiteral("不限"),
                  "policy: 0 天显示为「不限」（不是「0 天」）");
            if (policy != nullptr) {
                const int backfill = policy->findData(QStringLiteral("backfill"));
                policy->setCurrentIndex(backfill);
                check(days->isEnabled(), "policy: 切到回补历史后天数可编辑");
            }
        }
    }

    dva::ui::shell::SettingsPage::set_directory_picker(nullptr);
    if (g_failures != 0) {
        std::printf("P9_SETTINGS_DATA_CARD_FAIL (%d)\n", g_failures);
        return 1;
    }
    std::printf("P9_SETTINGS_DATA_CARD_OK\n");
    return 0;
}
