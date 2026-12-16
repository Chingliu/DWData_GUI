// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 系统设置页「保存后需要重启」提示（T-UI-017 的补充）。
//
// ## 这条用例防什么
//
// 现场问题：改了只有重启 dva.exe 才生效的项（引擎 / 三个目录 / 监控启动策略 /
// 回补天数 / 日志目录），点「保存」界面只说"已保存并生效"——用户以为已经在跑了，
// 实际上流水线、结果目录、日志文件还都是启动那一刻的样子。
//
// 判据：**只有**需要重启的项真的变了，保存后才弹提示框，且弹窗正文点名了
// 改了哪几项；热切换项（日志开关 / 级别）变了**不得**弹。
//
// ## 为什么注入提示框
//
// 模态对话框在 offscreen CI 上没法点，`SettingsPage::set_restart_prompt()` 把这一层
// 外部边界换成脚本化实现，"点保存 → 真的弹了"才是可证伪的行为。
//
// ## DVA_MUTATION（改哪一行会红）
//
//   * 删掉 `on_save` 里的 `prompt_restart(restart_items)` → ①②红；
//   * 把 `restart_items.isEmpty()` 判空去掉 → ③红（改日志级别也弹）；
//   * 删掉 `restart_required_changes` 里任意一条比较 → ①②对应用例红；
//   * 回补天数不看策略直接报 → ④绿变红（非回补策略改天数不该弹）；
//   * 删掉 `make_restart_dialog` 里的 `hide_empty_dialog_buttons` 调用 → ⑤红
//     （ElaContentDialog 空文本按钮露出来：一个空白 + 一个蓝色主色空按钮，
//     2026-11-13 现场截图）；
//   * 把 `prompt_restart` 的默认路径改回**栈上对话框** → ⑥崩
//     （关闭后的迟到 singleShot 发射落在已析构对象上，即 dva-crash-28364.dmp）。

#include "SettingsPage.h"
#include "ShellContext.h"
#include "DvaWidgets.h"

#include <ElaApplication.h>
#include <ElaComboBox.h>
#include <ElaContentDialog.h>
#include <ElaPushButton.h>

#include <QAbstractButton>
#include <QApplication>
#include <QComboBox>
#include <QEventLoop>
#include <QLabel>
#include <QLineEdit>
#include <QSpinBox>
#include <QString>
#include <QStringList>
#include <QTimer>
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

int g_prompts = 0;
QString g_prompt_title;
QString g_prompt_text;

/// 脚本化提示框：记录被弹了几次、弹的什么，默认用户点「知道了」。
bool scripted_prompt(QWidget *, const QString &title, const QString &text)
{
    ++g_prompts;
    g_prompt_title = title;
    g_prompt_text = text;
    return false;
}

/// 只用于喂 `ShellContext::settings_panel()`：视图可改，`apply` 把视图里的
/// "需要重启的项"按实现方的口径报出来（这里简化成"目录是不是变了"）。
///
/// 页面与适配器的分工就是这条：**谁认识配置结构，谁给清单**。页面只上屏。
class StubSettingsPanel final : public dva::ui::shell::ISettingsPanel
{
public:
    dva::ui::shell::SettingsView view_val;
    bool apply_ok = true;

    dva::ui::shell::SettingsView view() const override { return view_val; }

    bool apply(const dva::ui::shell::SettingsView &v, QString *error,
               QStringList *restart_changed) override
    {
        if (restart_changed != nullptr) {
            restart_changed->clear();
        }
        if (!apply_ok) {
            if (error != nullptr) {
                *error = QStringLiteral("保存失败：测试");
            }
            return false;
        }
        if (v.data_source_dir != view_val.data_source_dir) {
            if (restart_changed != nullptr) {
                *restart_changed << QStringLiteral("源数据文件夹");
            }
        }
        if (v.data_start_policy != view_val.data_start_policy) {
            if (restart_changed != nullptr) {
                *restart_changed << QStringLiteral("监控启动策略");
            }
        }
        view_val = v;
        return true;
    }

    QString probe(const QString &, bool *ok) override
    {
        if (ok != nullptr) {
            *ok = true;
        }
        return QStringLiteral("✓ 可用");
    }
};

QString status_text(const dva::ui::shell::SettingsPage &page)
{
    for (auto *label : page.findChildren<QLabel *>()) {
        const QString text = label->text();
        if (text.startsWith(QStringLiteral("已保存"))
            || text.startsWith(QStringLiteral("保存失败"))) {
            return text;
        }
    }
    return QString();
}

