// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 三个页面的实现（S1 最小版）。**没有一行假数据**：
// 每个数字要么来自 `ShellContext` 的查询，要么是 `—`（§6.1 的空态要求：
// "监控未启动 → 统计卡显示 `—`（不是 0）"）。

#include "Pages.h"

#include "AnalysisCompareDialog.h"
#include "Strings.h"

#include "dva/ui/ChannelCurvesView.h"
#include "dva/ui/PlotThemeTokens.h"
#include "dva/platform/Log.h"

#include "ElaTableView.h"

#include <QApplication>
#include <QDateTime>
#include <QHeaderView>
#include <QItemSelectionModel>
#include <QStandardItemModel>
#include <QStringList>
#include <QTimer>

#include "ElaPushButton.h"
#include "ElaText.h"
#include "ElaTheme.h"

#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <ElaComboBox.h>
#include <QLineEdit>
#include <QVBoxLayout>

namespace dva {
namespace ui {
namespace shell {
namespace {

QColor theme_color(ElaThemeType::ThemeColor c)
{
    return eTheme->getThemeColor(eTheme->getThemeMode(), c);
}

/// 空态/说明文案的统一样式（次要色、13px）。
QLabel *hint_label(const QString &text, QWidget *parent)
{
    auto *label = new QLabel(text, parent);
    label->setWordWrap(true);
    label->setStyleSheet(QStringLiteral("font-size: 13px; color: %1;")
                                 .arg(theme_color(ElaThemeType::BasicDetailsText).name()));
    return label;
}

} // namespace

// ---------------------------------------------------------------- 源数据页

namespace {

QString parse_state_text(application::FileParseState st)
{
    using application::FileParseState;
    switch (st) {
    case FileParseState::kPending:
        return QStringLiteral("待解析");
    case FileParseState::kParsed:
        return QStringLiteral("已解析");
    case FileParseState::kFailed:
        return QStringLiteral("解析失败");
    case FileParseState::kSkipped:
        return QStringLiteral("已跳过");
    case FileParseState::kUnknown:
        break;
    }
    return QStringLiteral("未知");
}

QString archive_state_text(application::FileArchiveState st)
{
    using application::FileArchiveState;
    switch (st) {
    case FileArchiveState::kNotArchived:
        return QStringLiteral("未归档");
    case FileArchiveState::kArchived:
        return QStringLiteral("已归档");
    case FileArchiveState::kArchiveFailed:
        return QStringLiteral("归档失败");
    case FileArchiveState::kUnknown:
        break;
    }
    return QStringLiteral("未知");
}

QString human_bytes(std::uint64_t bytes)
{
    const double mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
    if (mb >= 1.0) {
        return QStringLiteral("%1 MB").arg(mb, 0, 'f', 1);
    }
    return QStringLiteral("%1 KB").arg(static_cast<double>(bytes) / 1024.0, 0, 'f', 0);
}

} // namespace

SourceDataPage::SourceDataPage(ShellContext &ctx, QWidget *parent) : DvaPageBase(ctx, parent)
{
    setHeader(str::kSourceEyebrow, str::kSourceTitle, str::kSourceSubtitle);

    auto *refresh_btn = new ElaPushButton(QString::fromUtf8(str::kRefresh), this);
    actionsLayout()->addWidget(refresh_btn);
    connect(refresh_btn, &ElaPushButton::clicked, this, [this]() {
        if (ctx_.pipeline() != nullptr) {
            ctx_.pipeline()->scan_once();
        }
        refresh();
    });

    // ---- 试验项目下拉（设计 D-1/D-2：项目先于 Start）----
    //
    // itemData 存**旧索引**（select_test_item 的入参），显示名来自注入的条目；
    // tooltip 是稳定 ID。**只有监控进行中**才禁用（快照已冻结）；暂停态可换项目，
    // 换项目由 `PipelineHost::select_test_item()` 结束旧会话（见该函数注释）。
    test_item_combo_ = new ElaComboBox(this);
    test_item_combo_->setMinimumContentsLength(18);
    test_item_combo_->addItem(QStringLiteral("请选择试验项目"), -1);
    for (const ShellContext::TestItemEntry &e : ctx_.test_items()) {
        test_item_combo_->addItem(e.name, e.index);
        test_item_combo_->setItemData(test_item_combo_->count() - 1, e.id, Qt::ToolTipRole);
    }
    actionsLayout()->addWidget(new QLabel(QStringLiteral("试验项目"), this));
    actionsLayout()->addWidget(test_item_combo_);
    connect(test_item_combo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int) {
                apply_selected_test_item();
                // 立即刷一遍：启动按钮的可用性跟着"是否已选项目"走（D-1），
                // 不等 500ms 轮询——否则用户选完项目按钮还是灰的，像没生效。
                refresh();
            });

    toggle_btn_ = new ElaPushButton(QStringLiteral("▶ 启动监控"), this);
    actionsLayout()->addWidget(toggle_btn_);
    connect(toggle_btn_, &ElaPushButton::clicked, this, [this]() { on_toggle_monitor(); });

    // 未装配的原因就贴在控件旁边。**默认隐藏**：装配成功时它不该占位置。
    assembly_tag_ = new DvaTag(QString(), StatusKind::kWarning, this);
    assembly_tag_->setVisible(false);
    actionsLayout()->addWidget(assembly_tag_);

