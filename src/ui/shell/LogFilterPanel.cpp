// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 日志查询条件区实现。语义见头文件与 LOG-VIEWER-REDESIGN.md §4。

#include "LogFilterPanel.h"

#include "DvaDateTimeField.h"
#include "DvaStatusPalette.h"
#include "LogEventCatalog.h"
#include "DvaWidgets.h"

#include "ElaCheckBox.h"
#include "ElaComboBox.h"
#include "ElaLineEdit.h"
#include "ElaMultiSelectComboBox.h"
#include "ElaPushButton.h"
#include "ElaTheme.h"

#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QSignalBlocker>
#include <QTimer>
#include <QVBoxLayout>

namespace dva {
namespace ui {
namespace shell {
namespace {

using dva::log::reader::Channel;
using dva::log::reader::Level;

QString theme_color_name(ElaThemeType::ThemeColor c)
{
    return eTheme->getThemeColor(eTheme->getThemeMode(), c).name();
}

QString level_label(Level lv)
{
    switch (lv) {
    case Level::trace:
        return QStringLiteral("跟踪");
    case Level::debug:
        return QStringLiteral("调试");
    case Level::info:
        return QStringLiteral("信息");
    case Level::warn:
        return QStringLiteral("警告");
    case Level::error:
        return QStringLiteral("错误");
    case Level::critical:
        return QStringLiteral("致命");
    }
    return QStringLiteral("信息");
}

QString channel_label(Channel ch)
{
    return (ch == Channel::diag) ? QStringLiteral("诊断日志") : QStringLiteral("运行日志");
}

/// `LOG-DESIGN` §3.2 的冻结分类 → 中文标签（§6 的表）。**逐条对照文档写死**，
/// 不做"没登记就猜一个"的兜底：分类是冻结集合，漏一个说明文档与代码已经分叉，
/// 那种情况该在评审里看见，而不是被一个 `return cat;` 悄悄盖住。
/// 返回空串表示"不在冻结集合内"（例如老日志里的自定义 cat），调用方原样显示。
QString category_label(const QString &cat)
{
    static const struct
    {
        const char *key;
        const char *label;
    } kLabels[] = {
        { "app", "应用" },    { "ui", "界面" },         { "io", "读写" },   { "engine", "引擎" },
        { "store", "数据" },  { "bridge", "插件边界" }, { "task", "任务" }, { "platform", "平台" },
        { "plugin", "插件" }, { "diag", "诊断" },
    };
    for (const auto &entry : kLabels) {
        if (cat == QLatin1String(entry.key)) {
            return QString::fromUtf8(entry.label);
        }
    }
    return QString();
}

struct PresetEntry
{
    TimePreset preset;
    const char *label;
};

const PresetEntry kPresets[] = {
    { TimePreset::kLast15Min, "最近 15 分钟" },
    { TimePreset::kLastHour, "最近 1 小时" },
    { TimePreset::kLast8h, "最近 8 小时" },
    { TimePreset::kLast24h, "最近 24 小时" },
    { TimePreset::kToday, "今天" },
    { TimePreset::kYesterday, "昨天" },
    { TimePreset::kAll, "全部时间" },
    { TimePreset::kCustom, "自定义…" },
};

QLabel *hint_label(const QString &text, QWidget *parent)
{
    auto *l = new QLabel(text, parent);
    l->setWordWrap(true);
    l->setStyleSheet(QStringLiteral("font-size: 12px; color: %1;")
                             .arg(theme_color_name(ElaThemeType::BasicDetailsText)));
    return l;
}

} // namespace

bool FilterDraft::operator==(const FilterDraft &o) const
{
    // 区间**始终**参与比较（§4.3）：预设驱动字段后，字段值就是条件本身。
    // 否则"选了「最近 1 小时」但字段显示 3 小时前的值"这种不一致会被判成没改动。
    return levels == o.levels && channels == o.channels && categories == o.categories
            && events == o.events && tasks == o.tasks && modules == o.modules
            && sessions == o.sessions && span_ids == o.span_ids && text == o.text
            && preset == o.preset && time_from == o.time_from && time_to == o.time_to;
}

bool FilterDraft::has_narrowing() const
{
    return !levels.isEmpty() || !channels.isEmpty() || !categories.isEmpty() || !events.isEmpty()
            || !tasks.isEmpty() || !modules.isEmpty() || !sessions.isEmpty() || !span_ids.isEmpty()
            || !text.isEmpty() || preset != TimePreset::kAll;
}

/// 归一到「本地墙钟、秒精度」。`QDateTime::currentDateTime().addSecs(-3600)`
/// 在 Windows 上会变成 `Qt::OffsetFromUTC`，界面里再被 `setDateTime()` 转一遍时
/// 值就对不上（用例断言秒级精度时先撞上）；毫秒同理会让显示与值不一致，也会
/// 让「结束时间」漏掉同秒内的最后几条（§4.3）。预设与跟随 tick 共用这一份。
QDateTime local_second(const QDateTime &now)
{
    const QDateTime local_now = (now.isValid() ? now : QDateTime::currentDateTime()).toLocalTime();
    return QDateTime(local_now.date(),
                     QTime(local_now.time().hour(), local_now.time().minute(),
                           local_now.time().second()),
                     Qt::LocalTime);
}

void resolve_preset(TimePreset preset, const QDateTime &now, QDateTime *from, QDateTime *to)
{
    const QDateTime end = local_second(now);
    QDateTime begin;
    QDateTime finish = end;
    switch (preset) {
    case TimePreset::kLast15Min:
        begin = end.addSecs(-15 * 60);
        break;
    case TimePreset::kLastHour:
        begin = end.addSecs(-60 * 60);
        break;
    case TimePreset::kLast8h:
        begin = end.addSecs(-8 * 60 * 60);
        break;
    case TimePreset::kLast24h:
        begin = end.addSecs(-24 * 60 * 60);
        break;
    case TimePreset::kToday:
        // 「今天」= 本地 00:00 → now。"结束到 23:59:59"没有意义：未来不会有日志，
        // 显示一个未来的终点反而让人以为筛到明天（§4.3 表第二列）。
        begin = QDateTime(end.date(), QTime(0, 0, 0), Qt::LocalTime);
        break;
    case TimePreset::kYesterday:
        begin = QDateTime(end.date().addDays(-1), QTime(0, 0, 0), Qt::LocalTime);
        finish = QDateTime(end.date().addDays(-1), QTime(23, 59, 59), Qt::LocalTime);
        break;
    case TimePreset::kAll:
    case TimePreset::kCustom:
        break;
    }
    if (from != nullptr) {
        *from = begin;
    }
    if (to != nullptr) {
        *to = finish;
    }
}

void apply_preset(FilterDraft &draft, TimePreset preset, const QDateTime &now)
{
    draft.preset = preset;
    if (preset == TimePreset::kAll || preset == TimePreset::kCustom) {
        // 「全部时间」= 不限制，两端都空；「自定义…」是字段值的回显，不该被重算。
        draft.time_from = QDateTime();
        draft.time_to = QDateTime();
        return;
    }
    QDateTime from;
    QDateTime to;
    resolve_preset(preset, now, &from, &to);
    draft.time_from = from;
    draft.time_to = to;
}

TimePreset match_preset(const QDateTime &from, const QDateTime &to, const QDateTime &now)
{
    if (!from.isValid() && !to.isValid()) {
        return TimePreset::kAll;
    }
    // 「今天 / 昨天」的起点和终点都是 0 点 / 23:59:59，与 now 的时刻无关，按值比。
    if (from == QDateTime(now.date(), QTime(0, 0, 0)) && to == now) {
        return TimePreset::kToday;
    }
    if (from == QDateTime(now.date().addDays(-1), QTime(0, 0, 0))
        && to == QDateTime(now.date().addDays(-1), QTime(23, 59, 59))) {
        return TimePreset::kYesterday;
    }
    // 「最近 N」：用户手选的值几乎不可能刚好等于 `now - Δ`，所以比较**时长**，
    // 并允许结束时间与 now 差几秒（选完再回车就会过去一两秒）。
    if (from.isValid() && to.isValid() && qAbs(to.secsTo(now)) <= 2) {
        const qint64 span = from.secsTo(to);
        const TimePreset recent[] = { TimePreset::kLast15Min, TimePreset::kLastHour,
                                      TimePreset::kLast8h, TimePreset::kLast24h };
        for (TimePreset preset : recent) {
            QDateTime expect_from;
            QDateTime expect_to;
            resolve_preset(preset, now, &expect_from, &expect_to);
            if (span == expect_from.secsTo(expect_to)) {
                return preset;
            }
        }
    }
    return TimePreset::kCustom;
}

QString local_to_utc_iso(const QDateTime &local)
{
    if (!local.isValid()) {
        return QString();
    }
    // 格式与 `Log.h` 写出来的一致：毫秒三位 + Z（LOG-DESIGN §3.1）。读取侧按字典序
    // 与时间序比较，少一位毫秒会让同秒内的边界判断偏掉。
    return local.toUTC().toString(QStringLiteral("yyyy-MM-dd'T'HH:mm:ss.zzz'Z'"));
}

TimeRangeUtc draft_time_range_utc(const FilterDraft &draft, const QDateTime &now)
{
    TimeRangeUtc out;
    // 预设不再决定"看不看字段值"：草稿里的起止就是条件（预设只是重算它的入口，
    // §4.3）。所以这里只按草稿值换算——已应用条件不会因"现在几点"而漂移。
    if (!draft.time_from.isValid() && !draft.time_to.isValid()) {
        return out; // 「全部时间」：两端都空
    }
    if (draft.time_from.isValid() && draft.time_to.isValid() && draft.time_from > draft.time_to) {
        out.reason = LocalReason::kNoRange;
        return out;
    }
    out.from = local_to_utc_iso(draft.time_from);
    out.to = local_to_utc_iso(draft.time_to);
    if (draft.preset == TimePreset::kAll || draft.preset == TimePreset::kCustom) {
        return out;
    }
    // 相对预设下的**单边**（例如刚清掉一端）不合法：预设保证两端都有值。
    if (!draft.time_from.isValid() || !draft.time_to.isValid()) {
        QDateTime from;
        QDateTime to;
        resolve_preset(draft.preset, now, &from, &to);
        out.from = local_to_utc_iso(from);
        out.to = local_to_utc_iso(to);
    }
    return out;
}

LogFilterPanel::LogFilterPanel(QWidget *parent) : QWidget(parent)
{
    // 首屏（§4.3 第 1 条）：默认「最近 1 小时」，**两个字段就有真值**
    // （`now-1h ~ now`），不再是"未设置（不限制）"。
    apply_preset(draft_, draft_.preset, QDateTime::currentDateTime());
    build_ui();
    apply_draft_to_widgets();
    update_time_hint();
    applied_ = draft_;
    update_dirty_hint();
    update_chips();
}

void LogFilterPanel::build_ui()
{
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(6);
    outer->addWidget(build_basic_row());
    outer->addWidget(build_advanced_row());
    outer->addWidget(build_action_row());
}

QWidget *LogFilterPanel::build_basic_row()
{
    auto *row = new QWidget(this);
    auto *h = new QHBoxLayout(row);
    h->setContentsMargins(0, 0, 0, 0);
    h->setSpacing(8);

    level_ = new ElaComboBox(row);
    level_->setObjectName(QStringLiteral("log.filter.level"));
    level_->addItem(QStringLiteral("全部级别"), QString());
    for (const char *lv : { "trace", "debug", "info", "warn", "error", "critical" }) {
        const Level parsed = dva::log::reader::level_from_name(lv, nullptr);
        level_->addItem(level_label(parsed), QString::fromUtf8(lv));
    }

    channel_ = new ElaComboBox(row);
    channel_->setObjectName(QStringLiteral("log.filter.channel"));
    channel_->addItem(QStringLiteral("全部通道"), QString());
    channel_->addItem(channel_label(Channel::log), QStringLiteral("log"));
    channel_->addItem(channel_label(Channel::diag), QStringLiteral("diag"));

    preset_ = new ElaComboBox(row);
    preset_->setObjectName(QStringLiteral("log.filter.time_preset"));
    for (const PresetEntry &e : kPresets) {
        preset_->addItem(QString::fromUtf8(e.label), static_cast<int>(e.preset));
    }

    text_ = new ElaLineEdit(row);
    text_->setObjectName(QStringLiteral("log.filter.text"));
    text_->setClearButtonEnabled(true);
    text_->setPlaceholderText(QStringLiteral("搜索消息内容（大小写不敏感）"));

    h->addWidget(level_);
    h->addWidget(channel_);
    h->addWidget(preset_);
    h->addWidget(text_, 1);

    // 起止时间不再在这一行另起两层：它们落进 `build_advanced_row()` 的网格，
    // 与六个多维下拉拼成整齐的三行条件区（2026-11-09 版面）。字段始终显示，
    // 预设是"重算字段值"的入口而不是显示开关（§4.3）。

    // 切预设 → 起止字段按新预设重算（§4.3 表 + 第 3 条），**不自动查询**。
    connect(preset_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int) {
        const TimePreset preset = static_cast<TimePreset>(preset_->currentData().toInt());
        if (preset != TimePreset::kCustom) {
            // 「自定义…」是字段值不匹配任何预设时的回显示，不是可点的档：
            // 用户选到它不做任何重算（字段保持现状）。
            draft_.preset = preset;
            apply_preset(draft_, preset, QDateTime::currentDateTime());
            write_time_to_widgets();
        } else {
            draft_.preset = TimePreset::kCustom;
        }
        update_time_hint();
        read_widgets_into_draft();
        update_dirty_hint();
    });
    connect(level_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int) {
        read_widgets_into_draft();
        update_dirty_hint();
    });
    connect(channel_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int) {
        read_widgets_into_draft();
        update_dirty_hint();
    });
    connect(text_, &QLineEdit::textChanged, this, [this](const QString &) {
        read_widgets_into_draft();
        update_dirty_hint();
    });
    // 搜索框回车 = 查询（§4.1）。
    connect(text_, &QLineEdit::returnPressed, this, &LogFilterPanel::request_query);
    return row;
}

