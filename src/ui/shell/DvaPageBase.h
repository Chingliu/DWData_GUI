// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 页面基类（设计 §4.5）：统一页头（eyebrow / h1 / subtitle / actions）+ 内容区。
//
// 为什么继承 `ElaScrollPage`：原型 5 个页面都是纵向长内容（卡片堆叠），
// `ElaScrollPage` 提供滚动与"内容宽度自适应"，正是原型 `main` 的行为。
// **例外**：分析工作区是三栏非滚动布局，用 `QWidget` + `QGridLayout`——
// `addCentralWidget` 的垂直抓取手势会与 Qwt 的缩放/平移抢事件（§10.2）。

#pragma once

#include "ShellContext.h"

#include "ElaScrollPage.h"

#include <QString>

class QHBoxLayout;
class QVBoxLayout;
class QLabel;
class QSpacerItem;

namespace dva {
namespace ui {
namespace shell {

class DvaPageBase : public ElaScrollPage
{
    Q_OBJECT
public:
    explicit DvaPageBase(ShellContext &ctx, QWidget *parent = nullptr);

    /// 页头三行。`eyebrow` 是 11px 大写小标题（原型 `.eyebrow`）。
    void setHeader(const QString &eyebrow, const QString &title, const QString &subtitle);

    /// 右上角按钮区。
    QHBoxLayout *actionsLayout() const { return actions_; }
    /// 内容区（卡片都加到这里）。
    QVBoxLayout *contentLayout() const { return content_; }

    /// 内容区是否吃掉窗口剩余高度（默认 false：内容按自身高度排，底部留白，
    /// 长内容靠页面滚动）。
    ///
    /// 表格型页面（结果记录）传 true：表格跟着窗口长高，用户不必在一个 240px
    /// 高的"窗口里的窗口"再滚一遍。开关只动页面自己的尾部弹簧，不影响其它页。
    void setContentFillsHeight(bool fill);

protected:
    ShellContext &ctx_;

private:
    QLabel *eyebrow_ = nullptr;
    QLabel *title_ = nullptr;
    QLabel *subtitle_ = nullptr;
    QHBoxLayout *actions_ = nullptr;
    QVBoxLayout *content_ = nullptr;
    /// 外层竖直布局与它的尾部弹簧（`setContentFillsHeight` 会摘下/装回）。
    QVBoxLayout *outer_ = nullptr;
    QSpacerItem *tail_stretch_ = nullptr;
};

} // namespace shell
} // namespace ui
} // namespace dva