    // 4 张统计卡（原型 4 列 16px 间距）。阴影只给统计卡（偏离 D-10）。
    auto *stats = new QGridLayout();
    stats->setContentsMargins(0, 0, 0, 0);
    stats->setHorizontalSpacing(16);
    stats->setVerticalSpacing(16);
    stat_discovered_ = new DvaStatCard(QString::fromUtf8(str::kStatDiscovered), this);
    stat_parsed_ = new DvaStatCard(QString::fromUtf8(str::kStatParsed), this);
    stat_queued_ = new DvaStatCard(QString::fromUtf8(str::kStatQueued), this);
    stat_attention_ = new DvaStatCard(QString::fromUtf8(str::kStatAttention), this);
    // 对象名固定：用例按名字取卡片断言"数字从哪里来"（改名等于改契约）。
    stat_discovered_->setObjectName(QStringLiteral("stat_discovered"));
    stat_parsed_->setObjectName(QStringLiteral("stat_parsed"));
    stat_queued_->setObjectName(QStringLiteral("stat_queued"));
    stat_attention_->setObjectName(QStringLiteral("stat_attention"));
    int col = 0;
    for (DvaStatCard *card : { stat_discovered_, stat_parsed_, stat_queued_, stat_attention_ }) {
        card->setShadowEnabled(true);
        stats->addWidget(card, 0, col++);
    }
    contentLayout()->addLayout(stats);

    // 流水线健康：4 行**可判**的事实（监控/队列/解析/最近错误），不编造运行指标。
    // T-UI-021 起隐藏（用户需求 2026-11-03），空出的位置给"通道曲线"卡。
    // 保留构建与 refresh() 里的写入：恢复它 = 删掉下面 setVisible(false) 一行；
    // 500ms 写 5 个隐藏 tag 的成本可以忽略。偏离原型基线登记：P9 §4.9。
    auto *health = new DvaCard(QString::fromUtf8(str::kCardPipelineHealth), this);
    health_card_ = health;
    auto *rows = new QGridLayout();
    rows->setContentsMargins(0, 0, 0, 0);
    rows->setHorizontalSpacing(8);
    rows->setVerticalSpacing(6);
    int row = 0;
    auto add_row = [&](const QString &name, DvaTag *&tag) {
        rows->addWidget(hint_label(name, health), row, 0);
        tag = new DvaTag(QString(), StatusKind::kNeutral, health);
        rows->addWidget(tag, row, 1, Qt::AlignLeft);
        rows->setColumnStretch(2, 1);
        ++row;
    };
    add_row(QStringLiteral("算子目录"), catalog_tag_);
    add_row(QStringLiteral("分析引擎"), engine_tag_);
    add_row(QStringLiteral("监控会话"), pipeline_tag_);
    add_row(QStringLiteral("待处理队列"), queue_tag_);
    // S2：解析之后到底有没有在算。这一行是"采集流水线"与"在线分析"之间
    // 唯一可见的接缝——没有它，用户看到"已解析 N 个"却不知道有没有算。
    add_row(QStringLiteral("在线分析"), analysis_tag_);
    health->bodyLayout()->addLayout(rows);
    contentLayout()->addWidget(health);
    health->setVisible(false);

    // 通道曲线（T-UI-021）：最新解析完成文件的全部通道，每通道一张子图，
    // 随解析完成自动刷新——旧 WinForms 手动加减通道的交互不保留（需求原话）。
    // 数据是解析完成**当场捕获**的降采样快照（IPipeline::channel_curves），
    // 所以这里没有加载态：generation == 0 就是空态文案，不是转圈。
    curves_card_ = new DvaCard(QString::fromUtf8(str::kCardChannelCurves), this);
    curves_tag_ =
            new DvaTag(QString::fromUtf8(str::kNotAvailable), StatusKind::kNeutral, curves_card_);
    curves_card_->headerLayout()->addWidget(curves_tag_);
    curves_view_ = new dva::ui::ChannelCurvesView(curves_card_);
    curves_view_->set_theme(shell_plot_theme());
    curves_card_->bodyLayout()->addWidget(curves_view_);
    contentLayout()->addWidget(curves_card_);
    // 主题切换 → 曲线跟着换（P9 §5.5 的同一通路：页面填 ThemeTokens 再传 PlotTheme）。
    connect(eTheme, &ElaTheme::themeModeChanged, this,
            [this](ElaThemeType::ThemeMode) { curves_view_->set_theme(shell_plot_theme()); });

    // 最近文件：**真表**。数据来自 `IPipeline::recent_files()`：有结果库时是
    // "今日 00:00 起"的持久域明细（跨重启可见），否则退回本次运行的会话行。
    // 表头的范围标签由每次刷新按 `page.scope` 更新——**不能**在构造时写死，
    // 那会在"库没配"的机器上把"本次运行"说成"今日"。
    auto *files = new DvaCard(QString::fromUtf8(str::kCardRecentFiles), this);
    files_scope_tag_ = new DvaTag(QStringLiteral("仅本次运行"), StatusKind::kNeutral, files);
    files->headerLayout()->addWidget(files_scope_tag_);
    model_ = new QStandardItemModel(0, 7, files);
    model_->setHorizontalHeaderLabels({ QStringLiteral("文件"), QStringLiteral("项目"),
                                        QStringLiteral("解析"), QStringLiteral("归档"),
                                        QStringLiteral("大小"), QStringLiteral("发现时间"),
                                        QStringLiteral("在线分析") });
    auto *table = new ElaTableView(files);
    files_table_ = table;
    table->setModel(model_);
    table->setAlternatingRowColors(true);
    table->verticalHeader()->setVisible(false);
    // 行高按"单元格里放一个 28px 标准按钮"定：默认行高会把按钮压成一条。
    table->verticalHeader()->setDefaultSectionSize(38);
    table->setWordWrap(false); // 长文件名靠省略号 + tooltip，不靠换行撑高行
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setMinimumHeight(220);