QWidget *LogFilterPanel::build_advanced_row()
{
    auto *grid = new QWidget(this);
    grid->setObjectName(QStringLiteral("log.filter.advanced_grid"));
    auto *g = new QGridLayout(grid);
    g->setContentsMargins(0, 0, 0, 0);
    g->setHorizontalSpacing(8);
    g->setVerticalSpacing(6);
    // 四列等宽：下拉与两个日期时间字段的尺寸本来不同，不给相同 stretch 的话
    // 第 3/4 列会被撑歪，"整齐的三行"就只剩个说法。
    for (int c = 0; c < 4; ++c) {
        g->setColumnStretch(c, 1);
    }

    struct Field
    {
        ElaMultiSelectComboBox **target;
        const char *name;
        const char *caption;
        int row;
        int column;
    };
    const Field fields[] = {
        { &session_, "log.filter.sessions", "会话", 0, 0 },
        { &category_, "log.filter.categories", "分类", 0, 1 },
        { &event_, "log.filter.events", "事件", 0, 2 },
        { &task_, "log.filter.tasks", "任务", 0, 3 },
        { &module_, "log.filter.modules", "模块", 1, 0 },
        { &span_, "log.filter.spans", "Span", 1, 1 },
    };
    for (const Field &f : fields) {
        auto *combo = new ElaMultiSelectComboBox(grid);
        combo->setObjectName(QString::fromUtf8(f.name));
        // 第一项是"不选"的占位：Ela 的多选下拉默认选中第 0 项，不占位的话
        // 构造完就等于"已选了第一项"。
        combo->addItem(QStringLiteral("全部%1").arg(QString::fromUtf8(f.caption)));
        combo->setToolTip(QStringLiteral("%1（可多选；同一维度多选之间是「或」）")
                                  .arg(QString::fromUtf8(f.caption)));
        connect(combo, &QComboBox::currentTextChanged, this, [this](const QString &) {
            read_widgets_into_draft();
            update_dirty_hint();
        });
        *f.target = combo;
        g->addWidget(combo, f.row, f.column);
    }

    // 起止时间（§4.3）：始终显示，`yyyy-MM-dd` + `HH:mm:ss` 两段。2026-11-09
    // 起它们不再单独占两行，而是放到「全部事件」「全部任务」正下方，和
    // 「全部模块」「全部Span」拼成完整的一行，条件区一共三行。
    // 每列留足宽度：字段被挤窄时日期段会被截成 "2026-11-08 1…"。
    time_from_ = new DvaDateTimeField(QStringLiteral("起始"), grid);
    time_from_->setObjectName(QStringLiteral("log.filter.time_from"));
    time_to_ = new DvaDateTimeField(QStringLiteral("结束"), grid);
    time_to_->setObjectName(QStringLiteral("log.filter.time_to"));
    g->addWidget(time_from_, 1, 2);
    g->addWidget(time_to_, 1, 3);

    // 用户手改字段：读回草稿，再让预设下拉跟着字段走（§4.3 第 5 条）。
    connect(time_from_, &DvaDateTimeField::dateTimeChanged, this, [this](const QDateTime &) {
        read_widgets_into_draft();
        sync_preset_from_fields();
        update_dirty_hint();
    });
    connect(time_to_, &DvaDateTimeField::dateTimeChanged, this, [this](const QDateTime &) {
        read_widgets_into_draft();
        sync_preset_from_fields();
        update_dirty_hint();
    });

    time_hint_ = hint_label(QString(), grid);
    time_hint_->setObjectName(QStringLiteral("log.filter.time_hint"));
    time_hint_->setStyleSheet(
            QStringLiteral("font-size: 12px; color: %1;")
                    .arg(status_colors(StatusKind::kDanger,
                                       eTheme->getThemeMode() == ElaThemeType::Dark)
                                 .fg.name()));
    // 只在「起始晚于结束」时显示；隐藏的 QLabel 在 QGridLayout 里 isEmpty()，
    // 不会白占一行。跨两列是让它落在起止字段正下方，出错时一眼能对上。
    g->addWidget(time_hint_, 2, 2, 1, 2);

    connect(event_, &ElaMultiSelectComboBox::currentTextListChanged, this,
            [this](const QStringList &) { on_event_selection_changed(); });
    // 分类 → 事件 级联（§6 末，按推荐方案实现）：改了分类就重建事件候选，
    // 只列该分类下登记过的事件。**不自动改条件**——只是缩小可选项，
    // 已选事件由 `reload_event_items` 保留为「（当前无命中）」，用户自己决定留不留。
    connect(category_, &ElaMultiSelectComboBox::currentTextListChanged, this,
            [this](const QStringList &) { reload_event_items(); });
    return grid;
}

