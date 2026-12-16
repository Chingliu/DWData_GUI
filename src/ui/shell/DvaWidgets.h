// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 复合控件（设计 §5.3）：`DvaCard` / `DvaTag` / `DvaStatCard` / `DvaSectionHeader` /
// `DvaStatusDot`。
//
// 三条纪律：
//   1. **不含业务判断**——颜色由 `StatusKind` 决定，不由控件自己算；
//   2. **不自动加阴影**（偏离 D-10）：`QGraphicsDropShadowEffect` 在大量卡片 + 滚动时
//      每张卡一次离屏合成，只给统计卡用（数量 ≤ 4）；
//   3. 尺寸取原型的值：圆角 14、1px `BasicBorder`、内边距 `16 18 12`、字阶 11/13/14/26/27。

#pragma once

#include "DvaStatusPalette.h"

#include "ElaContentDialog.h"

#include "dva/ui/PlotTheme.h"

#include <QFrame>
#include <QLabel>
#include <QString>

class QVBoxLayout;
class QHBoxLayout;

namespace dva {
namespace ui {
namespace shell {

/// 当前 Ela 主题 → `PlotTheme`（T-UI-022 提取：源数据页通道曲线卡与"数据分析与
/// 对比"窗口共用一份，避免两份令牌填充漂移）。通路 = ThemeTokens →
/// `theme_from_tokens()`（D-8）；accent 8 槽 Ela 没有，按契约逐项回落内置色板，
/// 回落计数如实进日志（warn）。
ui::PlotTheme shell_plot_theme();

/// 把对话框里**没有文字的按钮**藏起来，返回藏掉的个数（测试用）。
///
/// 为什么需要它：`ElaContentDialog` 构造时固定创建并布局三个按钮，空文本
/// 不会隐藏——只给左键设文字时，中间渲染成空白按钮、右侧渲染成**空白的主色
/// 按钮**（2026-11-13 现场截图）。上游不改（P9 决策 6），包装层隐藏。
int hide_empty_dialog_buttons(QWidget *dialog);

/// 按 dva 的口径填一个"需要重启"提示框（**不 exec**，弹不弹由调用方决定）。
///
/// 只给左键「知道了」——`dva.exe` 还没有重启编排（关窗会连带停采集流水线），
/// **不提供按了就假装重启的按钮**；要加「立即重启」必须先在 `apps/dva/main.cpp`
/// 接上重启路径。中间 / 右侧两个空按钮由 `hide_empty_dialog_buttons` 藏掉。
void make_restart_dialog(ElaContentDialog &dialog, const QString &title, const QString &text);

/// 卡片：header（标题 + 右侧操作区）+ body。
class DvaCard : public QFrame
{
    Q_OBJECT
public:
    explicit DvaCard(const QString &title = QString(), QWidget *parent = nullptr);

    /// 卡片头右侧（放按钮/tag）。没有标题时也可用。
    QHBoxLayout *headerLayout() const { return header_; }
    /// 卡片主体。
    QVBoxLayout *bodyLayout() const { return body_; }
    /// 是否给这张卡加阴影（只给统计卡用，见 D-10）。
    void setShadowEnabled(bool enabled);

private:
    QVBoxLayout *outer_ = nullptr;
    QHBoxLayout *header_ = nullptr;
    QVBoxLayout *body_ = nullptr;
    QLabel *title_ = nullptr;
};

/// 状态标签：圆角 6、padding 4 8、11px。**不响应点击**（要点击用 ElaPushButton）。
class DvaTag : public QLabel
{
    Q_OBJECT
public:
    explicit DvaTag(const QString &text, StatusKind kind = StatusKind::kNeutral,
                    QWidget *parent = nullptr);
    void setStatus(StatusKind kind);

private:
    void apply();

    StatusKind kind_;
};

/// 8px 状态圆点。
class DvaStatusDot : public QWidget
{
    Q_OBJECT
public:
    explicit DvaStatusDot(StatusKind kind = StatusKind::kNeutral, QWidget *parent = nullptr);
    void setStatus(StatusKind kind);

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    StatusKind kind_;
};

/// 统计卡：标题行（文字 + 图标块）+ 大数字 + 脚注。**值由外部给**，控件不计算。
class DvaStatCard : public DvaCard
{
    Q_OBJECT
public:
    explicit DvaStatCard(const QString &title, QWidget *parent = nullptr);

    /// `value` 传 `—` 表示"暂无数据"（不是 0，见 §6.1 的空态要求）。
    void setValue(const QString &value);
    void setFootnote(const QString &text);
    void setStatus(StatusKind kind);

    /// 当前显示的值。**只给测试用**：页面自己不需要读回（读回等于把显示值
    /// 当成状态源，两份状态迟早分叉）。
    QString valueText() const;

private:
    QLabel *value_ = nullptr;
    QLabel *footnote_ = nullptr;
    DvaTag *tag_ = nullptr;
};

/// 区块标题：标题 + 说明 + 右侧操作区。**不内建按钮**（由页面 addWidget）。
class DvaSectionHeader : public QWidget
{
    Q_OBJECT
public:
    explicit DvaSectionHeader(const QString &title, const QString &hint = QString(),
                              QWidget *parent = nullptr);
    QHBoxLayout *actionsLayout() const { return actions_; }

private:
    QHBoxLayout *actions_ = nullptr;
};

} // namespace shell
} // namespace ui
} // namespace dva