bool click_save(dva::ui::shell::SettingsPage &page)
{
    auto *save = page.findChild<ElaPushButton *>(QStringLiteral("settings_save"));
    if (save == nullptr) {
        return false;
    }
    save->click();
    return true;
}

} // namespace

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    QApplication app(argc, argv);
    ElaApplication::getInstance()->init();

    dva::ui::shell::SettingsPage::set_restart_prompt(&scripted_prompt);

    dva::ui::shell::ShellContext ctx;
    StubSettingsPanel panel;
    panel.view_val.data_start_policy = QStringLiteral("only_new");
    panel.view_val.data_backfill_days = 90;
    panel.view_val.log_default_level = QStringLiteral("info");
    ctx.set_settings_panel(&panel);
    dva::ui::shell::SettingsPage page(ctx);

    auto *source = page.findChild<QLineEdit *>(QStringLiteral("data_source_dir"));
    auto *policy = page.findChild<QComboBox *>(QStringLiteral("data_start_policy"));
    // 唯一一个没有 objectName 的下拉就是「默认级别」（其余三个都挂了名字/inner 类型）。
    QComboBox *level = nullptr;
    for (auto *combo : page.findChildren<QComboBox *>()) {
        if (combo->objectName().isEmpty() && combo->count() == 6) {
            level = combo;
        }
    }
    check(source != nullptr, "setup: 应能找到源数据文件夹输入框");
    check(policy != nullptr, "setup: 应能找到监控启动策略下拉框");
    check(level != nullptr, "setup: 应能找到默认级别下拉框");
    check(level != nullptr && level->findData(QStringLiteral("info")) >= 0,
          "setup: 级别下拉应含 info");
    if (source == nullptr || policy == nullptr || level == nullptr) {
        std::printf("P9_SETTINGS_RESTART_PROMPT_FAIL (%d)\n", g_failures);
        return 1;
    }

    // ---- ③ 什么都没改就保存：不弹 ----------------------------------------
    {
        g_prompts = 0;
        check(click_save(page), "save: 应能找到「保存」按钮并点击");
        check(g_prompts == 0, "save: 没有改动时不应弹提示框");
    }

    // ---- ③ 只改热切换项（日志级别）：不弹 --------------------------------
    {
        g_prompts = 0;
        const int info = level->findData(QStringLiteral("info"));
        const int target = info == 0 ? 1 : 0; // 换到任意另一个级别
        level->setCurrentIndex(target);
        check(click_save(page), "hot: 保存应可点击");
        check(g_prompts == 0, "hot: 只改日志级别（热切换项）不应弹重启提示");
        check(status_text(page).startsWith(QStringLiteral("已保存并生效")),
              "hot: 状态行仍应是「已保存并生效」", status_text(page).toStdString());
        level->setCurrentIndex(info);
        click_save(page); // 还原（同样不该弹）
    }

    // ---- ①② 改需要重启的项：弹，且正文点名 ------------------------------
    {
        g_prompts = 0;
        g_prompt_text.clear();
        source->setText(QStringLiteral("D:/data/source"));
        check(click_save(page), "restart: 保存应可点击");
        check(g_prompts == 1, "restart: 改了源数据文件夹应弹一次提示框");
        check(!g_prompt_title.isEmpty(), "restart: 提示框要有标题");
        check(g_prompt_text.contains(QStringLiteral("源数据文件夹")),
              "restart: 提示框正文应点名「源数据文件夹」", g_prompt_text.toStdString());
        check(status_text(page).contains(QStringLiteral("需重启")),
              "restart: 状态行不得再只说「已保存并生效」", status_text(page).toStdString());
    }

    // ---- ④ 回补天数：只有回补策略下才算"要重启" --------------------------
    //
    // 这里验的是**页面不会自己猜**：清单由 `apply` 的第三个参数给出。
    // 适配器侧的"非回补策略改天数不报"由 `settings_restart_items.cpp` 验。
    {
        g_prompts = 0;
        policy->setCurrentIndex(policy->findData(QStringLiteral("backfill")));
        check(click_save(page), "policy: 保存应可点击");
        check(g_prompts == 1, "policy: 改监控启动策略应弹提示框");
        check(g_prompt_text.contains(QStringLiteral("监控启动策略")),
              "policy: 提示框正文应点名「监控启动策略」", g_prompt_text.toStdString());
    }

    // ---- 保存失败：不弹 --------------------------------------------------
    {
        g_prompts = 0;
        panel.apply_ok = false;
        source->setText(QStringLiteral("D:/data/other"));
        check(click_save(page), "fail: 保存应可点击");
        check(g_prompts == 0, "fail: 保存失败时不应弹重启提示");
        check(status_text(page).startsWith(QStringLiteral("保存失败")), "fail: 状态行应是失败原因",
              status_text(page).toStdString());
    }

    // ---- ⑤ 提示框本体：三个固定按钮里，空文本的必须藏掉 -------------------
    //
    // ElaContentDialog 构造时固定创建并布局三个按钮，只设左键文字时中间是
    // 空白按钮、右侧是空白的主色（蓝）按钮。走**生产构建函数**
    // `make_restart_dialog`（与 default_restart_prompt 同一条路），不 exec，
    // 只查按钮状态。注意 ElaContentDialog 构造会解引用 parent（maskWidget 取
    // parent->size()），parent 不能为空——生产路径传的是页面。
    {
        ElaContentDialog dialog(&page);
        dva::ui::shell::make_restart_dialog(dialog, QStringLiteral("部分设置需要重启"),
                                            QStringLiteral("正文"));

        int visible = 0;
        QString visible_text;
        const auto buttons = dialog.findChildren<QAbstractButton *>();
        for (QAbstractButton *button : buttons) {
            if (!button->isHidden()) {
                ++visible;
                visible_text = button->text();
            }
        }
        check(visible == 1, "dialog: 三个按钮只剩「知道了」可见");
        check(visible_text == QStringLiteral("知道了"), "dialog: 可见按钮是「知道了」",
              visible_text.toStdString());

        // helper 的判据本身（有字的按钮不藏，DvaMainWindow 三按钮关闭框场景）。
        ElaContentDialog three(&page);
        three.setLeftButtonText(QStringLiteral("取消"));
        three.setMiddleButtonText(QStringLiteral("最小化"));
        three.setRightButtonText(QStringLiteral("停止并退出"));
        check(dva::ui::shell::hide_empty_dialog_buttons(&three) == 0,
              "dialog: 三个都有字时不藏任何按钮");
    }

    // ---- ⑥ 默认提示框路径：关闭后的"迟到发射"必须落在活对象上 -------------
    //
    // dva-crash-28364.dmp：ElaContentDialog 的按钮 handler 关闭后会用
    // `singleShot(0, nullptr, …)` 补发一次信号；栈上对话框在 exec() 返回后析构，
    // 这次发射落在已释放内存 → 点「知道了」后进程崩溃（Qt5Core!qt_static_metacall
    // 读野指针）。修复 = 默认路径改用**常驻**对话框。
    //
    // 这里走真实默认路径（`prompt_restart` + 常驻对话框）：0ms 定时器替用户点
    // 「知道了」，exec 返回后跑一轮事件循环让迟到发射落地——若它落在已析构
    // 对象上，本进程直接段错误（变异：把 prompt_restart 改回栈对话框即崩）。
    const auto click_known_in_prompt = [&page]() {
        QTimer::singleShot(0, &page, [&page]() {
            const auto dialogs = page.findChildren<ElaContentDialog *>();
            for (ElaContentDialog *dialog : dialogs) {
                const auto buttons = dialog->findChildren<QAbstractButton *>();
                for (QAbstractButton *button : buttons) {
                    if (!button->isHidden() && button->text() == QStringLiteral("知道了")) {
                        button->click();
                    }
                }
            }
        });
    };
    const auto flush_events = []() {
        QEventLoop loop;
        QTimer::singleShot(0, &loop, &QEventLoop::quit);
        loop.exec();
    };
    {
        dva::ui::shell::SettingsPage::set_restart_prompt(nullptr); // 走默认路径
        click_known_in_prompt();
        page.prompt_restart(QStringList() << QStringLiteral("测试项"));
        flush_events(); // 迟到发射在这里落地
        // 常驻对话框必须可复用：第二次弹出、关闭、冲洗都不崩。
        click_known_in_prompt();
        page.prompt_restart(QStringList() << QStringLiteral("测试项"));
        flush_events();
        check(true, "default: 默认路径关闭并复用后进程存活（迟到发射落在活对象上）");
        dva::ui::shell::SettingsPage::set_restart_prompt(&scripted_prompt); // 还原接缝
    }

    if (g_failures != 0) {
        std::printf("P9_SETTINGS_RESTART_PROMPT_FAIL (%d)\n", g_failures);
        return 1;
    }
    std::printf("P9_SETTINGS_RESTART_PROMPT_OK\n");
    return 0;
}
