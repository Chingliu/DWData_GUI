// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 离线分析页「浏览文件…」的起始目录：浏览定位到"本地数据文件夹"
//
// ## 这条用例防什么
//
//   * 点「浏览文件…」时对话框每次落在"上一次去过的目录"——用户要求它**固定
//     落到系统设置里配置的「本地数据文件夹」**，否则离线分析没法优先从已有
//     实验项目的归档里挑文件；
//   * 目录未配置（空）或配置的目录**不存在**时把坏路径丢给对话框——回退到
//     Qt 默认行为（空起始目录），不能崩、不能弹到盘根之外的地方；
//   * 注入接缝被删（直接调 QFileDialog）——模态对话框在 offscreen 下挂死。
//
// ## 为什么注入文件选择器
//
// 同 `settings_data_card.cpp` 的理由：原生/模态文件对话框在 offscreen CI 上
// 弹不出来也没法点。`OfflinePage::set_file_picker()` 把这一层**外部边界**换成
// 脚本化实现，于是"点按钮 → 记录起始目录"是可证伪的行为。
//
// ## DVA_MUTATION（改哪一行会红）
//
//   * 起始目录改回 `QString()`（跟随 Qt 记忆目录）→ ①②红；
//   * 删掉 `QFileInfo::isDir` 判存 → ③红；
//   * 删掉读 `settings_panel()->view().data_local_dir` → ①红（②仍然绿，所以
//     ①②必须同时看：②防的是"未配置时坏路径/崩溃"，不是重复断言）。

#include "OfflinePage.h"
#include "ShellContext.h"
#include "Strings.h"

#include <ElaApplication.h>
#include <ElaPushButton.h>
#include <ElaComboBox.h>

#include <QApplication>
#include <QLabel>
#include <QTemporaryDir>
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

/// 脚本化文件选择器：记录起始目录，返回预设结果（可设为"取消"= 空串）。
QString scripted_picker(QWidget *, const QString &caption, const QString &start)
{
    ++g_pick.calls;
    g_pick.caption = caption;
    g_pick.start = start;
    return g_pick.result;
}

/// 只为喂 `ShellContext::settings_panel()`：视图原样返回，动作全不执行。
class StubSettingsPanel final : public dva::ui::shell::ISettingsPanel
{
public:
    dva::ui::shell::SettingsView view_val;
    dva::ui::shell::SettingsView view() const override { return view_val; }
    bool apply(const dva::ui::shell::SettingsView &, QString *,
               QStringList * = nullptr) override
    {
        return false;
    }
    QString probe(const QString &, bool *ok) override
    {
        if (ok != nullptr) {
            *ok = false;
        }
        return QString();
    }
};

} // namespace

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    ElaApplication::getInstance()->init();

    dva::ui::shell::OfflinePage::set_file_picker(&scripted_picker);

    dva::ui::shell::ShellContext ctx;
    StubSettingsPanel panel;
    ctx.set_settings_panel(&panel);
    // 浏览按钮要选中试验项目才可用（设计 §9）：喂一个项目并选中它。
    ctx.set_test_items({ { 0, QStringLiteral("item-0"), QStringLiteral("试验 A") } });

    dva::ui::shell::OfflinePage page(ctx);
    auto *combo = page.findChild<ElaComboBox *>();
    check(combo != nullptr, "setup: 应能找到试验项目下拉");
    if (combo == nullptr) {
        std::printf("P9_OFFLINE_BROWSE_START_DIR_FAIL (%d)\n", g_failures);
        return 1;
    }
    combo->setCurrentIndex(1); // 0 = "请选择试验项目"占位；1 = 试验 A
    auto *browse = page.findChild<ElaPushButton *>();
    check(browse != nullptr && browse->isEnabled(), "setup: 选中项目后浏览按钮应可用");

    // ---- ① 配置了本地数据文件夹且目录存在：起始目录 == 配置值 --------------
    {
        QTemporaryDir tmp;
        check(tmp.isValid(), "setup: 临时目录应可用");
        const QString configured = QDir(tmp.path()).absoluteFilePath(QStringLiteral("data"));
        if (!QDir().mkpath(configured)) {
            check(false, "setup: 临时配置目录应能创建");
            std::printf("P9_OFFLINE_BROWSE_START_DIR_FAIL (%d)\n", g_failures);
            return 1;
        }
        panel.view_val.data_local_dir = configured;
        g_pick = Pick{};
        browse->click();
        check(g_pick.calls == 1, "① 点击应调用一次文件选择");
        check(g_pick.start == configured, "① 起始目录应为设置页配置的「本地数据文件夹」");
        check(g_pick.caption.contains(QString::fromUtf8(dva::ui::shell::str::kBrowseFile)),
              "① 对话框标题应为「浏览文件…」");
    }

    // ---- ② 未配置（空）：起始目录为空，交给 Qt 自己记 ---------------------
    {
        panel.view_val.data_local_dir = QString();
        g_pick = Pick{};
        browse->click();
        check(g_pick.calls == 1, "② 点击应调用一次文件选择");
        check(g_pick.start.isEmpty(), "② 未配置时起始目录应为空（不猜）");
    }

    // ---- ③ 配置了但目录不存在：同样回退为空，不把坏路径丢给对话框 ---------
    {
        panel.view_val.data_local_dir = QStringLiteral("Q:/no/such/dir/definitely-missing");
        g_pick = Pick{};
        browse->click();
        check(g_pick.calls == 1, "③ 点击应调用一次文件选择");
        check(g_pick.start.isEmpty(), "③ 目录不存在时起始目录应回退为空");
    }

    // ---- ④ 接缝后面仍是"选中 → 载入"链：picker 返回的路径进 load_file -----
    // 工作流未装配（nullptr），载入应走 D-14 第一态提示，而不是悄悄吞掉。
    {
        panel.view_val.data_local_dir = QString();
        g_pick = Pick{};
        g_pick.result = QStringLiteral("Z:/fake/sample.dxd");
        browse->click();
        bool not_assembled = false;
        const auto labels = page.findChildren<QLabel *>();
        for (auto *label : labels) {
            if (label->text() == QString::fromUtf8(dva::ui::shell::str::kServiceNotAssembled)) {
                not_assembled = true;
            }
        }
        check(not_assembled, "④ 选中路径应流入 load_file（未装配 → 服务未装配提示）");
    }

    dva::ui::shell::OfflinePage::set_file_picker(nullptr);
    if (g_failures != 0) {
        std::printf("P9_OFFLINE_BROWSE_START_DIR_FAIL (%d)\n", g_failures);
        return 1;
    }
    std::printf("P9_OFFLINE_BROWSE_START_DIR_OK\n");
    return 0;
}
