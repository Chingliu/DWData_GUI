// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 方法卡控件的实现（S4a-2）

#include "MethodCardWidget.h"

#include "ElaTheme.h"

#include <QLabel>
#include <QMouseEvent>
#include <QVBoxLayout>

namespace dva {
namespace ui {
namespace shell {
namespace {

QColor theme_color(ElaThemeType::ThemeColor c)
{
    return eTheme->getThemeColor(eTheme->getThemeMode(), c);
}

} // namespace

MethodCardWidget::MethodCardWidget(const QString &title, const QString &desc, const QString &op_id,
                                   QWidget *parent)
    : QFrame(parent), op_id_(op_id)
{
    setObjectName(QStringLiteral("MethodCard"));
    setCursor(Qt::PointingHandCursor);
    // 卡片高度对齐原型：两行文字 + 内边距，约 72px。
    setMinimumHeight(72);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(14, 10, 14, 10);
    layout->setSpacing(4);

    title_ = new QLabel(title, this);
    title_->setStyleSheet(QStringLiteral("font-size: 13px; font-weight: 600; color: %1;")
                                  .arg(theme_color(ElaThemeType::BasicText).name()));
    layout->addWidget(title_);

    desc_ = new QLabel(desc, this);
    desc_->setWordWrap(true);
    desc_->setStyleSheet(QStringLiteral("font-size: 11px; color: %1;")
                                 .arg(theme_color(ElaThemeType::BasicDetailsText).name()));
    layout->addWidget(desc_);
    layout->addStretch(1);

    apply_style();
}

void MethodCardWidget::set_selected(bool selected)
{
    if (selected_ == selected) {
        return;
    }
    selected_ = selected;
    apply_style();
}

void MethodCardWidget::apply_style()
{
    // 选中态用 `PrimaryNormal` 描边 + 浅底（原型 `.method-card.active`）。
    // 颜色全部取自语义令牌，**不写死 RGB**（GATE-P9-09）。
    const QString border = selected_ ? theme_color(ElaThemeType::PrimaryNormal).name()
                                     : theme_color(ElaThemeType::BasicBorder).name();
    const QString bg = selected_ ? theme_color(ElaThemeType::BasicHover).name()
                                 : theme_color(ElaThemeType::BasicBase).name();
    const QString width = selected_ ? QStringLiteral("2px") : QStringLiteral("1px");
    setStyleSheet(QStringLiteral("QFrame#MethodCard { border: %1 solid %2; border-radius: 10px; "
                                 "background: %3; }")
                          .arg(width, border, bg));
}

void MethodCardWidget::mousePressEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton) {
        emit clicked(op_id_);
    }
    QFrame::mousePressEvent(event);
}

void MethodCardWidget::mouseDoubleClickEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton) {
        emit double_clicked(op_id_);
    }
    QFrame::mouseDoubleClickEvent(event);
}

} // namespace shell
} // namespace ui
} // namespace dva