    // 列宽（用户反馈 2026-11-09：文件/项目两列太窄、文字被截断）：
    //   * 文件、项目是**唯一会长的列**，给 Stretch 平分剩余宽度；
    //   * 解析/归档/大小/发现时间 是定长事实，给固定宽度，不跟着窗口抖动；
    //   * 在线分析放按钮，固定宽度（按钮固定尺寸 + 居中，见 refresh_table）。
    // Qt 5.10 起默认最小列宽是 15（R-061），不归零时小列宽设置不生效。
    auto *header = table->horizontalHeader();
    header->setMinimumSectionSize(0);
    header->setSectionResizeMode(QHeaderView::Interactive);
    header->setStretchLastSection(false); // 最后一列是按钮列，不能被拉伸
    header->setSectionResizeMode(0, QHeaderView::Stretch);
    header->setSectionResizeMode(1, QHeaderView::Stretch);
    table->setColumnWidth(2, 84); // 解析
    table->setColumnWidth(3, 84); // 归档
    table->setColumnWidth(4, 96); // 大小
    table->setColumnWidth(5, 148); // 发现时间
    table->setColumnWidth(6, 100); // 在线分析
    header->setSectionResizeMode(2, QHeaderView::Fixed);
    header->setSectionResizeMode(3, QHeaderView::Fixed);
    header->setSectionResizeMode(4, QHeaderView::Fixed);
    header->setSectionResizeMode(5, QHeaderView::Fixed);
    header->setSectionResizeMode(6, QHeaderView::Fixed);

    files->bodyLayout()->addWidget(table);
    contentLayout()->addWidget(files);

    // 500 ms 轮询（P9 §7.4 的节流）：不把 application 线程的事件搬进 GUI 线程，
    // 也就没有"页面先销毁、事件后到"的生命周期问题。
    auto *timer = new QTimer(this);
    timer->setInterval(500);
    connect(timer, &QTimer::timeout, this, [this]() { refresh(); });
    timer->start();