QWidget *LogFilterPanel::build_action_row()
{
    auto *row = new QWidget(this);
    auto *v = new QVBoxLayout(row);
    v->setContentsMargins(0, 0, 0, 0);
    v->setSpacing(6);

    chips_ = new QLabel(row);
    chips_->setObjectName(QStringLiteral("log.filter.chips"));
    chips_->setWordWrap(true);

    dirty_hint_ = hint_label(QString(), row);
    dirty_hint_->setObjectName(QStringLiteral("log.filter.dirty_hint"));

    summary_ = new QLabel(row);
    summary_->setObjectName(QStringLiteral("log.filter.summary"));
    summary_->setWordWrap(true);

    query_btn_ = new ElaPushButton(QStringLiteral("查询"), row);
    query_btn_->setObjectName(QStringLiteral("log.filter.query"));
    query_btn_->setDefault(true);
    connect(query_btn_, &QPushButton::clicked, this, &LogFilterPanel::request_query);

    reset_btn_ = new ElaPushButton(QStringLiteral("重置"), row);
    reset_btn_->setObjectName(QStringLiteral("log.filter.reset"));
    connect(reset_btn_, &QPushButton::clicked, this, [this]() {
        // 重置**不自动查询**（§4.1）：把结果清空会是意外动作，只提示"点查询生效"。
        draft_ = FilterDraft();
        // 时间也要回到默认：「最近 1 小时」按 now 重算，字段不是空的（§4.1 / §4.3）。
        apply_preset(draft_, draft_.preset, QDateTime::currentDateTime());
        apply_draft_to_widgets();
        update_dirty_hint();
    });

    follow_check_ = new ElaCheckBox(QStringLiteral("实时跟随（2 秒）"), row);
    follow_check_->setObjectName(QStringLiteral("log.filter.follow"));
    connect(follow_check_, &QCheckBox::toggled, this, [this](bool enabled) {
        set_follow(enabled);
        Q_EMIT followToggled(enabled);
    });

    // 1 秒时间推进（§4.2 / §4.3 第 4 条）：**只动时间字段，不读日志**。
    // 读日志仍是页面的 2 秒增量 worker——两个定时器各管一件事，谁都不驱动对方。
    tick_timer_ = new QTimer(this);
    tick_timer_->setTimerType(Qt::VeryCoarseTimer);
    tick_timer_->setInterval(1000);
    connect(tick_timer_, &QTimer::timeout, this,
            [this]() { tick_follow(QDateTime::currentDateTime()); });

    auto *chips_row = new QWidget(row);
    auto *ch = new QHBoxLayout(chips_row);
    ch->setContentsMargins(0, 0, 0, 0);
    ch->setSpacing(8);
    ch->addWidget(chips_, 1);
    ch->addWidget(dirty_hint_);

    auto *buttons = new QWidget(row);
    auto *bh = new QHBoxLayout(buttons);
    bh->setContentsMargins(0, 0, 0, 0);
    bh->setSpacing(8);
    bh->addWidget(summary_, 1);
    bh->addWidget(query_btn_);
    bh->addWidget(reset_btn_);
    bh->addWidget(follow_check_);

    v->addWidget(chips_row);
    v->addWidget(buttons);
    return row;
}

