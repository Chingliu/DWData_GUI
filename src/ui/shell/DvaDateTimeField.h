// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 日期时间选择框（LOG-VIEWER-REDESIGN §5.1，2026-11-27 起改用 Ela 的 picker）。
//
//   点日期按钮 → `ElaCalendarPicker` 自带的日历弹层（选日即提交并收起）
//   点时间按钮 → `ElaRollerPicker` 自带的时/分/秒三列滚轮弹层（「确定」才提交）
//
// 两个弹层容器在本 fork 里都是 `Qt::Popup` 顶层窗（`ElaCalendarPickerContainer` /
// `ElaRollerPickerContainer`）：点外部自动收起。旧版"弹层是子控件、点外部不关"
// 的顾虑（原文见 LOG-VIEWER-REDESIGN §5.1.2）在 fork 里已不存在，所以不再自拼
// `Qt::Popup` + `ElaSpinBox`，直接用 Ela 的控件。
//
// ElaWidgetTools 没有 datetime 控件，两个 picker 只覆盖各自的段；显示文案永远由
// `setDateTime()` 生成，用户不能直接改数字（§5.1.4）。

#pragma once

#include "ElaCalendarPicker.h"
#include "ElaRollerPicker.h"

#include <QDateTime>
#include <QWidget>

namespace dva {
namespace ui {
namespace shell {

/// 日期按钮：弹层与交互都来自 `ElaCalendarPicker`，只是把按钮面的文案改回冻结
/// 格式——上游画 `Y/M/D`，这里画 `yyyy-MM-dd`（未设置画 `——`，灰色）。
class DvaCalendarPicker : public ElaCalendarPicker
{
    Q_OBJECT
public:
    explicit DvaCalendarPicker(QWidget *parent = nullptr);

    /// 按钮面显示的文案（`refresh_text()` 生成，与内部日历的选中日期独立维护）。
    void set_display_text(const QString &text);

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    QString text_;
};

/// 时间按钮：弹层是 `ElaRollerPicker` 的时/分/秒三列滚轮（各自循环，00–23 /
/// 00–59 / 00–59），按钮面画 `HH:mm:ss`——上游按滚轮逐列画，与字段的冻结格式
/// 不一致（未设置画 `——`，灰色）。
class DvaTimeRollerPicker : public ElaRollerPicker
{
    Q_OBJECT
public:
    explicit DvaTimeRollerPicker(QWidget *parent = nullptr);

    void set_display_text(const QString &text);
    /// 程序性写入滚轮当前值（弹层打开时的回显）；不发任何信号。
    void set_current_time(const QTime &time);

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    QString text_;
};

class DvaDateTimeField : public QWidget
{
    Q_OBJECT
public:
    explicit DvaDateTimeField(const QString &caption, QWidget *parent = nullptr);

    /// 本地时间；**无效 QDateTime = 未设置**（显示 `——`，表示该边界不限制）。
    QDateTime dateTime() const { return value_; }
    /// 写入并刷新显示，**不发信号**（`apply_draft_to_widgets` / 跟随 tick 用）。
    /// `notify == true` 时等同"用户选了这个值"：会发 `dateTimeChanged`，过滤区
    /// 据此反查预设——**预设驱动字段**的那次写入必须用默认的 false，否则会回环。
    void setDateTime(const QDateTime &dt, bool notify = false);

    QString caption() const { return caption_; }

    /// 两段当前显示的文本（用例据此断言格式：`yyyy-MM-dd` / `HH:mm:ss`）。
    QString dateText() const;
    QString timeText() const;

    /// 打开时间滚轮层。**不是给页面用的**——点按钮已经连到这里；公开出来
    /// 只为了让用例能走完整链路（不弹真窗口也能验证「确定」写值）。
    void open_time_popup();
    /// 打开日历层（同上，给用例用）。
    void open_date_popup();

Q_SIGNALS:
    /// 日期或时间被**用户**改动（`setDateTime()` 不发）。过滤区据此读回草稿，
    /// 再反查预设（§4.3 第 5 条）。
    void dateTimeChanged(const QDateTime &dt);

private:
    void build_ui();
    void refresh_text();
    void apply(const QDateTime &dt, bool notify);
    /// 把 `value_` 写进两个 picker 的内部状态（日历选中日 / 滚轮当前值）。
    /// 程序性写入必须挡住 picker 的回发信号（见函数体注释）。
    void sync_picker_internals();
    void commit_date(const QDate &date);
    void commit_time(const QTime &time);

    QString caption_;
    QDateTime value_; ///< 本地时间，秒精度

    DvaCalendarPicker *date_picker_ = nullptr;
    DvaTimeRollerPicker *time_picker_ = nullptr;
};

} // namespace shell
} // namespace ui
} // namespace dva