    refresh();
}

void SourceDataPage::apply_selected_test_item()
{
    IPipeline *p = ctx_.pipeline();
    if (p == nullptr) {
        return;
    }
    const int index = test_item_combo_->currentData().toInt();
    if (index < 0) {
        return; // "请选择…"占位项
    }
    QString err;
    if (!p->select_test_item(index, &err)) {
        // 拒绝（Running/暂停锁定/项目不可用）：下拉弹回当前生效值，用户能看见
        // "切换没生效"，而不是以为已经切过去了。
        ctx_.set_status_text(QStringLiteral("试验项目切换失败：%1").arg(err));
        const int active = p->active_test_item_index();
        const int at = test_item_combo_->findData(active);
        if (at >= 0) {
            test_item_combo_->blockSignals(true);
            test_item_combo_->setCurrentIndex(at);
            test_item_combo_->blockSignals(false);
        }
        return;
    }
    for (const ShellContext::TestItemEntry &e : ctx_.test_items()) {
        if (e.index == index) {
            ctx_.set_status_text(QStringLiteral("已选择试验项目：%1").arg(e.name));
        }
    }
}

void SourceDataPage::on_toggle_monitor()
{
    IPipeline *p = ctx_.pipeline();
    if (p == nullptr) {
        return;
    }
    // D-1：项目必须先于 Start。未选择 → 拒绝启动并提示，**不默认项目 0**。
    if (!p->status().running && test_item_combo_->currentData().toInt() < 0) {
        ctx_.set_status_text(QStringLiteral("请先选择试验项目，再启动监控"));
        refresh();
        return;
    }
    const PipelineStatus st = p->status();
    QString err;
    if (st.running) {
        p->pause();
    } else if (!p->start(&err)) {
        ctx_.set_status_text(QStringLiteral("监控启动失败：%1").arg(err));
    }
    refresh();
}

int SourceDataPage::curve_plot_count() const
{
    return curves_view_ != nullptr ? curves_view_->plot_count() : 0;
}

bool SourceDataPage::health_card_visible() const
{
    return health_card_ != nullptr && health_card_->isVisible();
}

void SourceDataPage::refresh()
{
    const bool catalog_ok = ctx_.catalog() != nullptr && ctx_.catalog()->loaded();
    catalog_tag_->setText(catalog_ok ? QStringLiteral("已加载")
                                     : QString::fromUtf8(str::kEmptyCatalog));
    catalog_tag_->setStatus(catalog_ok ? StatusKind::kSuccess : StatusKind::kWarning);

    const bool engine_ok = ctx_.service_state() == ServiceState::kReady;
    engine_tag_->setText(engine_ok ? QStringLiteral("可用")
                                   : QString::fromUtf8(str::kEmptyNoEngine));
    engine_tag_->setStatus(engine_ok ? StatusKind::kSuccess : StatusKind::kWarning);

    IPipeline *p = ctx_.pipeline();
    if (p == nullptr) {
        // 服务未装配：**不是"没有文件"**（D-14 第二态）。
        for (DvaStatCard *card :
             { stat_discovered_, stat_parsed_, stat_queued_, stat_attention_ }) {
            card->setValue(QString::fromUtf8(str::kNotAvailable));
        }
        pipeline_tag_->setText(QStringLiteral("未装配"));
        pipeline_tag_->setStatus(StatusKind::kWarning);
        queue_tag_->setText(QString::fromUtf8(str::kNotAvailable));
        queue_tag_->setStatus(StatusKind::kNeutral);
        analysis_tag_->setText(QStringLiteral("未装配"));
        analysis_tag_->setStatus(StatusKind::kWarning);
        toggle_btn_->setEnabled(false);
        test_item_combo_->setEnabled(false);
        // 把"为什么是灰的"说出来：装配需要 `config/dva-settings.json` 里的
        // `data.source_dir`（监视目录）与 `data.local_dir`（归档根）。
        assembly_tag_->setText(
                QStringLiteral("采集未装配：未配置监视目录（config/dva-settings.json）"));
        assembly_tag_->setStatus(StatusKind::kWarning);
        assembly_tag_->setVisible(true);
        last_signature_.clear();
        model_->removeRows(0, model_->rowCount());
        // 通道曲线同样"未装配 ≠ 没有文件"（T-UI-021 状态表）。只刷一次：
        // 空态文案反复 setText 无害，但 rebuild 会清掉堆叠再建一遍。
        if (!curves_not_assembled_shown_) {
            curves_not_assembled_shown_ = true;
            last_curves_generation_ = 0;
            ui::ChannelCurveSnapshot empty;
            curves_view_->set_snapshot(empty, QString::fromUtf8(str::kCurvesNotAssembled));
            curves_tag_->setText(QString::fromUtf8(str::kCurvesNotAssembled));
            curves_tag_->setStatus(StatusKind::kWarning);
        }
        return;
    }

    const PipelineStatus st = p->status();
    assembly_tag_->setVisible(false);

    // ---- 四张统计卡 ----
    //
    // 口径（2026-11-06 事故后重写）：
    //   * "今日发现文件" = **去重后的文件数**，不是 `status().pushed`。
    //     `pushed` 是入队尝试次数：首次观察必被稳定性门拒一次，同一文件 push 两次，
    //     于是"只分析了 1 个"显示成 2。尝试次数仍留在 `PipelineStatus` 里给诊断用；
    //   * 三张"今天/本次"的卡都来自 `daily_stats()`（持久域优先），
    //     **`kUnavailable` 显示 `—`**——"没启动/库没打开"与"今天是 0 个"必须分得开
    //     （P9 §8.2；重启后四张卡全 0 正是事故的第 4 步）；
    //   * "待处理队列"是**实时**事实（队列深度），与"今日"无关，照旧读 `status()`。
    const DailyStatsView daily = p->daily_stats();
    if (daily.scope == DailyStatsView::Scope::kUnavailable) {
        stat_discovered_->setValue(QString::fromUtf8(str::kNotAvailable));
        stat_parsed_->setValue(QString::fromUtf8(str::kNotAvailable));
        stat_attention_->setValue(QString::fromUtf8(str::kNotAvailable));
    } else {
        stat_discovered_->setValue(QString::number(daily.discovered));
        stat_parsed_->setValue(QString::number(daily.parsed));
        stat_attention_->setValue(QString::number(daily.attention));
    }
    // 脚注说明统计范围：用户看到"今日 12"和"本次 12"是要做不同判断的。
    const QString scope_note = daily.scope_note;
    stat_discovered_->setFootnote(scope_note);
    stat_parsed_->setFootnote(scope_note);
    stat_attention_->setFootnote(scope_note);
    stat_queued_->setFootnote(QStringLiteral("实时队列深度"));
    stat_queued_->setValue(QStringLiteral("%1/%2").arg(st.queue_depth).arg(st.queue_capacity));

    // D-1 的 UI 面：**没选项目就不许启动**——按钮置灰（不是点了才报错）。
    // 会话已存在（Running/暂停）时不依赖下拉：那时项目已冻结在下拉里。
    const bool picked = test_item_combo_->currentData().toInt() >= 0;
    toggle_btn_->setEnabled(picked || st.running || st.session_started);
    // 三种文案，不是两种：**从没启动过**（"启动监控"）与**暂停了**（"恢复监控"）
    // 都不是 running，但对用户是两件事。原先一律写"恢复监控"，于是首启就显示
    // "恢复"——用户会以为程序刚才在跑、被谁暂停了。
    toggle_btn_->setText(st.running ? QStringLiteral("Ⅱ 暂停监控")
                                    : (st.session_started ? QStringLiteral("▶ 恢复监控")
                                                          : QStringLiteral("▶ 启动监控")));

    // 下拉的可用性只看"**正在**监控"：暂停之后必须能换项目（用户 2026-11-04 的
    // 交互要求），否则暂停态下项目被永久锁死——`session_started` 在暂停后仍为真，
    // 早先拿它一起当锁，于是暂停后下拉再也点不动。
    // 换项目 = 结束当前（暂停的）会话，下次启动按新项目开新会话（D-1/D-2）。
    test_item_combo_->setEnabled(!st.running);
    if (st.running) {
        const int active = p->active_test_item_index();
        const int at = test_item_combo_->findData(active);
        if (at >= 0 && test_item_combo_->currentIndex() != at) {
            test_item_combo_->blockSignals(true);
            test_item_combo_->setCurrentIndex(at);
            test_item_combo_->blockSignals(false);
        }
        test_item_combo_->setToolTip(
                QStringLiteral("监控进行中：本项目快照已冻结，切换请先暂停监控"));
    } else if (st.session_started) {
        test_item_combo_->setToolTip(
                QStringLiteral("会话已暂停：切换项目会结束当前会话，下次启动用新项目"));
    } else {
        test_item_combo_->setToolTip(QString());
    }

    pipeline_tag_->setText(st.running
                                   ? QStringLiteral("%1 · %2").arg(st.session_state, st.directory)
                                   : st.session_state);
    pipeline_tag_->setStatus(st.running ? StatusKind::kSuccess
                                        : (st.session_state == QStringLiteral("启动失败")
                                                   ? StatusKind::kDanger
                                                   : StatusKind::kWarning));
    queue_tag_->setText(QStringLiteral("%1 / %2").arg(st.queue_depth).arg(st.queue_capacity));
    queue_tag_->setStatus(st.queue_depth >= st.queue_capacity ? StatusKind::kWarning
                                                              : StatusKind::kNeutral);

    // 在线分析：装配状态与批次计数分开写。**"未装配"不等于"0 批"**——
    // 前者是缺特征配置（config/TestItems.ini），后者是"还没来文件"。
    if (!st.analysis_ready) {
        analysis_tag_->setText(QStringLiteral("未装配（缺特征配置）"));
        analysis_tag_->setStatus(StatusKind::kWarning);
    } else {
        analysis_tag_->setText(QStringLiteral("批次 %1（失败 %2）· 在库 %3")
                                       .arg(st.batches_started)
                                       .arg(st.batch_failed)
                                       .arg(st.runs_resident));
        analysis_tag_->setStatus(st.batch_failed > 0 ? StatusKind::kDanger : StatusKind::kSuccess);
    }

    // ---- 通道曲线（T-UI-021）：generation 变了才拉快照，没有加载态 ----
    curves_not_assembled_shown_ = false;
    if (st.curves_generation != last_curves_generation_) {
        last_curves_generation_ = st.curves_generation;
        const ui::ChannelCurveSnapshot snap = p->channel_curves();
        const bool has_curves = snap.generation != 0 && !snap.channels.empty();
        curves_view_->set_snapshot(
                snap, has_curves ? QString() : QString::fromUtf8(str::kEmptyChannelCurves));
        if (snap.generation == 0) {
            curves_tag_->setText(QString::fromUtf8(str::kNotAvailable));
            curves_tag_->setStatus(StatusKind::kNeutral);
        } else {
            curves_tag_->setText(
                    QStringLiteral("最新：%1 · %2 通道")
                            .arg(snap.display_name, QString::number(snap.channels.size())));
            curves_tag_->setStatus(StatusKind::kSuccess);
        }
    }

    refresh_table(st);
}

void SourceDataPage::refresh_table(const PipelineStatus &st)
{
    Q_UNUSED(st);
    // **打开详情窗口期间不重填表格**（2026-11-09）。
    //
    // `AnalysisCompareDialog::open_for` 会在阶段边界刷一次事件队列（让忙碌态真的
    // 画出来），而 500 ms 的刷新定时器就在那一次里跑起来。此时 `load_file` 刚写
    // 完一条新的来源事件，"最近文件"的内容签名变了 → 重填 → `setIndexWidget`
    // **删掉正在执行点击回调的那个"详情"按钮**（Qt 的 setIndexWidget 会 delete
    // 旧控件）。那是标准的 use-after-free，只是要等定时器恰好落在那几毫秒里。
    if (opening_compare_) {
        return;
    }
    IPipeline *p = ctx_.pipeline();
    if (p == nullptr) {
        return;
    }
    const application::FileQueryPage page = p->recent_files(200);

    // 范围标签跟着数据走：持久域（今日）与会话（仅本次运行）是**两个不同的问题**，
    // 用户看到"今日"就必须真的能跨重启看到今天的文件。
    const bool persistent = page.scope == application::QueryScope::kPersistent;
    if (files_scope_tag_ != nullptr) {
        files_scope_tag_->setText(persistent ? QStringLiteral("今日 00:00 起")
                                             : QStringLiteral("仅本次运行"));
        files_scope_tag_->setStatus(StatusKind::kNeutral);
    }

    // 内容签名：**变了才重填模型**。每 500 ms 清空重填会丢选中行和滚动位置，
    // 用户正在看第 20 行时表格会跳回顶部。
    std::string signature;
    signature += persistent ? "P;" : "S;";
    for (const application::FileRow &r : page.rows) {
        signature += r.id;
        signature += ':';
        signature += r.test_item_name;
        signature += ':';
        signature += std::to_string(static_cast<int>(r.parse_state));
        signature += ':';
        signature += std::to_string(static_cast<int>(r.archive_state));
        signature += ';';
    }
    signature += page.error.code;
    if (signature == last_signature_) {
        return;
    }
    last_signature_ = signature;

    model_->removeRows(0, model_->rowCount());
    for (const application::FileRow &r : page.rows) {
        QList<QStandardItem *> items;
        // 单元格文字会被列宽截断（长文件名很常见），所以每格都带完整内容的
        // tooltip——"看不全"和"看不到"是两件事，前者必须有地方能看全。
        auto make = [](const QString &text) {
            auto *item = new QStandardItem(text);
            item->setEditable(false);
            item->setTextAlignment(Qt::AlignCenter);
            item->setToolTip(text);
            return item;
        };
        // 项目列：**显示名快照**，不是旧索引数字——索引 0 是合法项目
        // （"主减速器翻修间隔期试验"），拿数字上屏等于让用户背映射表。
        // 空 = 该行登记时没有项目上下文，显示 `—`（不反推）。
        const QString project_text = r.test_item_name.empty()
                ? QStringLiteral("—")
                : QString::fromStdString(r.test_item_name);
        QStandardItem *project_item = make(project_text);
        if (!r.test_item_name.empty()) {
            project_item->setToolTip(QString::number(r.test_item_index));
        }
        items << make(QString::fromStdString(r.display_name)) << project_item
              << make(parse_state_text(r.parse_state)) << make(archive_state_text(r.archive_state))
              << make(human_bytes(r.bytes))
              << make(r.discovered_at_unix_ns > 0
                              ? QDateTime::fromMSecsSinceEpoch(r.discovered_at_unix_ns / 1000000LL)
                                        .toString(QStringLiteral("MM-dd HH:mm:ss"))
                              : QStringLiteral("—"));
        model_->appendRow(items);
        // 第 7 列"在线分析"：仅已解析的文件有可看的东西——未解析行不放假入口（D-11）。
        if (r.parse_state == application::FileParseState::kParsed) {
            // 按钮必须**固定尺寸 + 居中**（用户反馈 2026-11-09：拉伸填满整格的
            // 按钮看不出来是按钮）。`setIndexWidget` 的控件总是铺满单元格，
            // 所以套一层容器 + 居中布局，而不是直接放按钮。
            auto *holder = new QWidget(files_table_);
            auto *row_layout = new QHBoxLayout(holder);
            row_layout->setContentsMargins(4, 2, 4, 2);
            row_layout->setSpacing(0);
            auto *btn = new ElaPushButton(QString::fromUtf8(str::kBtnDetail), holder);
            btn->setFixedSize(72, 28);
            btn->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
            row_layout->addWidget(btn, 0, Qt::AlignCenter);
            const application::FileRow row = r;
            connect(btn, &ElaPushButton::clicked, this, [this, row]() { open_compare(row); });
            files_table_->setIndexWidget(model_->index(model_->rowCount() - 1, 6), holder);
        }
    }

    // 查询失败**不能渲染成空表**（那与"确实没有文件"同形）。
    //
    // 有行时也要说：持久域查不了而会话行还在，表头写着"今日"却只有本次运行的
    // 几行——这种"半对"比全空更容易被当成事实，所以补一条尾注。
    if (!page.error.code.empty()) {
        const bool empty = model_->rowCount() == 0;
        model_->appendRow(
                { new QStandardItem(QStringLiteral("%1：%2")
                                            .arg(empty ? QStringLiteral("文件清单不可用")
                                                       : QStringLiteral("文件清单不完整"),
                                                 QString::fromStdString(page.error.code))),
                  new QStandardItem(QString()), new QStandardItem(QString()),
                  new QStandardItem(QString()), new QStandardItem(QString()),
                  new QStandardItem(QString()), new QStandardItem(QString()) });
    }
}

void SourceDataPage::open_compare(const application::FileRow &row)
{
    if (ctx_.offline_workflow() == nullptr) {
        // 未装配时按钮本来就不该出现（只有 kParsed 行有"详情"）；这条是防御。
        dva::log::write(dva::log::level::warn, "ui", "analysis.window.not_assembled",
                        "详情按钮按下但工作流未装配", nullptr, 0);
        return;
    }
    // 防重复进入：`open_for` 是同步的（解析 + 两路引擎，秒级）。期间用户再点一次
    // "详情"不会被打断——它会在第一次返回后再排一次打开。2026-11-09 现场的两条
    // "待解析"正是这么产生的（`offline_import_batches` 8 与 9 相隔 156 s，同一
    // 文件、同一项目）。**现在详情走只读路径（`view_file`）不再写账本**，连点
    // 也不会污染统计；这条守卫仍然保留——同步解析期间堆两次解析只会让窗口更慢。
    if (opening_compare_) {
        dva::log::write(dva::log::level::info, "ui", "analysis.window.reentry_ignored",
                        "详情按钮在打开过程中被重复点击（已忽略）", nullptr, 0);
        return;
    }
    opening_compare_ = true;
    // 与离线页「特征分析与对比」共用同一扇窗的显示纪律（`show_window`）：
    // 先 show 再装，否则第一帧忙碌遮罩会画在"还没显示"的窗口上。
    AnalysisCompareDialog::show_window(compare_dialog_, this)
            ->open_for(row, ctx_.offline_workflow());
    // 不再用 `setOverrideCursor`：忙碌反馈归窗口自己的遮罩（带阶段文案 + 取消按钮），
    // 全局忙碌光标只会在别处留下一个"没解释的沙漏"。
    //
    // `opening_compare_` 保留一个事件循环周期：`refresh_table` 的 500 ms 定时器若
    // 恰好在本轮排队事件里跑起来，`setIndexWidget` 会 delete 掉正在执行回调的
    // 那个"详情"按钮（Qt 的 setIndexWidget 会删除旧控件）。
    QTimer::singleShot(0, this, [this]() { opening_compare_ = false; });
}

// ---------------------------------------------------------------- 在线分析页

namespace {

/// 批次行的内容签名：**变了才重填模型**。每 500 ms 清空重填会丢选中行与滚动位置，
/// 而"用户正在看第 3 批的失败明细"时表格跳回顶部是最烦人的那种 bug。
std::string batch_signature(const std::vector<BatchRow> &rows)
{
    std::string sig;
    for (const BatchRow &r : rows) {
        sig += std::to_string(r.id);
        sig += ':';
        sig += std::to_string(r.succeeded);
        sig += '/';
        sig += std::to_string(r.failed);
        sig += '/';
        sig += std::to_string(r.rejected);
        sig += '/';
        sig += std::to_string(r.skipped);
        sig += r.live ? 'R' : 'T';
        sig += r.first_error_code.toStdString();
        sig += ';';
    }
    return sig;
}

/// 失败明细：逐项写清"哪个通道的哪一项、为什么"。**不只显示第一个错误码**——
/// 用户拿着 `first_error_code` 没法定位到通道，只能整批重跑（SC-04b）。
QString failure_text(const BatchRow &row)
{
    if (row.failures_total == 0) {
        return QString::fromUtf8(str::kEmptyNoFailure);
    }
    QStringList lines;
    for (const BatchFailureRow &f : row.failures) {
        lines << QStringLiteral("通道 %1 · 特征 %2 · %3：%4")
                         .arg(f.channel)
                         .arg(f.feature)
                         .arg(f.code.isEmpty() ? QStringLiteral("(无错误码)") : f.code)
                         .arg(f.message);
    }
    if (row.failures_total > static_cast<std::uint32_t>(row.failures.size())) {
        lines << QStringLiteral("…另有 %1 项失败（明细最多列 8 条）")
                         .arg(row.failures_total - static_cast<std::uint32_t>(row.failures.size()));
    }
    return lines.join(QStringLiteral("\n"));
}

} // namespace

OnlineAnalysisPage::OnlineAnalysisPage(ShellContext &ctx, QWidget *parent)
    : DvaPageBase(ctx, parent)
{
    setHeader(str::kOnlineEyebrow, str::kOnlineTitle, str::kOnlineSubtitle);

    auto *open = new ElaPushButton(QString::fromUtf8(str::kOpenWorkbench), this);
    actionsLayout()->addWidget(open);
    connect(open, &ElaPushButton::clicked, this, [this]() { emit open_workbench_requested(); });

    auto *stats = new QGridLayout();
    stats->setContentsMargins(0, 0, 0, 0);
    stats->setHorizontalSpacing(16);
    // 两张卡回答两个问题："还有几批在算"与"算成了多少项"。
    // **不显示"运行中任务"**：任务数是一个文件 60 项，那个数字每天变，读不出意义。
    stat_running_ = new DvaStatCard(QString::fromUtf8(str::kStatLiveBatches), this);
    stat_features_ = new DvaStatCard(QString::fromUtf8(str::kStatFeatureDone), this);
    stat_running_->setShadowEnabled(true);
    stat_features_->setShadowEnabled(true);
    stats->addWidget(stat_running_, 0, 0);
    stats->addWidget(stat_features_, 0, 1);
    contentLayout()->addLayout(stats);

    // ---- 批次表 ----
    auto *batches = new DvaCard(QString::fromUtf8(str::kCardBatches), this);
    batch_source_tag_ =
            new DvaTag(QString::fromUtf8(str::kNotAvailable), StatusKind::kNeutral, batches);
    batches->headerLayout()->addWidget(batch_source_tag_);
    model_ = new QStandardItemModel(0, 8, batches);
    model_->setHorizontalHeaderLabels({ QStringLiteral("批次"), QStringLiteral("状态"),
                                        QStringLiteral("计划"), QStringLiteral("成功"),
                                        QStringLiteral("失败"), QStringLiteral("拒绝"),
                                        QStringLiteral("跳过"), QStringLiteral("原因") });
    auto *table = new ElaTableView(batches);
    table_ = table;
    table->setModel(model_);
    table->setAlternatingRowColors(true);
    table->verticalHeader()->setVisible(false);
    table->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    table->horizontalHeader()->setStretchLastSection(true);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setMinimumHeight(200);
    batches->bodyLayout()->addWidget(table);
    contentLayout()->addWidget(batches);

    // 选中行 → 失败明细。默认没有选中，刷新后自动选第一行（最新的批次）。
    connect(table->selectionModel(), &QItemSelectionModel::currentRowChanged, this,
            [this](const QModelIndex &current, const QModelIndex &) {
                show_failure_detail(current.isValid() ? current.row() : -1);
            });

    // ---- 失败明细 ----
    auto *failures = new DvaCard(QString::fromUtf8(str::kCardBatchFailures), this);
    failure_detail_ = hint_label(QString::fromUtf8(str::kEmptyNoTasks), failures);
    failure_detail_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    failures->bodyLayout()->addWidget(failure_detail_);
    contentLayout()->addWidget(failures);

    // 通道趋势：**不画假曲线**（§6.2 空态："不得画假曲线"）。它要 ResultPresenter，
    // 那是下一步；现在写一句"缺什么"，比一张空图诚实。
    auto *trend = new DvaCard(QString::fromUtf8(str::kCardChannelTrend), this);
    trend->bodyLayout()->addWidget(hint_label(QString::fromUtf8(str::kEmptyNoResult), trend));
    contentLayout()->addWidget(trend);

    // 500 ms 轮询（与源数据页同一套节流纪律）：不把 application 线程的事件搬进
    // GUI 线程，也就没有"页面先销毁、事件后到"的生命周期问题。
    auto *timer = new QTimer(this);
    timer->setInterval(500);
    connect(timer, &QTimer::timeout, this, [this]() { refresh(); });
    timer->start();

    refresh();
}

void OnlineAnalysisPage::refresh()
{
    IBatchQuery *query = ctx_.batches();
    if (query == nullptr) {
        // 服务未装配：**不是"0 批"**（D-14 第二态）。
        stat_running_->setValue(QString::fromUtf8(str::kNotAvailable));
        stat_features_->setValue(QString::fromUtf8(str::kNotAvailable));
        batch_source_tag_->setText(QStringLiteral("未装配"));
        batch_source_tag_->setStatus(StatusKind::kWarning);
        rows_.clear();
        last_signature_.clear();
        model_->removeRows(0, model_->rowCount());
        failure_detail_->setText(QString::fromUtf8(str::kEmptyBatchNotAssembled));
        return;
    }

    const BatchStats stats = query->stats();
    stat_running_->setValue(QString::number(stats.live));
    stat_features_->setValue(QString::number(stats.succeeded));
    stat_features_->setFootnote(
            QStringLiteral("失败 %1 · 共 %2 批").arg(stats.failed).arg(stats.total));
    stat_features_->setStatus(stats.failed > 0 ? StatusKind::kWarning : StatusKind::kSuccess);

    const std::vector<BatchRow> rows = query->recent(50);
    batch_source_tag_->setText(rows.empty() ? QStringLiteral("等待文件")
                                            : QStringLiteral("最近 %1 批").arg(rows.size()));
    batch_source_tag_->setStatus(rows.empty() ? StatusKind::kNeutral : StatusKind::kSuccess);
    refresh_table(rows);
}

void OnlineAnalysisPage::refresh_table(const std::vector<BatchRow> &rows)
{
    const std::string signature = batch_signature(rows);
    const bool same = signature == last_signature_ && rows.size() == rows_.size();
    rows_ = rows;
    if (same) {
        return;
    }
    last_signature_ = signature;

    const int keep = selected_row_;
    model_->removeRows(0, model_->rowCount());
    for (const BatchRow &r : rows) {
        auto make = [](const QString &text) {
            auto *item = new QStandardItem(text);
            item->setEditable(false);
            return item;
        };
        const QString reason = !r.first_error_code.isEmpty()
                ? QStringLiteral("%1：%2").arg(r.first_error_code, r.first_error_message)
                : (r.live ? QStringLiteral("—") : QString());
        model_->appendRow({ make(QStringLiteral("#%1 %2").arg(r.id).arg(r.label)), make(r.state),
                            make(QString::number(r.planned)), make(QString::number(r.succeeded)),
                            make(QString::number(r.failed)), make(QString::number(r.rejected)),
                            make(QString::number(r.skipped)), make(reason) });
    }

    // 空表**不能只是一张空表**：告诉用户下一步做什么。
    if (rows.empty()) {
        model_->appendRow({ new QStandardItem(QString::fromUtf8(str::kEmptyNoBatches)),
                            new QStandardItem(QString()), new QStandardItem(QString()),
                            new QStandardItem(QString()), new QStandardItem(QString()),
                            new QStandardItem(QString()), new QStandardItem(QString()),
                            new QStandardItem(QString()) });
        show_failure_detail(-1);
        return;
    }

    // 恢复选中：内容变了也要让用户停在原来那一批上（越界则回到第一行）。
    const int row = (keep >= 0 && keep < static_cast<int>(rows.size())) ? keep : 0;
    if (table_ != nullptr && model_->rowCount() > row) {
        table_->setCurrentIndex(model_->index(row, 0));
    }
    show_failure_detail(row);
}

void OnlineAnalysisPage::show_failure_detail(int row)
{
    selected_row_ = row;
    if (failure_detail_ == nullptr) {
        return;
    }
    if (ctx_.batches() == nullptr) {
        // 未装配与"还没来文件"是两件事：前者要用户去配特征/结果服务，
        // 后者只要等文件。混成一句话会让用户白等。
        failure_detail_->setText(QString::fromUtf8(str::kEmptyBatchNotAssembled));
        return;
    }
    if (row < 0 || row >= static_cast<int>(rows_.size())) {
        failure_detail_->setText(rows_.empty() ? QString::fromUtf8(str::kEmptyNoBatches)
                                               : QString::fromUtf8(str::kEmptyNoFailure));
        return;
    }
    failure_detail_->setText(failure_text(rows_[static_cast<std::size_t>(row)]));
}

int OnlineAnalysisPage::batch_row_count() const
{
    return static_cast<int>(rows_.size());
}

QString OnlineAnalysisPage::stat_running_text() const
{
    return stat_running_ != nullptr ? stat_running_->valueText() : QString();
}

QString OnlineAnalysisPage::stat_features_text() const
{
    return stat_features_ != nullptr ? stat_features_->valueText() : QString();
}

QString OnlineAnalysisPage::failure_detail_of(int row)
{
    show_failure_detail(row);
    return failure_detail_ != nullptr ? failure_detail_->text() : QString();
}

void OnlineAnalysisPage::select_row(int row)
{
    if (table_ == nullptr || row < 0 || row >= model_->rowCount()) {
        return;
    }
    table_->setCurrentIndex(model_->index(row, 0));
}

int OnlineAnalysisPage::current_row() const
{
    if (table_ == nullptr) {
        return -1;
    }
    const QModelIndex index = table_->currentIndex();
    return index.isValid() ? index.row() : -1;
}

// ---------------------------------------------------------------- 工作区

WorkbenchPage::WorkbenchPage(ShellContext &ctx, QWidget *parent) : QWidget(parent), ctx_(ctx)
{
    // 非滚动三栏（§4.5 的例外）：左通道、中图区、右信号处理。
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(28, 20, 28, 20);
    outer->setSpacing(12);

    auto *head = new QHBoxLayout();
    head->setContentsMargins(0, 0, 0, 0);
    auto *title = new QLabel(QString::fromUtf8(str::kWorkbenchTitle), this);
    title->setStyleSheet(QStringLiteral("font-size: 22px; font-weight: 600; color: %1;")
                                 .arg(theme_color(ElaThemeType::BasicText).name()));
    head->addWidget(title);
    head->addStretch(1);
    auto *back = new ElaPushButton(QString::fromUtf8(str::kBackToOnline), this);
    head->addWidget(back);
    connect(back, &ElaPushButton::clicked, this, [this]() { emit back_requested(); });
    outer->addLayout(head);

    auto *columns = new QHBoxLayout();
    columns->setContentsMargins(0, 0, 0, 0);
    columns->setSpacing(12);

    // 左：通道（S1 无通道数据源，只给控件骨架）
    auto *left = new DvaCard(QStringLiteral("通道"), this);
    left->setFixedWidth(220);
    left->bodyLayout()->addWidget(hint_label(QString::fromUtf8(str::kEmptyQueryPort), left));
    columns->addWidget(left);

    // 中：四图占位。**不画假图**——`IPlotHost` 要真实结果（I4 未接）。
    auto *center = new DvaCard(QString::fromUtf8(str::kCardFourPlots), this);
    auto *grid = new QGridLayout();
    grid->setContentsMargins(0, 0, 0, 0);
    grid->setSpacing(12);
    for (int i = 0; i < 4; ++i) {
        auto *cell = new QLabel(QString::fromUtf8(str::kEmptyNoResult), center);
        cell->setAlignment(Qt::AlignCenter);
        cell->setMinimumSize(320, 180);
        cell->setStyleSheet(QStringLiteral("border: 1px dashed %1; border-radius: 10px; "
                                           "color: %2; font-size: 12px;")
                                    .arg(theme_color(ElaThemeType::BasicBorder).name(),
                                         theme_color(ElaThemeType::BasicDetailsText).name()));
        grid->addWidget(cell, i / 2, i % 2);
    }
    center->bodyLayout()->addLayout(grid);
    columns->addWidget(center, 1);

    // 右：信号处理（起止百分比）。**UI 只收集输入**，换算归 `resolve_range()`（§6.3.1）。
    auto *right = new DvaCard(QStringLiteral("信号处理"), this);
    right->setFixedWidth(240);
    right->bodyLayout()->addWidget(hint_label(QStringLiteral("起止百分比"), right));
    auto *start = new QLineEdit(QStringLiteral("0"), right);
    auto *end = new QLineEdit(QStringLiteral("100"), right);
    right->bodyLayout()->addWidget(start);
    right->bodyLayout()->addWidget(end);
    right->bodyLayout()->addWidget(hint_label(
            QStringLiteral("索引由 application::resolve_range() 解释，UI 不自算"), right));
    columns->addWidget(right);

    outer->addLayout(columns, 1);
}

} // namespace shell
} // namespace ui
} // namespace dva