void LogFilterPanel::read_widgets_into_draft()
{
    draft_.levels.clear();
    const QString level_value = level_->currentData().toString();
    if (!level_value.isEmpty()) {
        bool ok = true;
        const Level lv = dva::log::reader::level_from_name(level_value.toStdString(), &ok);
        if (ok) {
            draft_.levels.push_back(lv);
        }
    }
    draft_.channels.clear();
    const QString channel_value = channel_->currentData().toString();
    if (channel_value == QStringLiteral("diag")) {
        draft_.channels.push_back(Channel::diag);
    } else if (channel_value == QStringLiteral("log")) {
        draft_.channels.push_back(Channel::log);
    }
    draft_.preset = static_cast<TimePreset>(preset_->currentData().toInt());
    draft_.text = text_->text();
    // 多选下拉：第 0 项是"全部xxx"占位，不算一个值。按**真实值**取（`itemData`），
    // 不按显示文本——文本会带"（无命中）"之类的装饰。
    const auto multi_by_index = [](const ElaMultiSelectComboBox *combo) {
        QStringList out;
        const QList<int> indexes = combo->getCurrentSelectionIndex();
        for (int i : indexes) {
            if (i == 0) {
                continue; // 占位项
            }
            out << combo->itemData(i).toString();
        }
        return out;
    };
    draft_.sessions = multi_by_index(session_);
    draft_.categories = multi_by_index(category_);
    draft_.events = multi_by_index(event_);
    draft_.tasks = multi_by_index(task_);
    draft_.modules = multi_by_index(module_);
    draft_.span_ids = multi_by_index(span_);
    // 时间不再手打字符串：`DvaDateTimeField` 给的就是**本地 `QDateTime`**，
    // 不存在"格式错"这种状态了（§4.3）。唯一还要拦的是"起始晚于结束"，
    // 在 `update_time_hint()` / `commit()` 里判。
    draft_.time_from = time_from_->dateTime();
    draft_.time_to = time_to_->dateTime();
}

