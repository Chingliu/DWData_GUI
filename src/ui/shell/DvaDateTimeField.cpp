// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 日期时间选择框实现。设计说明见头文件（LOG-VIEWER-REDESIGN §5.1）。
//
// 两段分别用 `ElaCalendarPicker`（日历弹层）与 `ElaRollerPicker`（时/分/秒滚轮
// 弹层），本文件只做三件事：
//   1. 子类把按钮面文案改回冻结格式（`yyyy-MM-dd` / `HH:mm:ss` / 未设置 `——`），
//      上游日历画 `Y/M/D`、滚轮按列画，都不满足字段显示约定；
//   2. 桥接信号：选日即提交（时间保持原值）；滚轮按「确定」才提交；
//   3. 滚轮弹层显示后把顶边夹回屏幕内（上游定位不查屏幕，过滤区靠页顶时弹层
//      顶会被切掉）。日历弹层恒开在按钮下方且带 250ms 位移动画，事后挪会被动画
//      拽回去，不夹（已知限制）。

#include "DvaDateTimeField.h"

#include "ElaDef.h"
#include "ElaTheme.h"

#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QScreen>

namespace dva {
namespace ui {
namespace shell {
namespace {

/// 子类按钮面的公共绘制：圆角边框 + 左侧文案 + 右侧图标。画法对齐上游
/// `ElaCalendarPicker::paintEvent`（同边框 / 悬停底色 / 3px 圆角），只是文案
/// 与图标不写死。`ElaThemeColor` 宏只接受单个枚举名，灰色用 `getThemeColor`
/// 直接取。
void draw_picker_face(QPainter *painter, const QWidget *widget, const QString &text, bool muted,
                      ElaIconType::IconName icon)
{
    const ElaThemeType::ThemeMode mode = eTheme->getThemeMode();
    painter->save();
    painter->setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing);
    QRect base_rect = widget->rect();
    base_rect.adjust(1, 1, -1, -1);
    painter->setPen(ElaThemeColor(mode, BasicBorder));
    painter->setBrush(widget->underMouse() ? ElaThemeColor(mode, BasicHover)
                                           : ElaThemeColor(mode, BasicBase));
    painter->drawRoundedRect(base_rect, 3, 3);

    painter->setPen(eTheme->getThemeColor(
            mode, muted ? ElaThemeType::BasicDetailsText : ElaThemeType::BasicText));
    painter->drawText(base_rect.adjusted(10, 0, 0, 0), Qt::AlignVCenter | Qt::AlignLeft, text);

