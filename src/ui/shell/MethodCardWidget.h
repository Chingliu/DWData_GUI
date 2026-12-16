// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 方法卡控件（S4a-2，视觉对齐原型 `index.html` 的方法卡）
//
// 为什么不用 `QToolButton`：卡片要**两行文本**（粗体标题 + 次要色说明）且要
// "单击选中、双击进入"两种手势。`QToolButton` 没有 doubleClicked 信号，
// 靠"两次 clicked 的时间差"自己拼是脆的（双击间隔是系统设置）。
// 所以做成一个 QFrame 子类，两个鼠标事件各发一个信号——语义清楚，也好测。

#pragma once

#include <QFrame>
#include <QString>

class QLabel;

namespace dva {
namespace ui {
namespace shell {

class MethodCardWidget : public QFrame
{
    Q_OBJECT
public:
    MethodCardWidget(const QString &title, const QString &desc, const QString &op_id,
                     QWidget *parent = nullptr);

    const QString &op_id() const { return op_id_; }
    bool is_selected() const { return selected_; }
    /// 选中态：蓝色描边 + 浅蓝底（原型 `.method-card.active`）。
    void set_selected(bool selected);

signals:
    void clicked(const QString &op_id);
    void double_clicked(const QString &op_id);

protected:
    void mousePressEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;

private:
    void apply_style();

    QString op_id_;
    QLabel *title_ = nullptr;
    QLabel *desc_ = nullptr;
    bool selected_ = false;
};

} // namespace shell
} // namespace ui
} // namespace dva