void LogFilterPanel::apply_draft_to_widgets()
{
    const QSignalBlocker b0(level_);
    const QSignalBlocker b1(channel_);
    const QSignalBlocker b2(preset_);
    const QSignalBlocker b3(text_);
    const QSignalBlocker b4(session_);
    const QSignalBlocker b5(category_);
    const QSignalBlocker b6(event_);
    const QSignalBlocker b7(task_);
    const QSignalBlocker b8(module_);
    const QSignalBlocker b9(span_);

    const int level_index = draft_.levels.isEmpty()
            ? 0
            : level_->findData(
                      QString::fromUtf8(dva::log::reader::level_name(draft_.levels.front())));
    level_->setCurrentIndex(level_index < 0 ? 0 : level_index);
    const int channel_index = draft_.channels.isEmpty()
            ? 0
            : channel_->findData(draft_.channels.front() == Channel::diag ? QStringLiteral("diag")
                                                                          : QStringLiteral("log"));
    channel_->setCurrentIndex(channel_index < 0 ? 0 : channel_index);
    const int preset_index = preset_->findData(static_cast<int>(draft_.preset));
    preset_->setCurrentIndex(preset_index < 0 ? 0 : preset_index);
    text_->setText(draft_.text);
    const auto select = [](ElaMultiSelectComboBox *combo, const QStringList &values) {
        QList<int> indexes{ 0 };
        for (const QString &v : values) {
            for (int i = 1; i < combo->count(); ++i) {
                if (combo->itemData(i).toString() == v) {
                    indexes.append(i);
                    break;
                }
            }
        }
        combo->setCurrentSelection(indexes);
    };
    select(session_, draft_.sessions);
    select(category_, draft_.categories);
    select(event_, draft_.events);
    select(task_, draft_.tasks);
    select(module_, draft_.modules);
    select(span_, draft_.span_ids);
    write_time_to_widgets();
}

void LogFilterPanel::write_time_to_widgets()
{
    // 起止字段是草稿的**视图**：预设重算了草稿，"全部时间"把草稿置空，用户手选
    // 则草稿里就是用户的值。三条路径到这一步都一样，所以这里不做任何预设分支。
    time_from_->setDateTime(draft_.time_from);
    time_to_->setDateTime(draft_.time_to);
}

void LogFilterPanel::sync_preset_from_fields()
{
    // 用户改了字段 → 预设下拉跟着走（§4.3 第 5 条）：能对上某一档就切过去，
    // 否则切「自定义…」。这样下拉永远不会和字段显示矛盾。
    const TimePreset matched =
            match_preset(draft_.time_from, draft_.time_to, QDateTime::currentDateTime());
    if (matched == draft_.preset) {
        update_time_hint();
        return;
    }
    const int index = preset_->findData(static_cast<int>(matched));
    {
        const QSignalBlocker blocker(preset_);
        if (index >= 0) {
            preset_->setCurrentIndex(index);
        }
    }
    draft_.preset = matched;
    update_time_hint();
}

void LogFilterPanel::update_time_hint()
{
    // 只拦"起始晚于结束"（§4.3 第 7 条）：UI 侧拦下并禁用「查询」，
    // 不再依赖后台返回错误。
    const bool bad = draft_.time_from.isValid() && draft_.time_to.isValid()
            && draft_.time_from > draft_.time_to;
    time_hint_->setText(bad ? QStringLiteral("起始晚于结束") : QString());
    time_hint_->setVisible(bad);
    if (query_btn_ != nullptr) {
        query_btn_->setEnabled(!busy_ && !bad);
    }
    if (reset_btn_ != nullptr) {
        reset_btn_->setEnabled(!busy_);
    }
}

