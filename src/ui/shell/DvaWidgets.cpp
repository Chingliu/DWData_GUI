// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 复合控件的实现（设计 §5.3）。尺寸取原型 CSS 的实际值，不是估计。

#include "DvaWidgets.h"

#include "dva/platform/Log.h"
#include "dva/ui/PlotThemeTokens.h"

#include "ElaTheme.h"

#include "ElaContentDialog.h"

#include <QAbstractButton>
#include <QGraphicsDropShadowEffect>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QVBoxLayout>

namespace dva {
namespace ui {
namespace shell {

ui::PlotTheme shell_plot_theme()
{
    const bool dark = eTheme->getThemeMode() == ElaThemeType::Dark;
    ui::ThemeTokens tokens;
    tokens.dark = dark;
    tokens.canvas = eTheme->getThemeColor(eTheme->getThemeMode(), ElaThemeType::BasicBase);
    tokens.surface = eTheme->getThemeColor(eTheme->getThemeMode(), ElaThemeType::BasicBase);
    tokens.border = eTheme->getThemeColor(eTheme->getThemeMode(), ElaThemeType::BasicBorder);
    tokens.border_subtle = eTheme->getThemeColor(eTheme->getThemeMode(), ElaThemeType::BasicBorder);
    tokens.stroke = eTheme->getThemeColor(eTheme->getThemeMode(), ElaThemeType::BasicBorderDeep);
    tokens.text_primary = eTheme->getThemeColor(eTheme->getThemeMode(), ElaThemeType::BasicText);
    tokens.text_secondary =
            eTheme->getThemeColor(eTheme->getThemeMode(), ElaThemeType::BasicDetailsText);
    tokens.text_tertiary =
            eTheme->getThemeColor(eTheme->getThemeMode(), ElaThemeType::BasicDetailsText);
    tokens.text_heading = eTheme->getThemeColor(eTheme->getThemeMode(), ElaThemeType::BasicText);
    // accent[8] 不填：Ela 没有 8 槽系列色板。theme_from_tokens 按契约逐项回落
    // 内置色板——曲线色因此是 dva 系列色板（T-UI-021 评审问题 #1 的选择），
    // 回落计数如实进日志。
    int fallbacks = 0;
    const ui::PlotTheme theme = ui::theme_from_tokens(tokens, &fallbacks);
    const dva::log::kv kvs[] = { dva::log::kv_int("fallbacks", fallbacks),
                                 dva::log::kv_text("theme", theme.id) };
    dva::log::write(fallbacks > 0 ? dva::log::level::warn : dva::log::level::debug, "ui",
                    "ui.plot_theme_from_tokens", "图表主题", kvs, 2);
    return theme;
}

int hide_empty_dialog_buttons(QWidget *dialog)
{
    int hidden = 0;
    const auto buttons = dialog->findChildren<QAbstractButton *>();
    for (QAbstractButton *button : buttons) {
        if (!button->text().isEmpty() || button->isHidden()) {
            continue;
        }
        button->hide();
        ++hidden;
    }
    return hidden;
}

void make_restart_dialog(ElaContentDialog &dialog, const QString &title, const QString &text)
{
    auto *body = new QLabel(text, &dialog);
    body->setWordWrap(true);
    body->setMinimumWidth(360);
    body->setStyleSheet(
            QStringLiteral("font-size: 13px; color: %1;")
                    .arg(eTheme->getThemeColor(eTheme->getThemeMode(), ElaThemeType::BasicText)
                                 .name()));
    dialog.setCentralWidget(body);
    dialog.setWindowTitle(title);
    dialog.setLeftButtonText(QStringLiteral("知道了"));
    dialog.setMiddleButtonText(QString());
    dialog.setRightButtonText(QString());
    // ElaContentDialog 固定渲染三个按钮：只用左键，空按钮必须藏掉，
    // 否则界面上出现"没有字"的空白按钮和空白主色按钮。
    hide_empty_dialog_buttons(&dialog);
}

namespace {

bool is_dark()
{
    return eTheme->getThemeMode() == ElaThemeType::Dark;
}

QColor theme_color(ElaThemeType::ThemeColor c)
{
    return eTheme->getThemeColor(eTheme->getThemeMode(), c);
}

/// 卡片/标签统一用 `BasicBorder` 做 1px 描边——原型 `--line: #e5eaf2` 的语义色。
QString border_qss()
{
    return QStringLiteral("border: 1px solid %1;")
            .arg(theme_color(ElaThemeType::BasicBorder).name());
}

} // namespace

// ---------------------------------------------------------------- DvaCard

DvaCard::DvaCard(const QString &title, QWidget *parent) : QFrame(parent)
{
    setObjectName(QStringLiteral("DvaCard"));
    // 圆角 14（原型 `border-radius: 14px`）。QFrame 的圆角要靠样式表 + 不透明背景。
    setStyleSheet(QStringLiteral("QFrame#DvaCard { border-radius: 14px; %1 background: %2; }")
                          .arg(border_qss(), theme_color(ElaThemeType::BasicBase).name()));

    outer_ = new QVBoxLayout(this);
    // 原型卡片头 `16 18 12`、卡片内边距同量级。
    outer_->setContentsMargins(16, 14, 16, 14);
    outer_->setSpacing(10);

    header_ = new QHBoxLayout();
    header_->setContentsMargins(0, 0, 0, 0);
    header_->setSpacing(8);
    title_ = new QLabel(title, this);
    title_->setStyleSheet(QStringLiteral("font-size: 14px; font-weight: 600; color: %1;")
                                  .arg(theme_color(ElaThemeType::BasicText).name()));
    if (title.isEmpty()) {
        title_->hide();
    }
    header_->addWidget(title_);
    header_->addStretch(1);
    outer_->addLayout(header_);

    body_ = new QVBoxLayout();
    body_->setContentsMargins(0, 0, 0, 0);
    body_->setSpacing(8);
    outer_->addLayout(body_);
}

void DvaCard::setShadowEnabled(bool enabled)
{
    // 只给统计卡用（数量 ≤ 4）。参数取原型 `0 8 28 rgba(29,48,80,.06)`。
    if (!enabled) {
        setGraphicsEffect(nullptr);
        return;
    }
    auto *effect = new QGraphicsDropShadowEffect(this);
    effect->setBlurRadius(28);
    effect->setOffset(0, 8);
    effect->setColor(card_shadow()); // 色值在 DvaStatusPalette.cpp（GATE-P9-09）
    setGraphicsEffect(effect);
}

// ---------------------------------------------------------------- DvaTag

DvaTag::DvaTag(const QString &text, StatusKind kind, QWidget *parent)
    : QLabel(text, parent), kind_(kind)
{
    setAlignment(Qt::AlignCenter);
    apply();
}

void DvaTag::setStatus(StatusKind kind)
{
    kind_ = kind;
    apply();
}

void DvaTag::apply()
{
    const StatusColors c = status_colors(kind_, is_dark());
    // 圆角 6、padding 4 8、11px（原型 `.tag`）。
    setStyleSheet(QStringLiteral("border-radius: 6px; padding: 4px 8px; font-size: 11px; "
                                 "color: %1; background: %2;")
                          .arg(c.fg.name(), c.bg.name()));
}

// ---------------------------------------------------------------- DvaStatusDot

DvaStatusDot::DvaStatusDot(StatusKind kind, QWidget *parent) : QWidget(parent), kind_(kind)
{
    setFixedSize(8, 8); // 原型 `.dot` 8px
}

void DvaStatusDot::setStatus(StatusKind kind)
{
    kind_ = kind;
    update();
}

void DvaStatusDot::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setBrush(status_colors(kind_, is_dark()).fg);
    p.setPen(Qt::NoPen);
    p.drawEllipse(rect());
}

// ---------------------------------------------------------------- DvaStatCard

DvaStatCard::DvaStatCard(const QString &title, QWidget *parent) : DvaCard(QString(), parent)
{
    auto *row = new QHBoxLayout();
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(8);

    auto *caption = new QLabel(title, this);
    caption->setStyleSheet(QStringLiteral("font-size: 13px; color: %1;")
                                   .arg(theme_color(ElaThemeType::BasicDetailsText).name()));
    row->addWidget(caption);
    row->addStretch(1);
    tag_ = new DvaTag(QString(), StatusKind::kNeutral, this);
    tag_->hide();
    row->addWidget(tag_);
    bodyLayout()->addLayout(row);

    // 原型 `.stat-value` 27px。
    value_ = new QLabel(QStringLiteral("—"), this);
    value_->setStyleSheet(QStringLiteral("font-size: 27px; font-weight: 600; color: %1;")
                                  .arg(theme_color(ElaThemeType::BasicText).name()));
    bodyLayout()->addWidget(value_);

    footnote_ = new QLabel(QString(), this);
    footnote_->setStyleSheet(QStringLiteral("font-size: 10px; color: %1;")
                                     .arg(theme_color(ElaThemeType::BasicDetailsText).name()));
    bodyLayout()->addWidget(footnote_);
}

void DvaStatCard::setValue(const QString &value)
{
    value_->setText(value);
}

QString DvaStatCard::valueText() const
{
    return value_ != nullptr ? value_->text() : QString();
}

void DvaStatCard::setFootnote(const QString &text)
{
    footnote_->setText(text);
}

void DvaStatCard::setStatus(StatusKind kind)
{
    tag_->setStatus(kind);
    tag_->setText(QStringLiteral("·"));
    tag_->show();
}

// ---------------------------------------------------------------- DvaSectionHeader

DvaSectionHeader::DvaSectionHeader(const QString &title, const QString &hint, QWidget *parent)
    : QWidget(parent)
{
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(2);

    auto *row = new QHBoxLayout();
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(8);
    auto *caption = new QLabel(title, this);
    caption->setStyleSheet(QStringLiteral("font-size: 14px; font-weight: 600; color: %1;")
                                   .arg(theme_color(ElaThemeType::BasicText).name()));
    row->addWidget(caption);
    row->addStretch(1);
    actions_ = new QHBoxLayout();
    actions_->setContentsMargins(0, 0, 0, 0);
    actions_->setSpacing(6);
    row->addLayout(actions_);
    outer->addLayout(row);

    if (!hint.isEmpty()) {
        auto *sub = new QLabel(hint, this);
        sub->setStyleSheet(QStringLiteral("font-size: 12px; color: %1;")
                                   .arg(theme_color(ElaThemeType::BasicDetailsText).name()));
        outer->addWidget(sub);
    }
}

} // namespace shell
} // namespace ui
} // namespace dva
