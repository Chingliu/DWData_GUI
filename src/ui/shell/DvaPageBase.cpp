// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 页面基类实现（设计 §4.5）。尺寸取原型：h1 26px、eyebrow 11px/字距 1.2、
// subtitle 13px、内容区 padding `25 28 34`、`max-width 1700`。

#include "DvaPageBase.h"

#include "ElaTheme.h"

#include <QHBoxLayout>
#include <QFont>
#include <QLabel>
#include <QLayoutItem>
#include <QVBoxLayout>
#include <QWidget>

namespace dva {
namespace ui {
namespace shell {
namespace {

QColor theme_color(ElaThemeType::ThemeColor c)
{
    return eTheme->getThemeColor(eTheme->getThemeMode(), c);
}

} // namespace

DvaPageBase::DvaPageBase(ShellContext &ctx, QWidget *parent) : ElaScrollPage(parent), ctx_(ctx)
{
    // 不用 ElaScrollPage 自带的标题区：原型页头是「eyebrow + h1 + subtitle + actions」
    // 四段，Ela 的标题区只有一行标题，硬塞会丢层次。
    setTitleVisible(false);

    auto *container = new QWidget();
    auto *outer = new QVBoxLayout(container);
    outer_ = outer;
    // 原型 `main { padding: 25px 28px 34px }`
    outer->setContentsMargins(28, 25, 28, 34);
    outer->setSpacing(16);

    auto *head = new QHBoxLayout();
    head->setContentsMargins(0, 0, 0, 0);
    head->setSpacing(12);

    auto *head_text = new QVBoxLayout();
    head_text->setContentsMargins(0, 0, 0, 0);
    head_text->setSpacing(2);

    eyebrow_ = new QLabel(QString(), container);
    eyebrow_->setStyleSheet(QStringLiteral("font-size: 11px; color: %1;")
                                    .arg(theme_color(ElaThemeType::PrimaryNormal).name()));
    // 字距走 `QFont`：Qt 的样式表**不支持** `letter-spacing`，写了只会在运行时
    // 打一行 `Unknown property letter-spacing`（原型 `.eyebrow` 的 1.2px 用它表达）。
    {
        QFont f = eyebrow_->font();
        f.setLetterSpacing(QFont::AbsoluteSpacing, 1.2);
        eyebrow_->setFont(f);
    }
    head_text->addWidget(eyebrow_);

    title_ = new QLabel(QString(), container);
    title_->setStyleSheet(QStringLiteral("font-size: 26px; font-weight: 600; color: %1;")
                                  .arg(theme_color(ElaThemeType::BasicText).name()));
    head_text->addWidget(title_);

    subtitle_ = new QLabel(QString(), container);
    subtitle_->setStyleSheet(QStringLiteral("font-size: 13px; color: %1;")
                                     .arg(theme_color(ElaThemeType::BasicDetailsText).name()));
    head_text->addWidget(subtitle_);

    head->addLayout(head_text, 1);
    actions_ = new QHBoxLayout();
    actions_->setContentsMargins(0, 0, 0, 0);
    actions_->setSpacing(8);
    head->addLayout(actions_, 0);
    outer->addLayout(head);

    content_ = new QVBoxLayout();
    content_->setContentsMargins(0, 0, 0, 0);
    content_->setSpacing(16);
    outer->addLayout(content_);
    // 尾部弹簧用显式 `QSpacerItem`（不是 `addStretch`）：`setContentFillsHeight`
    // 要能把它摘下来再装回去，而 `addStretch` 不返回可寻址的项。
    tail_stretch_ = new QSpacerItem(0, 0, QSizePolicy::Minimum, QSizePolicy::Expanding);
    outer->addItem(tail_stretch_);

    // isWidgetResizeable=true：内容随窗口宽度自适应（原型 max-width 的行为）。
    // 显式传 0.0：旧版默认 0.0，fork 默认 0.5，写死避免换库偷改手势延迟。
    addCentralWidget(container, true, true, 0.0);
}

void DvaPageBase::setHeader(const QString &eyebrow, const QString &title, const QString &subtitle)
{
    eyebrow_->setText(eyebrow);
    title_->setText(title);
    subtitle_->setText(subtitle);
}

void DvaPageBase::setContentFillsHeight(bool fill)
{
    if (outer_ == nullptr) {
        return;
    }
    if (fill) {
        if (tail_stretch_ != nullptr) {
            // 摘下并销毁：留着不删的话它仍然是布局里的一项，会继续吃掉剩余高度。
            outer_->removeItem(tail_stretch_);
            delete tail_stretch_;
            tail_stretch_ = nullptr;
        }
        // 内容区自己拿走剩余高度，再由内容区里的 stretch 分给表格卡。
        outer_->setStretchFactor(content_, 1);
        return;
    }
    if (tail_stretch_ == nullptr) {
        tail_stretch_ = new QSpacerItem(0, 0, QSizePolicy::Minimum, QSizePolicy::Expanding);
        outer_->addItem(tail_stretch_);
    }
    outer_->setStretchFactor(content_, 0);
}

} // namespace shell
} // namespace ui
} // namespace dva