void LogFilterPanel::update_dirty_hint()
{
    update_time_hint();
    const bool dirty = draft_ != applied_;
    // 文案里带「查询」两个字，用例据此断言"改了没查会提示"（判据 A2 的伴生）。
    dirty_hint_->setText(dirty ? QStringLiteral("条件已修改，点「查询」生效") : QString());
    // 按钮文案变 `查询 •`：不靠颜色也看得出"有未提交的改动"。
    query_btn_->setText(dirty ? QStringLiteral("查询 •") : QStringLiteral("查询"));
    query_btn_->setToolTip(dirty ? QStringLiteral("条件已修改，点「查询」生效") : QString());
    update_chips();
}

QStringList LogFilterPanel::applied_chips() const
{
    QStringList out;
    if (!applied_.levels.isEmpty()) {
        out << QStringLiteral("级别 %1").arg(level_label(applied_.levels.front()));
    }
    if (!applied_.channels.isEmpty()) {
        out << QStringLiteral("通道 %1").arg(channel_label(applied_.channels.front()));
    }
    if (applied_.preset != TimePreset::kAll) {
        // 区间直接取已应用值；跟随中由 `tick_follow` 同步推进它，不在这里按
        // "现在"另算一遍——chips、字段和后台用的必须是同一个区间。
        const QDateTime &from = applied_.time_from;
        const QDateTime &to = applied_.time_to;
        QString range;
        if (from.isValid() && to.isValid()) {
            range = (from.date() == to.date())
                    ? QStringLiteral("（%1–%2）")
                              .arg(from.toString(QStringLiteral("MM-dd HH:mm")),
                                   to.toString(QStringLiteral("HH:mm")))
                    : QStringLiteral("（%1 – %2）")
                              .arg(from.toString(QStringLiteral("MM-dd HH:mm")),
                                   to.toString(QStringLiteral("MM-dd HH:mm")));
        }
        QString label = preset_->itemText(preset_->findData(static_cast<int>(applied_.preset)));
        if (applied_.preset == TimePreset::kCustom) {
            label = QStringLiteral("自定义");
        }
        // 自定义区间现在也会走（只有结束跟 now），同样要标「跟随中」，
        // 否则用户会以为结束字段自己乱跳（§4.3 第 8 条）。
        const bool walking = applied_.preset != TimePreset::kYesterday
                && applied_.preset != TimePreset::kAll;
        if (follow_enabled_ && walking) {
            // 跟随中给出明确标记：这时区间每秒在变，不标出来
            // 用户会以为"时间显示坏了"。
            label = QStringLiteral("%1（跟随中）").arg(label);
        }
        out << QStringLiteral("%1%2").arg(label, range);
    }
    if (!applied_.text.isEmpty()) {
        out << QStringLiteral("文本 \"%1\"").arg(applied_.text);
    }
    const auto add_multi = [&out](const QStringList &values, const QString &label) {
        if (values.isEmpty()) {
            return;
        }
        QString text = QStringLiteral("%1 %2").arg(label, values.value(0));
        if (values.size() > 1) {
            text += QStringLiteral(" +%1").arg(values.size() - 1);
        }
        out << text;
    };
    add_multi(applied_.sessions, QStringLiteral("会话"));
    add_multi(applied_.categories, QStringLiteral("分类"));
    add_multi(applied_.events, QStringLiteral("事件"));
    add_multi(applied_.tasks, QStringLiteral("任务"));
    add_multi(applied_.modules, QStringLiteral("模块"));
    add_multi(applied_.span_ids, QStringLiteral("Span"));
    return out;
}

void LogFilterPanel::update_chips()
{
    applied_chips_text_ = applied_chips().join(QStringLiteral("   ·   "));
    chips_->setText(applied_chips_text_.isEmpty()
                            ? QStringLiteral("已应用：无（全部记录）")
                            : QStringLiteral("已应用：%1").arg(applied_chips_text_));
    chips_->setStyleSheet(QStringLiteral("font-size: 12px; color: %1;")
                                  .arg(theme_color_name(ElaThemeType::BasicDetailsText)));
}

bool LogFilterPanel::commit(bool *changed)
{
    read_widgets_into_draft();
    // 时间只可能是"起始晚于结束"（字段不接受手打，没有格式错这一说）。
    // 预设下起止由 `apply_preset` 保证，所以这里不区分 preset。
    if (draft_.time_from.isValid() && draft_.time_to.isValid()
        && draft_.time_from > draft_.time_to) {
        set_summary_error(QStringLiteral("时间范围无效：起始晚于结束"));
        return false;
    }
    if (changed != nullptr) {
        *changed = draft_ != applied_;
    }
    applied_ = draft_;
    update_dirty_hint();
    return true;
}

void LogFilterPanel::request_query()
{
    read_widgets_into_draft();
    Q_EMIT queryRequested();
}

/// 「缺该字段」在列表里的显示写法；`itemData` 用哨兵串（空串会被当成占位项）。
QString facet_display(const QString &value, QString (*label)(const QString &))
{
    if (value.isEmpty()) {
        return QStringLiteral("（无）");
    }
    if (label != nullptr) {
        const QString text = label(value);
        if (!text.isEmpty()) {
            // 中文标签 + 原始 key：过滤条件里存的是 key，用户看到的是人话，
            // 但两边能对上号（排查时要按 key 去日志里搜）。
            return QStringLiteral("%1 · %2").arg(text, value);
        }
    }
    return value;
}