    QFont icon_font = QFont("ElaAwesome");
    icon_font.setPixelSize(17);
    painter->setFont(icon_font);
    painter->drawText(QRect(base_rect.right() - 25, 0, 15, widget->height()),
                      Qt::AlignVCenter | Qt::AlignRight, QChar(static_cast<unsigned short>(icon)));
    painter->restore();
}

} // namespace

DvaCalendarPicker::DvaCalendarPicker(QWidget *parent) : ElaCalendarPicker(parent)
{
    text_ = QStringLiteral("——");
}

void DvaCalendarPicker::set_display_text(const QString &text)
{
    text_ = text;
    update();
}

void DvaCalendarPicker::paintEvent(QPaintEvent *event)
{
    Q_UNUSED(event);
    QPainter painter(this);
    draw_picker_face(&painter, this, text_, text_ == QStringLiteral("——"),
                     ElaIconType::CalendarRange);
}

DvaTimeRollerPicker::DvaTimeRollerPicker(QWidget *parent) : ElaRollerPicker(parent)
{
    QStringList hours;
    QStringList minutes;
    for (int i = 0; i < 24; ++i) {
        hours << QString(QStringLiteral("%1")).arg(i, 2, 10, QChar('0'));
    }
    for (int i = 0; i < 60; ++i) {
        minutes << QString(QStringLiteral("%1")).arg(i, 2, 10, QChar('0'));
    }
    addRoller(hours); // 时
    addRoller(minutes); // 分
    addRoller(minutes); // 秒
    // 上游每列默认 90px，三列挤不下也太空；40px 装 "00" 绰绰有余。
    for (int i = 0; i < 3; ++i) {
        setRollerWidth(i, 40);
    }
    text_ = QStringLiteral("——");
}

void DvaTimeRollerPicker::set_display_text(const QString &text)
{
    text_ = text;
    update();
}

void DvaTimeRollerPicker::set_current_time(const QTime &time)
{
    const auto padded = [](int value) {
        return QString(QStringLiteral("%1")).arg(value, 2, 10, QChar('0'));
    };
    setCurrentData({ padded(time.hour()), padded(time.minute()), padded(time.second()) });
}

void DvaTimeRollerPicker::paintEvent(QPaintEvent *event)
{
    Q_UNUSED(event);
    QPainter painter(this);
    draw_picker_face(&painter, this, text_, text_ == QStringLiteral("——"), ElaIconType::Clock);
}

DvaDateTimeField::DvaDateTimeField(const QString &caption, QWidget *parent)
    : QWidget(parent), caption_(caption)
{
    build_ui();
    refresh_text();
}

void DvaDateTimeField::build_ui()
{
    // 标题在左（沿用旧胶囊的 32px 固定宽），两个按钮各占 120px 固定宽，右端
    // 留白。总宽 ~280，四列网格的列宽（过滤区在 1280 宽窗口下 ~325）装得下；
    // 按钮不随列拉伸——上游把日历/滚轮弹层定位绑定在按钮自身几何上，拉伸会把
    // 弹层离字太远。
    auto *row = new QHBoxLayout(this);
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(6);

    auto *caption = new QLabel(caption_, this);
    caption->setStyleSheet(QStringLiteral("font-size: 12px; color: %1;")
                                   .arg(eTheme->getThemeColor(eTheme->getThemeMode(),
                                                              ElaThemeType::BasicDetailsText)
                                                .name()));
    caption->setFixedWidth(32);
    row->addWidget(caption);

    date_picker_ = new DvaCalendarPicker(this);
    date_picker_->setObjectName(QStringLiteral("datetime.date_picker"));
    row->addWidget(date_picker_);

    time_picker_ = new DvaTimeRollerPicker(this);
    time_picker_->setObjectName(QStringLiteral("datetime.time_picker"));
    row->addWidget(time_picker_);
    row->addStretch(1);

    // 选日即提交并收起（弹层由 picker 自己收，`onCalendarSelectedDateChanged`）：
    // 日历那一格点下去，用户预期已经生效。时间部分保持原值（`commit_date`）。
    connect(date_picker_, &ElaCalendarPicker::selectedDateChanged, this,
            [this](QDate date) { commit_date(date); });
    // 滚轮的 `currentDataChanged` 只在「确定」时发（`onOverButtonClicked`）；
    // 「取消」或点外部由容器把滚轮还原到打开时的值，不产生提交。
    connect(time_picker_, &ElaRollerPicker::currentDataChanged, this,
            [this](const QStringList &data) {
                commit_time(
                        QTime(data.value(0).toInt(), data.value(1).toInt(), data.value(2).toInt()));
            });
    // 上游把滚轮层定位在按钮上方 107px 处且不查屏幕：过滤区靠页顶时弹层顶会被
    // 切掉。这里在它的定位槽跑完之后（connect 顺序 = 注册顺序）把顶边夹回屏幕。
    // 容器类（`ElaRollerPickerContainer`）没导出符号（头文件不带 ELA_EXPORT），
    // 只能按 objectName 找——两个弹层容器上游都叫 "ElaCalendarPickerContainer"，
    // 必须限定在各自的 picker 子树里找。
    connect(time_picker_, &QPushButton::clicked, this, [this]() {
        QWidget *popup =
                time_picker_->findChild<QWidget *>(QStringLiteral("ElaCalendarPickerContainer"));
        if (popup == nullptr || !popup->isVisible()) {
            return;
        }
        const QScreen *screen = popup->screen();
        if (screen == nullptr) {
            return;
        }
        const QRect available = screen->availableGeometry();
        QPoint pos = popup->pos();
        if (pos.y() < available.top()) {
            // 顶上放不下就挪到按钮下方。
            pos.setY(time_picker_->mapToGlobal(QPoint(0, time_picker_->height() + 4)).y());
        }
        pos.setY(qMax(pos.y(), available.top()));
        if (pos.x() + popup->width() > available.right()) {
            pos.setX(available.right() - popup->width());
        }
        pos.setX(qMax(pos.x(), available.left()));
        popup->move(pos);
    });
}

void DvaDateTimeField::refresh_text()
{
    date_picker_->set_display_text(dateText());
    time_picker_->set_display_text(timeText());
}

QString DvaDateTimeField::dateText() const
{
    return value_.isValid() ? value_.toString(QStringLiteral("yyyy-MM-dd")) : QStringLiteral("——");
}

QString DvaDateTimeField::timeText() const
{
    return value_.isValid() ? value_.toString(QStringLiteral("HH:mm:ss")) : QStringLiteral("——");
}

void DvaDateTimeField::apply(const QDateTime &dt, bool notify)
{
    // 毫秒一律归零：边界只到秒（§5.1.4）。值也必须是秒精度，否则"显示没变、
    // 值变了"会让脏检测与跟随 tick 互相打架。时区归一到本地：调用方可能传
    // `fromMSecsSinceEpoch()`（UTC spec，结果记录页的毫秒时间戳就这么来），
    // 不归一的话显示层会按 UTC 墙钟打印。
    QDateTime normalized;
    if (dt.isValid()) {
        normalized = QDateTime(dt.date(),
                               QTime(dt.time().hour(), dt.time().minute(), dt.time().second()),
                               dt.timeSpec())
                             .toLocalTime();
    }
    const bool changed = normalized != value_;
    value_ = normalized;
    sync_picker_internals();
    refresh_text();
    if (notify && changed) {
        Q_EMIT dateTimeChanged(value_);
    }
}

void DvaDateTimeField::setDateTime(const QDateTime &dt, bool notify)
{
    apply(dt, notify);
}

void DvaDateTimeField::sync_picker_internals()
{
    // 程序性写入也会被 picker 当成"用户选择"发回来（`ElaCalendarPicker::
    // setSelectedDate` 无条件重发 `selectedDateChanged`，滚轮的 `setCurrentData`
    // 会经 `ElaRoller::currentDataChanged` 转成 `currentDataSelectionChanged`）。
    // `QSignalBlocker` 挡住回发，"预设驱动字段"才不会回环；两个信号本类都没接
    // `currentDataSelectionChanged`，但挡住日历那条就够触发回环了，两条一起挡。
    const QSignalBlocker block_date(date_picker_);
    const QSignalBlocker block_time(time_picker_);
    date_picker_->setSelectedDate(value_.isValid() ? value_.date() : QDate::currentDate());
    time_picker_->set_current_time(value_.isValid() ? value_.time() : QTime(0, 0, 0));
}

void DvaDateTimeField::commit_date(const QDate &date)
{
    if (!date.isValid()) {
        return;
    }
    // 只点了日期：时间部分保持原值（§5.1.2）；未设置时从 00:00:00 起。
    const QTime time = value_.isValid() ? value_.time() : QTime(0, 0, 0);
    apply(QDateTime(date, time), true);
}

void DvaDateTimeField::commit_time(const QTime &time)
{
    if (!time.isValid()) {
        return;
    }
    const QDate date = value_.isValid() ? value_.date() : QDate::currentDate();
    apply(QDateTime(date, time), true);
}

void DvaDateTimeField::open_time_popup()
{
    time_picker_->click();
}

void DvaDateTimeField::open_date_popup()
{
    date_picker_->click();
}

} // namespace shell
} // namespace ui
} // namespace dva
