// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 系统设置页的实现（T-UI-017）。

#include "SettingsPage.h"

#include "ChangePasswordDialog.h"

#include <ElaInteractiveCard.h>

#include "UserAvatar.h"

#include <QShowEvent>

#include "DvaWidgets.h"
#include "Strings.h"

#include "ElaComboBox.h"
#include "ElaContentDialog.h"
#include "ElaLineEdit.h"
#include "ElaPushButton.h"
#include "ElaRadioButton.h"
#include "ElaTheme.h"

#include <QButtonGroup>
#include <QComboBox>
#include <QDialog>
#include <QFileDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QSpinBox>
#include <QVBoxLayout>

namespace dva {
namespace ui {
namespace shell {
namespace {

QColor theme_color(ElaThemeType::ThemeColor c)
{
    return eTheme->getThemeColor(eTheme->getThemeMode(), c);
}

QLabel *muted(const QString &text, QWidget *parent)
{
    auto *label = new QLabel(text, parent);
    label->setWordWrap(true);
    label->setStyleSheet(QStringLiteral("font-size: 12px; color: %1;")
                                 .arg(theme_color(ElaThemeType::BasicDetailsText).name()));
    return label;
}

/// 配置项的"生效方式"标签：**没有消费者的项必须自己说出来**。
///
/// 现在只剩 `kTagInactive`（网络共享凭据未交付）。三个目录项原先挂的是
/// `kTagRestart` 标签，现已换成"浏览…"按钮（能选文件夹）；"改完要重启 dva.exe"
/// 的提示移到卡片下方的说明文字里，信息不丢，控件位让给能操作的东西。
constexpr const char *kTagInactive = "本版不生效";

QLabel *field_tag(const char *text, QWidget *parent)
{
    auto *label = new QLabel(QString::fromUtf8(text), parent);
    label->setStyleSheet(QStringLiteral("font-size: 11px; color: %1; border: 1px solid %1; "
                                        "border-radius: 3px; padding: 0 4px;")
                                 .arg(theme_color(ElaThemeType::BasicDetailsText).name()));
    return label;
}

QLineEdit *line_edit(QWidget *parent)
{
    auto *edit = new QLineEdit(parent);
    edit->setPlaceholderText(QStringLiteral("（未设置）"));
    return edit;
}

/// 目录选择的默认实现。`DontUseNativeDialog`：原生对话框首次打开会卡顿，
/// 而且在 offscreen / 客户机里行为不确定；Qt 自带对话框逐台机器一致（R-082）。
QString default_directory_picker(QWidget *parent, const QString &caption, const QString &start_dir)
{
    return QFileDialog::getExistingDirectory(parent, caption, start_dir,
                                             QFileDialog::DontUseNativeDialog);
}

SettingsPage::DirectoryPicker g_directory_picker = &default_directory_picker;

/// "需要重启"提示框的脚本化覆盖（测试接缝）。`nullptr` = 走默认路径
/// （`prompt_restart` 里的常驻对话框），见 `SettingsPage::restart_dialog_`。
SettingsPage::RestartPrompt g_restart_prompt_override = nullptr;

} // namespace

void SettingsPage::set_directory_picker(DirectoryPicker picker)
{
    g_directory_picker = picker != nullptr ? picker : &default_directory_picker;
}

void SettingsPage::set_restart_prompt(RestartPrompt prompt)
{
    g_restart_prompt_override = prompt;
}

SettingsPage::SettingsPage(ShellContext &ctx, QWidget *parent) : DvaPageBase(ctx, parent)
{
    setHeader(QStringLiteral("SYSTEM"), QString::fromUtf8(str::kNavSettings),
              QStringLiteral("分析引擎、数据接入、界面偏好与诊断。保存后立即生效。"));

    contentLayout()->addWidget(build_user_card());
    contentLayout()->addWidget(build_engine_card());
    contentLayout()->addWidget(build_data_card());
    contentLayout()->addWidget(build_ui_card());
    contentLayout()->addWidget(build_log_card());
    contentLayout()->addWidget(build_diag_card());

    auto *footer = new QWidget(this);
    auto *row = new QHBoxLayout(footer);
    row->setContentsMargins(0, 8, 0, 0);
    row->setSpacing(8);
    auto *save = new ElaPushButton(QStringLiteral("保存"), footer);
    save->setObjectName(QStringLiteral("settings_save"));
    auto *reset = new ElaPushButton(QStringLiteral("恢复默认"), footer);
    row->addWidget(save);
    row->addWidget(reset);
    row->addStretch(1);
    contentLayout()->addWidget(footer);

    connect(save, &ElaPushButton::clicked, this, [this]() { on_save(); });
    connect(reset, &ElaPushButton::clicked, this, [this]() {
        SettingsView view;
        view.engine_status = QStringLiteral("已恢复默认值（尚未保存）");
        load(view);
        set_status(QStringLiteral("已恢复默认值，点“保存”写盘"), true);
    });

    refresh();
}

QWidget *SettingsPage::build_engine_card()
{
    auto *card = new DvaCard(QStringLiteral("分析引擎"), this);
    auto *form = new QFormLayout();
    form->setContentsMargins(0, 0, 0, 0);
    form->setSpacing(8);

    radio_m2c_ = new ElaRadioButton(
            QStringLiteral("m2c 内置引擎（默认，C++ 实现，无需外部运行时）"), card);
    radio_mcr_ = new ElaRadioButton(
            QStringLiteral("MCR 引擎（MATLAB Runtime 9.9 / R2020b，需现场提供运行时）"), card);
    auto *group = new QButtonGroup(card);
    group->addButton(radio_m2c_);
    group->addButton(radio_mcr_);
    auto *radios = new QWidget(card);
    auto *radio_row = new QVBoxLayout(radios);
    radio_row->setContentsMargins(0, 0, 0, 0);
    radio_row->setSpacing(4);
    radio_row->addWidget(radio_m2c_);
    radio_row->addWidget(radio_mcr_);
    form->addRow(QStringLiteral("引擎"), radios);

    mcr_root_ = new ElaLineEdit(card);
    mcr_root_->setPlaceholderText(
            QStringLiteral("例如 D:\\tools\\mcr\\v99（拷来的也行，不必安装）"));
    browse_btn_ = new ElaPushButton(QStringLiteral("浏览…"), card);
    probe_btn_ = new ElaPushButton(QStringLiteral("检测"), card);
    auto *root_row = new QWidget(card);
    auto *root_layout = new QHBoxLayout(root_row);
    root_layout->setContentsMargins(0, 0, 0, 0);
    root_layout->setSpacing(6);
    root_layout->addWidget(mcr_root_, 1);
    root_layout->addWidget(browse_btn_);
    root_layout->addWidget(probe_btn_);
    form->addRow(QStringLiteral("MCR 目录"), root_row);

    status_ = muted(QString(), card);
    form->addRow(QStringLiteral("状态"), status_);

    auto *note = muted(QStringLiteral("MCR 为参考实现，m2c 为默认引擎。切换后同一数据的数值可能不同"
                                      "（EMD 层数可能差 1~2 层），这是两个实现的差异，不是故障。"
                                      "本版只有离线分析按这里的引擎选择执行。"),
                       card);
    form->addRow(QString(), note);

    auto *body = new QWidget(card);
    body->setLayout(form);
    card->bodyLayout()->addWidget(body);

    connect(browse_btn_, &ElaPushButton::clicked, this, [this]() { on_browse(); });
    connect(probe_btn_, &ElaPushButton::clicked, this, [this]() { on_probe(); });
    connect(radio_mcr_, &ElaRadioButton::toggled, this, [this](bool on) {
        mcr_root_->setEnabled(on);
        browse_btn_->setEnabled(on);
        probe_btn_->setEnabled(on);
    });
    return card;
}

QWidget *SettingsPage::build_data_card()
{
    auto *card = new DvaCard(QStringLiteral("数据接入"), this);
    auto *form = new QFormLayout();
    form->setContentsMargins(0, 0, 0, 0);
    form->setSpacing(6);

    source_dir_ = line_edit(card);
    local_dir_ = line_edit(card);
    result_dir_ = line_edit(card);
    source_dir_->setObjectName(QStringLiteral("data_source_dir"));
    local_dir_->setObjectName(QStringLiteral("data_local_dir"));
    result_dir_->setObjectName(QStringLiteral("data_result_dir"));
    share_ip_ = line_edit(card);
    share_user_ = line_edit(card);
    share_password_ = line_edit(card);
    share_password_->setEchoMode(QLineEdit::Password);
    share_folder_ = line_edit(card);

    // 三个目录项：右侧是"浏览…"按钮，点开目录选择对话框并把结果写回输入框。
    // 输入框仍可手工输入（按钮是补充，不是替代）；取消对话框（返回空串）不清空原值。
    const auto add_dir = [this, form, card](const QString &label, QLineEdit *edit,
                                            const QString &button_name) {
        const QString caption = QStringLiteral("选择%1").arg(label);
        auto *browse = new ElaPushButton(QStringLiteral("浏览…"), card);
        browse->setObjectName(button_name);
        browse->setToolTip(caption);
        auto *row = new QWidget(card);
        auto *layout = new QHBoxLayout(row);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(6);
        layout->addWidget(edit, 1);
        layout->addWidget(browse);
        form->addRow(label, row);
        connect(browse, &ElaPushButton::clicked, this, [this, edit, caption]() {
            const QString dir = g_directory_picker(this, caption, edit->text());
            if (!dir.isEmpty()) {
                edit->setText(dir);
            }
        });
    };

    const auto add = [this, form, card](const QString &label, QLineEdit *edit, const char *tag) {
        auto *row = new QWidget(card);
        auto *layout = new QHBoxLayout(row);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(6);
        layout->addWidget(edit, 1);
        layout->addWidget(field_tag(tag, card));
        form->addRow(label, row);
    };
    add_dir(QStringLiteral("源数据文件夹"), source_dir_, QStringLiteral("data_source_dir_browse"));
    add_dir(QStringLiteral("本地数据文件夹"), local_dir_, QStringLiteral("data_local_dir_browse"));
    add_dir(QStringLiteral("本地结果文件夹"), result_dir_,
            QStringLiteral("data_result_dir_browse"));

    // ---- 监控启动策略（ADR-P5-J 的配置面）----
    //
    // 默认"只新文件"：启动那一刻目录里已有的文件**不会被处理**。这条默认是
    // 设计院签过字的（隐式回补会把首次启动变成"处理几千个历史文件"），但它
    // 必须**可配置、可看见**——2026-11-06 现场事故就是"文件放好了、点了启动、
    // 什么都不发生"，而配置里根本没有这一项。
    start_policy_ = new ElaComboBox(card);
    start_policy_->setObjectName(QStringLiteral("data_start_policy"));
    start_policy_->addItem(QStringLiteral("只处理启动后的新文件"), QStringLiteral("only_new"));
    start_policy_->addItem(QStringLiteral("回补历史文件（含启动前已存在的）"),
                           QStringLiteral("backfill"));
    start_policy_->setToolTip(
            QStringLiteral("只新文件：启动监控时目录里已存在的文件一律跳过（默认）。\n"
                           "回补历史：按右侧天数把已有文件也纳入处理——首次接入历史数据时选它。\n"
                           "改完要重启 dva.exe（会话策略在启动监控时冻结）。"));

    backfill_days_ = new QSpinBox(card);
    backfill_days_->setObjectName(QStringLiteral("data_backfill_days"));
    backfill_days_->setRange(0, 3650);
    backfill_days_->setSuffix(QStringLiteral(" 天"));
    backfill_days_->setSpecialValueText(QStringLiteral("不限"));
    backfill_days_->setToolTip(
            QStringLiteral("回补窗口：按文件修改时间，只处理最近 N 天内变化的文件。0 = 不限。\n"
                           "只在「回补历史文件」策略下生效。"));
    connect(start_policy_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int) {
        if (backfill_days_ != nullptr) {
            backfill_days_->setEnabled(start_policy_->currentData().toString()
                                       == QStringLiteral("backfill"));
        }
    });
    // 构造时先按"默认策略 = 只新文件"置灰：`load()` 要等进入页面才跑，
    // 在那之前一个可编辑的天数框会让人以为它现在就算数。
    backfill_days_->setEnabled(start_policy_->currentData().toString()
                               == QStringLiteral("backfill"));

