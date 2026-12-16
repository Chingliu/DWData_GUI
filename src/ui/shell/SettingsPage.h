// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 系统设置页（T-UI-017，设计 §3.9）。**本版只有离线分析真生效**：
// 引擎选择写 `engine.default`，离线分析（`kOffline`）走它；`scopes.online`/`ops`
// 在 schema 里已存在但界面不渲染——将来在线接线时只改这一页，不动配置格式。
//
// 页面纪律（沿用 P9 D-10/D-11）：
//   * 没有消费者的配置项**必须标出来**（"本版不生效"），不能让用户以为配了就有效；
//   * 状态行只显示**引擎自己说的**内容（探针原文），不自己编"可用/不可用"。

#pragma once

#include "DvaPageBase.h"
#include "SettingsPanel.h"

#include <QStringList>

class QLineEdit;
class QLabel;
class ElaContentDialog;
class QComboBox;
class QSpinBox;
class ElaLineEdit;
class ElaPushButton;
class ElaRadioButton;
class ElaInteractiveCard;

namespace dva {
namespace ui {
namespace shell {

class SettingsPage final : public DvaPageBase
{
    Q_OBJECT
public:
    explicit SettingsPage(ShellContext &ctx, QWidget *parent = nullptr);

    /// 从 `ISettingsPanel` 重新读一遍（进入页面时调用）。
    void refresh();

    /// 只刷新用户卡（不动配置项）。
    ///
    /// 登录发生在主窗口构造**之后**（§9.3 的顺序），而设置页在构造时就建好了，
    /// 那时 `ctx.user_session()` 还是空的。所以登录完成后必须有人调这个方法，
    /// 否则用户看到的是"本次运行没有装配账号会话"。
    void refresh_user_info();

    // ---- 用户卡（P7-B3）测试断言用 ----
    /// 卡片的标题（当前用户的显示名；未登录时为"未登录"）。
    QString user_card_title() const;
    /// 卡片的副标题（`用户名 · 角色`；未登录时说明如何登录）。
    QString user_card_subtitle() const;

    /// 目录选择函数：点"浏览…"按钮时由它给出路径。
    ///
    /// 默认走 `QFileDialog::getExistingDirectory`；`nullptr` 恢复默认。
    /// 这是一个**测试接缝**：原生模态对话框在 offscreen/CI 上既弹不出来也没法点，
    /// 只有把这一层边界换掉，"点按钮真的把路径写回输入框"才是可证伪的判据。
    using DirectoryPicker = QString (*)(QWidget *parent, const QString &caption,
                                        const QString &start_dir);
    static void set_directory_picker(DirectoryPicker picker);

    /// "保存后需要重启"提示框的弹出函数：标题、正文由页面给出，返回用户是否点了「立即重启」。
    ///
    /// 与 `DirectoryPicker` 同理是**测试接缝**：模态框在 offscreen/CI 上没法点，
    /// 换掉这一层之后"改了要重启的设置 → 点了保存 → 真的弹提示"才是可证伪的。
    /// `nullptr` 恢复默认（常驻的 `ElaContentDialog`，见 `prompt_restart`）。
    using RestartPrompt = bool (*)(QWidget *parent, const QString &title, const QString &text);
    static void set_restart_prompt(RestartPrompt prompt);

    /// 弹"需要重启"提示框（默认路径：常驻对话框 + 模态执行）。
    ///
    /// **公开给探针用**：模态 exec 在 offscreen/CI 里无法自然触发，测试靠
    /// 0ms 定时器替用户点「知道了」再走这条路，以验证关闭后的"迟到发射"
    /// 落在活对象上（dva-crash-28364.dmp 的教训）。
    void prompt_restart(const QStringList &items);

protected:
    void showEvent(QShowEvent *event) override;

private:
    QWidget *build_user_card();
    QWidget *build_engine_card();
    QWidget *build_data_card();
    QWidget *build_ui_card();
    QWidget *build_log_card();
    QWidget *build_diag_card();

    void refresh_user_card();

    ElaInteractiveCard *user_card_ = nullptr;
    void load(const SettingsView &view);
    SettingsView collect() const;
    void on_probe();
    void on_save();
    void on_browse();
    void set_status(const QString &text, bool ok);

    ElaRadioButton *radio_m2c_ = nullptr;
    ElaRadioButton *radio_mcr_ = nullptr;
    ElaLineEdit *mcr_root_ = nullptr;
    ElaPushButton *browse_btn_ = nullptr;
    ElaPushButton *probe_btn_ = nullptr;
    QLabel *status_ = nullptr;
    QLabel *config_path_ = nullptr;
    QLabel *diagnostic_ = nullptr;

    QLineEdit *source_dir_ = nullptr;
    QLineEdit *local_dir_ = nullptr;
    QLineEdit *result_dir_ = nullptr;
    // 监控启动策略（ADR-P5-J 的配置面）：只新文件 / 回补历史 + 回补天数。
    QComboBox *start_policy_ = nullptr;
    QSpinBox *backfill_days_ = nullptr;
    QLineEdit *share_ip_ = nullptr;
    QLineEdit *share_user_ = nullptr;
    QLineEdit *share_password_ = nullptr;
    QLineEdit *share_folder_ = nullptr;

    QComboBox *theme_ = nullptr;
    QSpinBox *font_px_ = nullptr;

    // 日志段（LOG-DESIGN §6）
    ElaRadioButton *log_on_ = nullptr;
    ElaRadioButton *log_off_ = nullptr;
    ElaRadioButton *diag_on_ = nullptr;
    ElaRadioButton *diag_off_ = nullptr;
    QComboBox *log_level_ = nullptr;
    QLineEdit *log_dir_ = nullptr;
    QLabel *log_runtime_ = nullptr;

    /// "需要重启"提示框（默认路径专用，**常驻**）。
    ///
    /// ElaContentDialog 的按钮 handler 关闭后会用
    /// `QTimer::singleShot(0, nullptr, …)` **再发射一次**信号——接收者上下文是空，
    /// 对话框若已析构，这次发射就落在已释放内存上（dva-crash-28364.dmp：
    /// Qt5Core!qt_static_metacall 读野指针）。所以它不能是栈对象，必须活到页面
    /// 结束（与 `DvaMainWindow::close_dialog_` 同一模式）。
    ElaContentDialog *restart_dialog_ = nullptr;
};

} // namespace shell
} // namespace ui
} // namespace dva