QString facet_data(const QString &value)
{
    return value.isEmpty() ? QStringLiteral("\\0") : value;
}

void LogFilterPanel::set_candidates(const dva::log::reader::Facets &facets,
                                    const LogEventCatalog &catalog)
{
    facets_ = facets;
    catalog_error_ = catalog.error();

    // `display` 让分类把冻结的英文 key 也写成中文（§6 的标签表）：
    // 下拉里显示"读写（12）"，写进过滤条件的仍是 `io`。
    const auto fill = [](ElaMultiSelectComboBox *combo, const QString &caption,
                         const dva::log::reader::FacetDim &dim, const QStringList &keep,
                         QString (*display)(const QString &)) {
        const QSignalBlocker blocker(combo);
        // 重建列表后下标会漂，所以先按**值**记下当前选中项，重建完再按值还原。
        QStringList selected_values;
        for (int i : combo->getCurrentSelectionIndex()) {
            if (i > 0) {
                selected_values << combo->itemData(i).toString();
            }
        }
        combo->clear();
        combo->addItem(QStringLiteral("全部%1").arg(caption), QString());
        QStringList seen;
        for (const dva::log::reader::Facet &f : dim.values) {
            const QString value = QString::fromStdString(f.value);
            combo->addItem(
                    QStringLiteral("%1（%2）").arg(facet_display(value, display)).arg(f.count),
                    facet_data(value));
            seen << facet_data(value);
        }
        // 已选但这次没出现：补进来并注明，不让它凭空消失（否则用户没法取消）。
        //
        // 这一步**不能只看 `dim.values` 是否为空就跳过**：`set_candidates` 也可能
        // 拿到一份别的维度有值、这一维没值的候选（例如按 text 过滤后没有会话）。
        // `keep` 就是"用户已提交的值"，任何时候都要能选回来。
        for (const QString &value : keep) {
            if (seen.contains(facet_data(value))) {
                continue;
            }
            combo->addItem(QStringLiteral("%1（当前无命中）").arg(facet_display(value, display)),
                           facet_data(value));
            seen << facet_data(value);
        }
        if (combo->count() == 1) {
            // 一项都没扫到：明说"未发现"，而不是给一个空列表让人以为控件坏了。
            combo->addItem(QStringLiteral("未发现（没有匹配的记录）"), QStringLiteral("\\0"));
        }
        QList<int> restore{ 0 };
        for (const QString &value : selected_values) {
            for (int i = 1; i < combo->count(); ++i) {
                if (combo->itemData(i).toString() == value) {
                    restore.append(i);
                    break;
                }
            }
        }
        combo->setCurrentSelection(restore);
    };

    fill(session_, QStringLiteral("会话"), facets.sessions, applied_.sessions, nullptr);
    fill(category_, QStringLiteral("分类"), facets.categories, applied_.categories,
         [](const QString &cat) { return category_label(cat); });
    fill(task_, QStringLiteral("任务"), facets.tasks, applied_.tasks, nullptr);
    fill(module_, QStringLiteral("模块"), facets.modules, applied_.modules, nullptr);
    fill(span_, QStringLiteral("Span"), facets.span_ids, applied_.span_ids, nullptr);

    // 事件：已登记目录 ∪ 扫描到的（未登记的标 ⚠）。按分类级联（§6）。
    catalog_entries_ = catalog.entries();
    event_category_.clear();
    for (const LogEventEntry &e : catalog_entries_) {
        event_category_.insert(e.event, e.category);
    }
    known_events_.clear();
    for (const dva::log::reader::Facet &f : facets.events.values) {
        known_events_ << QString::fromStdString(f.value);
    }
    reload_event_items();
}

void LogFilterPanel::set_candidates_unavailable(const QString &reason)
{
    const auto mark = [&reason](ElaMultiSelectComboBox *combo, const QString &caption) {
        const QSignalBlocker blocker(combo);
        combo->clear();
        combo->addItem(QStringLiteral("全部%1").arg(caption), QString());
        combo->addItem(QStringLiteral("未发现：%1").arg(reason), QStringLiteral("\\0"));
        combo->setCurrentSelection(QList<int>{ 0 });
    };
    mark(session_, QStringLiteral("会话"));
    mark(category_, QStringLiteral("分类"));
    mark(event_, QStringLiteral("事件"));
    mark(task_, QStringLiteral("任务"));
    mark(module_, QStringLiteral("模块"));
    mark(span_, QStringLiteral("Span"));
}