    auto *policy_row = new QWidget(card);
    auto *policy_layout = new QHBoxLayout(policy_row);
    policy_layout->setContentsMargins(0, 0, 0, 0);
    policy_layout->setSpacing(6);
    policy_layout->addWidget(start_policy_, 1);
    policy_layout->addWidget(backfill_days_, 0);
    form->addRow(QStringLiteral("监控启动策略"), policy_row);

    add(QStringLiteral("服务器 IP"), share_ip_, kTagInactive);
    add(QStringLiteral("服务器用户"), share_user_, kTagInactive);
    add(QStringLiteral("服务器密码"), share_password_, kTagInactive);
    add(QStringLiteral("共享文件夹"), share_folder_, kTagInactive);

    form->addRow(QString(),
                 muted(QStringLiteral(
                               "三个目录可点右侧“浏览…”选择文件夹，也可直接输入路径。"
                               "前 3 项与监控启动策略自 S2 起生效，**改完要重启 "
                               "dva.exe**（流水线在启动时装配，运行中不热切换）：\n"
                               "  · 源数据文件夹：监控目录。按“监控启动策略”处理其中出现的 .dxd；\n"
                               "  · 监控启动策略：**默认“只处理启动后的新文件”**——启动那一刻目录里"
                               "已有的文件会被跳过（这是设计院签字默认，避免一开机回补几千个历史"
                               "文件）。第一次接入已有数据时选“回补历史文件”；\n"
                               "  · 本地数据文件夹：归档根。文件先复制到这里再解析（副本 + "
                               "台账都在这里）；\n"
                               "  · 本地结果文件夹：.dvres "
                               "落盘位置。**不配则结果只在内存里，重启就没了**。\n"
                               "网络共享，只需在本地建立系统映射，然后将映射的目录做源数据文件夹即可"),
                       card));
    auto *body = new QWidget(card);
    body->setLayout(form);
    card->bodyLayout()->addWidget(body);
    return card;
}

QWidget *SettingsPage::build_user_card()
{
    auto *card = new DvaCard(QStringLiteral("用户与登录"), this);

    // 用 `ElaInteractiveCard` 而不是自拼两行 `QLabel`：设计 §11 B3 的判据就是
    // 读它的 `getTitle()/getSubTitle()`。用别的控件等于把判据换成"界面上有字"，
    // 那种断言看不出"标题被写成了常量"。
    user_card_ = new ElaInteractiveCard(card);
    user_card_->setObjectName(QStringLiteral("user_card"));
    user_card_->setBorderRadius(6);
    user_card_->setTitlePixelSize(16);
    user_card_->setSubTitlePixelSize(12);
    user_card_->setMinimumHeight(72);
    // 左侧头像（与导航栏同一套生成规则，见 UserAvatar.h）。
    user_card_->setCardPixmapSize(48, 48);
    user_card_->setCardPixmapBorderRadius(24);
    user_card_->setCardPixMode(ElaCardPixType::Ellipse);

    auto *change = new ElaPushButton(QStringLiteral("修改口令"), card);
    change->setObjectName(QStringLiteral("user_change_password"));
    connect(change, &ElaPushButton::clicked, this, [this]() {
        if (ctx_.user_session() == nullptr) {
            return; // 未装配会话时按钮不该可点，见 refresh_user_card()
        }
        ChangePasswordDialog dialog(*ctx_.user_session(), this);
        dialog.exec();
    });

    auto *row = new QHBoxLayout();
    row->setContentsMargins(0, 0, 0, 0);
    row->addWidget(user_card_, 1);
    row->addWidget(change, 0, Qt::AlignBottom);

    auto *body = new QWidget(card);
    body->setLayout(row);
    card->bodyLayout()->addWidget(body);

    refresh_user_card();
    return card;
}

void SettingsPage::refresh_user_card()
{
    if (user_card_ == nullptr) {
        return;
    }
    IUserSession *session = ctx_.user_session();
    if (session == nullptr || !session->is_signed_in()) {
        // 未装配 / 未登录：**说清楚是"没有会话"**，而不是显示一个空名字。
        // UI 探针不登录，这条分支是它们唯一会走到的路径。
        user_card_->setTitle(QStringLiteral("未登录"));
        user_card_->setSubTitle(QStringLiteral("本次运行没有装配账号会话"));
        return;
    }

    const UserInfo who = session->current();
    const QString name = who.display_name.isEmpty() ? who.username : who.display_name;
    user_card_->setTitle(name);
    user_card_->setCardPixmap(user_avatar(who.username));
    user_card_->setSubTitle(QStringLiteral("%1 · %2").arg(who.username,
                                                          who.role == QStringLiteral("admin")
                                                                  ? QStringLiteral("管理员")
                                                                  : QStringLiteral("普通用户")));
}

void SettingsPage::refresh_user_info()
{
    refresh_user_card();
}

void SettingsPage::showEvent(QShowEvent *event)
{
    // 兜底：切回这一页时再读一次会话。会话可能在页面构造之后才就位
    // （登录），也可能被换掉（换人登录），只靠构造时那次读取是不够的。
    refresh_user_card();
    DvaPageBase::showEvent(event);
}

QString SettingsPage::user_card_title() const
{
    return user_card_ != nullptr ? user_card_->getTitle() : QString();
}

QString SettingsPage::user_card_subtitle() const
{
    return user_card_ != nullptr ? user_card_->getSubTitle() : QString();
}

QWidget *SettingsPage::build_ui_card()
{
    auto *card = new DvaCard(QStringLiteral("界面偏好"), this);
    auto *form = new QFormLayout();
    form->setContentsMargins(0, 0, 0, 0);
    form->setSpacing(6);
    theme_ = new QComboBox(card);
    theme_->addItem(QStringLiteral("浅色"), QStringLiteral("light"));
    theme_->addItem(QStringLiteral("深色"), QStringLiteral("dark"));
    form->addRow(QStringLiteral("主题"), theme_);
    font_px_ = new QSpinBox(card);
    font_px_->setRange(10, 20);
    font_px_->setSuffix(QStringLiteral(" px"));
    form->addRow(QStringLiteral("字号"), font_px_);
    auto *body = new QWidget(card);
    body->setLayout(form);
    card->bodyLayout()->addWidget(body);
    return card;
}

QWidget *SettingsPage::build_log_card()
{
    auto *card = new DvaCard(QStringLiteral("日志（LOG-DESIGN §6）"), this);
    auto *form = new QFormLayout();
    form->setContentsMargins(0, 0, 0, 0);
    form->setSpacing(8);

    // 运行日志开关
    log_on_ = new ElaRadioButton(QStringLiteral("记录运行日志（log channel）"), card);
    log_off_ = new ElaRadioButton(QStringLiteral("不记录运行日志"), card);
    auto *log_group = new QButtonGroup(card);
    log_group->addButton(log_on_);
    log_group->addButton(log_off_);
    auto *log_row = new QWidget(card);
    auto *log_layout = new QHBoxLayout(log_row);
    log_layout->setContentsMargins(0, 0, 0, 0);
    log_layout->addWidget(log_on_);
    log_layout->addWidget(log_off_);
    log_layout->addStretch(1);
    form->addRow(QStringLiteral("运行日志"), log_row);

    // 诊断日志开关
    diag_on_ = new ElaRadioButton(QStringLiteral("记录诊断日志（diag channel）"), card);
    diag_off_ = new ElaRadioButton(QStringLiteral("不记录诊断日志"), card);
    auto *diag_group = new QButtonGroup(card);
    diag_group->addButton(diag_on_);
    diag_group->addButton(diag_off_);
    auto *diag_row = new QWidget(card);
    auto *diag_layout = new QHBoxLayout(diag_row);
    diag_layout->setContentsMargins(0, 0, 0, 0);
    diag_layout->addWidget(diag_on_);
    diag_layout->addWidget(diag_off_);
    diag_layout->addStretch(1);
    form->addRow(QStringLiteral("诊断日志"), diag_row);

    log_level_ = new QComboBox(card);
    for (const char *lv : { "trace", "debug", "info", "warn", "error", "critical" }) {
        log_level_->addItem(QString::fromUtf8(lv), QString::fromUtf8(lv));
    }
    form->addRow(QStringLiteral("默认级别"), log_level_);

    log_dir_ = line_edit(card);
    form->addRow(QStringLiteral("日志目录"), log_dir_);

    log_runtime_ = muted(QString(), card);
    form->addRow(QStringLiteral("运行态"), log_runtime_);

    form->addRow(QString(),
                 muted(QStringLiteral("开关与级别**保存后立即生效**；日志目录与容量需重启 dva.exe。"
                                      "日志永远编进产物，不存在“编译期关闭”（LOG-DESIGN L-D13）。"),
                       card));

    auto *body = new QWidget(card);
    body->setLayout(form);
    card->bodyLayout()->addWidget(body);
    return card;
}

QWidget *SettingsPage::build_diag_card()
{
    auto *card = new DvaCard(QStringLiteral("诊断"), this);
    config_path_ = muted(QString(), card);
    diagnostic_ = muted(QString(), card);
    card->bodyLayout()->addWidget(config_path_);
    card->bodyLayout()->addWidget(diagnostic_);
    return card;
}

void SettingsPage::refresh()
{
    refresh_user_card();
    ISettingsPanel *panel = ctx_.settings_panel();
    if (panel == nullptr) {
        set_status(QStringLiteral("配置服务未装配"), false);
        return;
    }
    load(panel->view());
}

void SettingsPage::load(const SettingsView &view)
{
    const bool mcr = (view.engine_default == QStringLiteral("matlab"));
    radio_mcr_->setChecked(mcr);
    radio_m2c_->setChecked(!mcr);
    mcr_root_->setText(view.mcr_root);
    mcr_root_->setEnabled(mcr);
    browse_btn_->setEnabled(mcr);
    probe_btn_->setEnabled(mcr);

    source_dir_->setText(view.data_source_dir);
    local_dir_->setText(view.data_local_dir);
    result_dir_->setText(view.data_result_dir);
    if (start_policy_ != nullptr) {
        const int policy_index = start_policy_->findData(view.data_start_policy);
        start_policy_->setCurrentIndex(policy_index >= 0 ? policy_index : 0);
        backfill_days_->setValue(view.data_backfill_days);
        backfill_days_->setEnabled(view.data_start_policy == QStringLiteral("backfill"));
    }
    share_ip_->setText(view.share_ip);
    share_user_->setText(view.share_user);
    share_password_->setText(view.share_password);
    share_folder_->setText(view.share_folder);

    theme_->setCurrentIndex(view.theme == QStringLiteral("dark") ? 1 : 0);
    font_px_->setValue(static_cast<int>(view.font_px));

    // 日志段
    log_on_->setChecked(view.log_enabled);
    log_off_->setChecked(!view.log_enabled);
    diag_on_->setChecked(view.diag_enabled);
    diag_off_->setChecked(!view.diag_enabled);
    const int level_index = log_level_->findData(view.log_default_level);
    log_level_->setCurrentIndex(level_index >= 0 ? level_index : 2); // 默认 info
    log_dir_->setText(view.log_dir);
    if (log_runtime_ != nullptr) {
        log_runtime_->setText(view.log_runtime_note);
    }

    config_path_->setText(QStringLiteral("配置文件：%1").arg(view.config_path));
    diagnostic_->setText(view.diagnostic);
    if (!view.engine_status.isEmpty()) {
        set_status(view.engine_status, view.engine_ok);
    }
}

SettingsView SettingsPage::collect() const
{
    SettingsView view;
    if (ctx_.settings_panel() != nullptr) {
        view = ctx_.settings_panel()->view(); // 保留界面不编辑的字段（scopes/ops 等）
    }
    view.engine_default =
            radio_mcr_->isChecked() ? QStringLiteral("matlab") : QStringLiteral("m2c");
    view.mcr_root = mcr_root_->text().trimmed();
    view.data_source_dir = source_dir_->text();
    view.data_local_dir = local_dir_->text();
    view.data_result_dir = result_dir_->text();
    if (start_policy_ != nullptr) {
        view.data_start_policy = start_policy_->currentData().toString();
        view.data_backfill_days = backfill_days_->value();
    }
    view.share_ip = share_ip_->text();
    view.share_user = share_user_->text();
    view.share_password = share_password_->text();
    view.share_folder = share_folder_->text();
    view.theme = theme_->currentData().toString();
    view.font_px = static_cast<double>(font_px_->value());

    view.log_enabled = log_on_->isChecked();
    view.diag_enabled = diag_on_->isChecked();
    view.log_default_level = log_level_->currentData().toString();
    view.log_dir = log_dir_->text().trimmed();
    return view;
}

void SettingsPage::set_status(const QString &text, bool ok)
{
    if (status_ == nullptr) {
        return;
    }
    status_->setText(text);
    status_->setStyleSheet(
            QStringLiteral("font-size: 12px; color: %1;")
                    .arg(ok ? theme_color(ElaThemeType::BasicText).name()
                            : status_colors(StatusKind::kDanger,
                                            eTheme->getThemeMode() == ElaThemeType::Dark)
                                         .fg.name()));
}

void SettingsPage::on_browse()
{
    const QString dir = QFileDialog::getExistingDirectory(this, QStringLiteral("选择 MCR 目录"),
                                                          mcr_root_->text());
    if (!dir.isEmpty()) {
        mcr_root_->setText(dir);
    }
}

void SettingsPage::on_probe()
{
    ISettingsPanel *panel = ctx_.settings_panel();
    if (panel == nullptr) {
        set_status(QStringLiteral("配置服务未装配"), false);
        return;
    }
    bool ok = false;
    const QString text = panel->probe(mcr_root_->text().trimmed(), &ok);
    set_status(text, ok);
}

void SettingsPage::on_save()
{
    ISettingsPanel *panel = ctx_.settings_panel();
    if (panel == nullptr) {
        set_status(QStringLiteral("配置服务未装配"), false);
        return;
    }
    QString error;
    QStringList restart_items;
    // §6.3 冻结：只有"保存 + 运行态应用"都成功，apply() 才返回 true；
    // 因此这里的"已保存并生效"是被 apply 的结果**证明**过的，不是猜的。
    // `restart_items` 由实现按**本次改了什么**给出，页面不自己猜哪些项要重启。
    if (!panel->apply(collect(), &error, &restart_items)) {
        set_status(error, false);
        return;
    }
    refresh();
    if (restart_items.isEmpty()) {
        set_status(QStringLiteral("已保存并生效"), true);
        return;
    }
    set_status(QStringLiteral("已保存；部分设置需重启 dva.exe 后生效：%1")
                       .arg(restart_items.join(QStringLiteral("、"))),
               true);
    prompt_restart(restart_items);
}

void SettingsPage::prompt_restart(const QStringList &items)
{
    const QString title = QStringLiteral("部分设置需要重启");
    const QString text =
            QStringLiteral("以下设置已保存，但要重新启动 dva.exe 之后才会生效：\n\n%1\n\n"
                           "重启前界面上的分析流程仍按旧设置运行。")
                    .arg(items.join(QStringLiteral("、")));

    // 测试接缝优先（offscreen 下模态框弹不出来，也没法点）。
    if (g_restart_prompt_override != nullptr) {
        const bool restart = g_restart_prompt_override(this, title, text);
        if (restart) {
            set_status(QStringLiteral("dva 尚未接上自动重启，请手动关闭并重新打开 dva.exe"),
                       false);
        }
        return;
    }

    // 默认路径：对话框**常驻**（同 `DvaMainWindow::close_dialog_` 的模式）。
    //
    // ElaContentDialog 的按钮 handler 在关闭对话框之后，还会用
    // `QTimer::singleShot(0, nullptr, [=]{ emit leftButtonClicked(); })` 补发一次
    // 信号——接收者上下文是 nullptr，这次发射必然在 exec() 返回**之后**才落地。
    // 对话框若是栈对象，那时已析构，信号发射落在已释放内存上：
    // dva-crash-28364.dmp 的现场正是 Qt5Core!qt_static_metacall 读野指针
    // （点「知道了」→ 程序崩溃）。常驻对象让这次"迟到的发射"落在活对象上。
    if (restart_dialog_ == nullptr) {
        restart_dialog_ = new ElaContentDialog(this);
        make_restart_dialog(*restart_dialog_, title, text);
    }
    restart_dialog_->exec();
}

} // namespace shell
} // namespace ui
} // namespace dva
