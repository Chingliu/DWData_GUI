// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `IPipeline` 的生产实现：把 `PipelineHost` 的 POD 快照翻译成页面要的结构。
//
// 这一层只做三件事：取值、转 QString、把稳定码翻成中文。**不做判断**
// （"要不要显示红色"是页面的事，"能不能启动"是 host 的事）。

#include "pipeline_view.h"

#include "pipeline_host.h"

#include "dva/application/MonitorSession.h"

#include <utility>

namespace dva {
namespace app {

namespace {

QString state_text(application::SessionState state)
{
    // `to_string` 是 application 层的稳定词表（英文稳定码）；页面要中文。
    // 不做通用翻译表：只有 6 个值，逐个列出比"查表 + 缺项回落"更难漂移。
    switch (state) {
    case application::SessionState::kIdle:
        return QStringLiteral("未启动");
    case application::SessionState::kStarting:
        return QStringLiteral("启动中");
    case application::SessionState::kRunning:
        return QStringLiteral("监控中");
    case application::SessionState::kPaused:
        return QStringLiteral("已暂停（队列满）");
    case application::SessionState::kStopped:
        return QStringLiteral("已停止");
    case application::SessionState::kFailed:
        return QStringLiteral("启动失败");
    }
    return QStringLiteral("未知");
}

} // namespace

PipelineView::PipelineView(PipelineHost *host) : host_(host) { }

ui::shell::PipelineStatus PipelineView::status() const
{
    ui::shell::PipelineStatus out;
    if (host_ == nullptr) {
        return out;
    }
    const PipelineSnapshot snap = host_->snapshot();
    out.assembled = true;
    out.running = snap.running;
    out.session_started = snap.session_state != application::SessionState::kIdle;
    out.session_state = state_text(snap.session_state);
    out.rounds = snap.counters.rounds;
    out.enumerated = snap.counters.enumerated;
    out.pushed = snap.counters.pushed;
    out.skipped_processed = snap.counters.skipped_processed;
    out.abandoned = snap.counters.abandoned;
    out.queue_depth = snap.queue_depth;
    out.queue_capacity = snap.queue_capacity;
    out.archived = snap.archived;
    out.parsed = snap.parsed;
    out.parse_failed = snap.parse_failed;
    out.archive_failed = snap.archive_failed;
    out.analysis_ready = snap.analysis_ready;
    out.batches_started = snap.batches_started;
    out.batch_failed = snap.batch_failed;
    out.runs_resident = snap.runs_resident;
    out.curves_generation = snap.curves_generation;
    out.directory = QString::fromStdString(host_->config().directory);
    out.last_error_code = QString::fromStdString(snap.last_error_code);
    out.last_error_detail = QString::fromStdString(snap.last_error_detail);
    out.baseline = snap.counters.baseline;
    return out;
}

bool PipelineView::start(QString *err)
{
    if (host_ == nullptr) {
        if (err != nullptr) {
            *err = QStringLiteral("not_configured");
        }
        return false;
    }
    std::string e;
    if (!host_->start(&e)) {
        if (err != nullptr) {
            *err = QString::fromStdString(e);
        }
        return false;
    }
    return true;
}

bool PipelineView::select_test_item(int test_item_index, QString *err)
{
    if (host_ == nullptr) {
        if (err != nullptr) {
            *err = QStringLiteral("not_configured");
        }
        return false;
    }
    if (test_item_index < 0) {
        if (err != nullptr) {
            *err = QStringLiteral("test_item_unavailable");
        }
        return false;
    }
    std::string e;
    if (!host_->select_test_item(static_cast<std::uint32_t>(test_item_index), &e)) {
        if (err != nullptr) {
            *err = QString::fromStdString(e);
        }
        return false;
    }
    return true;
}

int PipelineView::active_test_item_index() const
{
    if (host_ == nullptr) {
        return -1;
    }
    const application::TestItemContext ctx = host_->active_context();
    if (!ctx.resolved()) {
        return -1;
    }
    return ctx.legacy_index().has_value() ? static_cast<int>(*ctx.legacy_index()) : -1;
}

void PipelineView::pause()
{
    if (host_ != nullptr) {
        host_->pause();
    }
}

bool PipelineView::resume(QString *err)
{
    if (host_ == nullptr) {
        if (err != nullptr) {
            *err = QStringLiteral("not_configured");
        }
        return false;
    }
    std::string e;
    if (!host_->resume(&e)) {
        if (err != nullptr) {
            *err = QString::fromStdString(e);
        }
        return false;
    }
    return true;
}

std::pair<int, int> PipelineView::scan_once()
{
    if (host_ == nullptr) {
        return { -1, 0 };
    }
    const application::ScanReport report = host_->scan_once();
    if (!report.error_code.empty()) {
        return { -1, 0 };
    }
    return { static_cast<int>(report.enumerated), static_cast<int>(report.pushed) };
}

application::FileQueryPage PipelineView::files(const application::FileFilter &filter,
                                               application::FileSortKey sort,
                                               const std::string &cursor, std::size_t limit)
{
    if (host_ == nullptr) {
        application::FileQueryPage page;
        page.error.kind = application::FileQueryError::Kind::kUnavailable;
        page.error.code = "not_assembled";
        return page;
    }
    application::IFileQuery *query = host_->file_query();
    if (query == nullptr) {
        application::FileQueryPage page;
        page.error.kind = application::FileQueryError::Kind::kUnavailable;
        page.error.code = "not_assembled";
        return page;
    }
    return query->list(filter, sort, cursor, limit);
}

application::FileQueryPage PipelineView::recent_files(std::size_t limit)
{
    if (host_ == nullptr) {
        application::FileQueryPage page;
        page.error.kind = application::FileQueryError::Kind::kUnavailable;
        page.error.code = "not_assembled";
        return page;
    }
    return host_->recent_files(limit);
}

ui::shell::DailyStatsView PipelineView::daily_stats() const
{

    ui::shell::DailyStatsView out;
    if (host_ == nullptr) {
        return out; // kUnavailable：装配层没接线，页面显示 `—`
    }
    const DailyStats stats = host_->daily_stats();
    switch (stats.scope) {
    case DailyStats::Scope::kUnavailable:
        out.scope = ui::shell::DailyStatsView::Scope::kUnavailable;
        break;
    case DailyStats::Scope::kSession:
        out.scope = ui::shell::DailyStatsView::Scope::kSession;
        break;
    case DailyStats::Scope::kToday:
        out.scope = ui::shell::DailyStatsView::Scope::kToday;
        break;
    }
    out.discovered = stats.discovered;
    out.parsed = stats.parsed;
    out.attention = stats.attention;
    out.scope_note = QString::fromStdString(stats.scope_note);
    return out;
}

ui::ChannelCurveSnapshot PipelineView::channel_curves() const
{
    ui::ChannelCurveSnapshot out;
    if (host_ == nullptr) {
        return out;
    }
    // 与 status() 同一套翻译纪律：只做取值与 std::string → QString，不做判断。
    const ChannelPreviewData preview = host_->channel_preview();
    out.generation = preview.generation;
    out.display_name = QString::fromStdString(preview.display_name);
    out.test_item_index = preview.test_item_index;
    out.channels.reserve(preview.channels.size());
    for (const ChannelPreviewChannel &ch : preview.channels) {
        ui::ChannelCurveChannel curve;
        curve.name = QString::fromStdString(ch.name);
        curve.unit = QString::fromStdString(ch.unit);
        curve.axis_note = QString::fromStdString(ch.axis_note);
        curve.x = ch.x;
        curve.y = ch.y;
        curve.sample_count = ch.sample_count;
        out.channels.push_back(std::move(curve));
    }
    return out;
}

} // namespace app
} // namespace dva
