// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 「日志记录」页的查询条件区（LOG-VIEWER-REDESIGN.md §3 / §4 / §8.1）。
//
// 核心是**草稿 / 已应用**两套条件分离（§4.1）：
//   * 控件改动只写草稿，不触发任何读取；
//   * 点「查询」/ 回车 才把草稿提升为已应用，页面据此做全量扫描；
//   * 草稿与已应用不一致时，查询按钮文案变 `查询 •`，并提示"点查询生效"。
//
// 这一层**不碰后台**：它只把 `FilterDraft` 交出去，读日志是 `LogViewerPage` 的事。
// S2 阶段控件形态仍是输入框（S3 换下拉），但 `objectName` 从这一版起就是契约，
// 用例按 `objectName` 绑定而不是按创建顺序猜（§8.2）。

#pragma once

#include "dva/platform/LogReader.h"

// `catalog_entries_` 是 QList<LogEventEntry> 值成员：Qt 5.15 的 moc 翻译单元会
// 实例化 QList<T>::~QList()，GCC 9.3 在这一步要求 T 是完整类型（MSVC 会放行）。
// 只留 `struct LogEventEntry;` 会让麒麟构建在 moc_LogFilterPanel.cpp 上报
// "invalid application of sizeof to incomplete type"，所以这里必须包含定义头。
#include "LogEventCatalog.h"

#include <QDateTime>
#include <QHash>
#include <QString>
#include <QStringList>
#include <QVector>
#include <QWidget>

class ElaMultiSelectComboBox;
class QCheckBox;
class QComboBox;
class QGridLayout;
class QHBoxLayout;
class QLabel;
class QLineEdit;
class QPushButton;
class QTimer;
class QVBoxLayout;

namespace dva {
namespace ui {
namespace shell {

class DvaDateTimeField;
// LogEventCatalog / LogEventEntry 由上面的 LogEventCatalog.h 提供完整定义。

/// 时间范围预设（§4.3）。相对预设（最近 N）在**查询时点**才换算成绝对区间，
/// 所以草稿里存的是预设本身，不是当时算出来的那个区间。
enum class TimePreset {
    kLast15Min,
    kLastHour,
    kLast8h,
    kLast24h,
    kToday,
    kYesterday,
    kAll,
    kCustom,
};

/// 查询条件的纯值表示。不依赖任何控件，用例可以直接构造。
struct FilterDraft
{
    QVector<dva::log::reader::Level> levels; ///< 空 = 全部
    QVector<dva::log::reader::Channel> channels; ///< 空 = 全部
    QStringList categories;
    QStringList events;
    QStringList tasks;
    QStringList modules;
    QStringList sessions;
    QStringList span_ids;
    QString text;
    TimePreset preset = TimePreset::kLastHour;
    QDateTime time_from; ///< 本地时间；无效 = 不限（preset==kCustom 时才看）
    QDateTime time_to; ///< 本地时间；无效 = 不限

    bool operator==(const FilterDraft &o) const;
    bool operator!=(const FilterDraft &o) const { return !(*this == o); }
    /// 是否带任何收窄条件（时间预设不算：它总是有值）。
    bool has_narrowing() const;
};

/// 相对预设 → 绝对区间。`now` 由调用方给，用例才能断言（§8.1）。
/// 返回值为**本地时间**；`kAll` 返回一对无效 QDateTime。
void resolve_preset(TimePreset preset, const QDateTime &now, QDateTime *from, QDateTime *to);

/// 把预设写进草稿（§4.3 表）：`kAll` 得到两个无效值，其余按 `now` 重算。
/// **切换预设 / 跟随 tick / 重置 都走这一个入口**，三处不会各算一套。
void apply_preset(FilterDraft &draft, TimePreset preset, const QDateTime &now);

/// 反查：给定一对起止值，判断它对应哪一档预设（对不上就是 `kCustom`）。
/// 用户手改字段后用它将下拉对齐到字段（§4.3 第 5 条）。
TimePreset match_preset(const QDateTime &from, const QDateTime &to, const QDateTime &now);

enum class LocalReason {
    kOk,
    kNoRange, ///< 起始 > 结束
};

/// `FilterDraft` → `LogViewerWorker::Request` 的字段值（UTC ISO-8601）。
/// 单独成函数是为了能在不起窗口的情况下测时区换算（判据 A8）。
struct TimeRangeUtc
{
    QString from;
    QString to;
    LocalReason reason = LocalReason::kOk;
};
TimeRangeUtc draft_time_range_utc(const FilterDraft &draft, const QDateTime &now);

/// 本地时间 → UTC ISO-8601（`yyyy-MM-ddTHH:mm:ss.zzzZ`）。无效时间返回空串。
QString local_to_utc_iso(const QDateTime &local);

class LogFilterPanel final : public QWidget
{
    Q_OBJECT
public:
    explicit LogFilterPanel(QWidget *parent = nullptr);