void LogFilterPanel::reload_event_items()
{
    // 级联（§6）：选了分类就只列该分类的事件；没选分类就全列。
    // 已选事件无论当前分类是什么都必须留在列表里（同 set_candidates 的纪律）。
    const QStringList categories = [this]() {
        QStringList out;
        for (int i : category_->getCurrentSelectionIndex()) {
            if (i > 0) {
                out << category_->itemData(i).toString();
            }
        }
        return out;
    }();

    // 先排目录事件（已登记的稳定标识），再补扫描到但未登记的（标 ⚠）。
    QStringList catalog_values;
    for (const LogEventEntry &e : catalog_entries_) {
        if (categories.isEmpty() || categories.contains(e.category)) {
            catalog_values << e.event;
        }
    }
    catalog_values.removeDuplicates();
    catalog_values.sort();

    QStringList unregistered;
    for (const QString &known : known_events_) {
        if (!known.isEmpty() && !event_category_.contains(known)) {
            unregistered << known;
        }
    }
    unregistered.removeDuplicates();
    unregistered.sort();

    QStringList values;
    for (const QString &e : catalog_values) {
        values << e;
    }
    for (const QString &e : unregistered) {
        values << QStringLiteral("%1  ⚠未登记").arg(e);
    }
    for (const QString &selected : applied_.events) {
        if (values.contains(selected)) {
            continue;
        }
        // 已选但当前分类下没有：补进来并注明，保证能取消。
        values << QStringLiteral("%1（当前无命中）").arg(selected);
    }

    const QSignalBlocker blocker(event_);
    QStringList selected_values;
    for (int i : event_->getCurrentSelectionIndex()) {
        if (i > 0) {
            selected_values << event_->itemData(i).toString();
        }
    }
    event_->clear();
    event_->addItem(QStringLiteral("全部事件"), QString());
    if (!catalog_error_.isEmpty()) {
        // 目录读不到时把原因摆在列表里：用户看到的是"为什么旁边那些事件不见了"。
        event_->addItem(QStringLiteral("事件目录不可用：%1").arg(catalog_error_),
                        QStringLiteral("\\0"));
    }
    for (const QString &value : values) {
        // 显示文本可能带「⚠未登记」「（当前无命中）」之类的装饰，itemData 只存
        // 真正的 event 名——回填草稿时按它取，不会把装饰也带进过滤条件。
        QString raw = value.section(QStringLiteral("  ⚠未登记"), 0, 0);
        raw = raw.section(QStringLiteral("（当前无命中）"), 0, 0);
        event_->addItem(value, raw);
    }
    if (event_->count() == 1) {
        event_->addItem(QStringLiteral("未发现（没有匹配的记录）"), QStringLiteral("\\0"));
    }
    QList<int> restore{ 0 };
    for (const QString &value : selected_values) {
        for (int i = 1; i < event_->count(); ++i) {
            if (event_->itemData(i).toString() == value) {
                restore.append(i);
                break;
            }
        }
    }
    event_->setCurrentSelection(restore);
}

void LogFilterPanel::on_event_selection_changed()
{
    read_widgets_into_draft();
    update_dirty_hint();
}

void LogFilterPanel::set_catalog_error(const QString &text)
{
    catalog_error_ = text;
    event_->setToolTip(text.isEmpty() ? QStringLiteral("事件（可多选）") : text);
}

void LogFilterPanel::set_summary(const QString &text)
{
    summary_->setStyleSheet(QStringLiteral("font-size: 12px; color: %1;")
                                    .arg(theme_color_name(ElaThemeType::BasicDetailsText)));
    summary_->setText(text);
}

void LogFilterPanel::set_summary_error(const QString &text)
{
    const bool dark = eTheme->getThemeMode() == ElaThemeType::Dark;
    summary_->setStyleSheet(QStringLiteral("font-size: 12px; color: %1;")
                                    .arg(status_colors(StatusKind::kDanger, dark).fg.name()));
    summary_->setText(text);
}

void LogFilterPanel::set_busy(bool busy)
{
    busy_ = busy;
    // 「查询」的启用状态还要看时间是否合法（`update_time_hint` 负责那一半）。
    update_time_hint();
    reset_btn_->setEnabled(!busy);
}

void LogFilterPanel::set_follow(bool enabled)
{
    if (follow_enabled_ == enabled) {
        return;
    }
    follow_enabled_ = enabled;
    if (enabled) {
        // 勾选即对齐到此刻：结束时间立刻等于当前时间，而不是从上一档的旧值开始跳。
        tick_follow(QDateTime::currentDateTime());
        if (tick_timer_ != nullptr) {
            tick_timer_->start();
        }
        return;
    }
    if (tick_timer_ != nullptr) {
        tick_timer_->stop();
    }
    // 取消勾选：**冻结**当前显示的起止值作为草稿值（§4.3 第 4 条），
    // 下拉仍停在原预设——用户想再要"跟着走"就再勾一次。
    read_widgets_into_draft();
    update_dirty_hint();
}

void LogFilterPanel::tick_follow(const QDateTime &now)
{
    if (!follow_enabled_) {
        return;
    }
    // 「昨天」「全部时间」的边界是绝对的，跟着走会让"昨天"永远停在昨天。
    if (draft_.preset == TimePreset::kAll || draft_.preset == TimePreset::kYesterday) {
        return;
    }
    if (draft_.preset == TimePreset::kCustom) {
        // 2026-11-09 现场：用户手选的「起始」是绝对下界，**保持不动**；只让
        // 「结束」跟 now 走。否则新日志的时间戳永远落在固定的结束之后，跟随
        // 一条也加不进来。起始在未来时不动，免得把区间推成「起始晚于结束」。
        const QDateTime to = local_second(now);
        if (draft_.time_from.isValid() && to < draft_.time_from) {
            return;
        }
        draft_.time_to = to;
        // 已应用条件同步推进：2 秒的增量读用它做时间过滤，窗口不跟着走的话
        // 新日志仍然落在结束之后。起始各自保留，不替用户改。
        applied_.time_to = to;
    } else {
        apply_preset(draft_, draft_.preset, now);
        apply_preset(applied_, applied_.preset, now);
    }
    write_time_to_widgets();
    // 走 `update_dirty_hint` 而不是直接 `update_chips`：漂移下 draft 与 applied
    // 同步变化，不算"条件已修改"，提示行不该每秒闪一次；它内部还会刷新
    // 「起始晚于结束」提示与 chips。
    update_dirty_hint();
}

} // namespace shell
} // namespace ui
} // namespace dva