    /// 草稿被修改（不触发查询）。
    FilterDraft draft() const { return draft_; }
    /// 当前生效的条件。
    FilterDraft applied() const { return applied_; }
    /// 把草稿提升为已应用。返回 false 表示条件非法（已给出提示、不该发请求）。
    bool commit(bool *changed);
    /// 查询按钮（用例要判它是否禁用）。
    QPushButton *query_button() const { return query_btn_; }

    /// 装载下拉候选（§6）。`facets` 来自 `scan_facets`，`catalog` 是 `ops/log-events.json`。
    ///
    /// 纪律：**不去重选中的值**。已选但这次没出现的值要保留在列表里（标成"当前无命中"），
    /// 否则用户改了个条件、自己刚选的过滤项就凭空消失，还没法取消。
    void set_candidates(const dva::log::reader::Facets &facets, const LogEventCatalog &catalog);
    /// 未发现任何日志文件时的候选状态：每个维度一项"未发现"。
    void set_candidates_unavailable(const QString &reason);
    /// 事件目录读取失败时的提示（显示在事件下拉的 tooltip 与列表首项）。
    void set_catalog_error(const QString &text);

    /// 结果区摘要文字（扫描 N 行…）。只显示，不参与判断。
    QLabel *summary_label() const { return summary_; }
    void set_summary(const QString &text);
    void set_summary_error(const QString &text);
    void set_busy(bool busy);

    /// 已应用条件的自然语言列表（chips）。
    QStringList applied_chips() const;

    /// 实时跟随的一次时间推进（§4.3 第 4 条）：把"最近 N / 今天"的起止推到 `now`。
    /// **不触发查询**——查询仍由页面每 2 秒做一次增量。`now` 由调用方给，用例才
    /// 能不走时钟就断言（同 `resolve_preset` 的纪律）。
    void tick_follow(const QDateTime &now);
    /// 实时跟随开关（页面侧 2 秒增量读与它是两个定时器，互不驱动）。
    void set_follow(bool enabled);
    bool follow_enabled() const { return follow_enabled_; }

Q_SIGNALS:
    /// 用户要求执行查询（点「查询」/ 回车 / 撤销某个 chip）。
    void queryRequested();
    /// 实时跟随开关变化。
    void followToggled(bool enabled);

private:
    void build_ui();
    QWidget *build_basic_row();
    QWidget *build_advanced_row();
    QWidget *build_action_row();
    void read_widgets_into_draft();
    void apply_draft_to_widgets();
    void update_dirty_hint();
    void update_chips();
    /// 只把草稿里的起止写到两个 `DvaDateTimeField`（预设变化后调用）。
    void write_time_to_widgets();
    /// 字段值变了 → 预设下拉跟着走（§4.3 第 5 条）。
    void sync_preset_from_fields();
    /// 「起始晚于结束」红字提示 + 禁用「查询」（§4.3 第 7 条）。
    void update_time_hint();
    void request_query();
    void on_event_selection_changed();
    void reload_event_items();
    /// 把 `set_candidates` 拿到的候选重新铺到六个下拉上（保留当前选中）。
    /// 抽出来是因为**写草稿**（`apply_draft_to_widgets`）和**换候选**都要做同一件事。
    void refresh_all_combos();

    FilterDraft draft_;
    FilterDraft applied_;

    QComboBox *level_ = nullptr;
    QComboBox *channel_ = nullptr;
    QComboBox *preset_ = nullptr;
    QLineEdit *text_ = nullptr;
    ElaMultiSelectComboBox *session_ = nullptr;
    ElaMultiSelectComboBox *category_ = nullptr;
    ElaMultiSelectComboBox *event_ = nullptr;
    ElaMultiSelectComboBox *task_ = nullptr;
    ElaMultiSelectComboBox *module_ = nullptr;
    ElaMultiSelectComboBox *span_ = nullptr;

    /// 上一次拿到的候选（`set_candidates`）。事件下拉要按分类重建，得留一份。
    dva::log::reader::Facets facets_;
    QStringList known_events_; ///< facets 里扫到的事件（可能是未登记的）
    QString catalog_error_;
    QList<LogEventEntry> catalog_entries_; ///< 目录里的全部事件（供级联筛选）
    /// event → category。只收**目录里登记过**的事件：未登记的没有分类可比，
    /// 它们统一以「⚠未登记」出现在列表末尾，不参与级联。
    QHash<QString, QString> event_category_;
    DvaDateTimeField *time_from_ = nullptr;
    DvaDateTimeField *time_to_ = nullptr;
    QPushButton *query_btn_ = nullptr;
    QPushButton *reset_btn_ = nullptr;
    QCheckBox *follow_check_ = nullptr;
    QLabel *dirty_hint_ = nullptr;
    QLabel *chips_ = nullptr;
    QLabel *summary_ = nullptr;
    QLabel *time_hint_ = nullptr;

    bool busy_ = false;
    bool follow_enabled_ = false;
    QTimer *tick_timer_ = nullptr; ///< 1 秒，只推进时间字段（不读日志）
    QString applied_chips_text_;
};

} // namespace shell
} // namespace ui
} // namespace dva
