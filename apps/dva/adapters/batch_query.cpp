// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `BatchQueryAdapter` 的实现。见头文件。

#include "batch_query.h"

#include <algorithm>
#include <string>
#include <utility>

namespace dva {
namespace app {

namespace {

QString state_text(application::BatchState state)
{
    // 与 `PipelineView::state_text` 同一口径：application 给稳定英文码，
    // 页面要中文，逐个列出比"查表 + 缺项回落"更难漂移（只有 5 个值）。
    using application::BatchState;
    switch (state) {
    case BatchState::kRunning:
        return QStringLiteral("运行中");
    case BatchState::kSucceeded:
        return QStringLiteral("已完成");
    case BatchState::kPartiallySucceeded:
        return QStringLiteral("部分成功");
    case BatchState::kFailed:
        return QStringLiteral("失败");
    case BatchState::kCancelled:
        return QStringLiteral("已取消");
    }
    return QStringLiteral("未知");
}

ui::shell::BatchRow to_row(const application::BatchOutcome &outcome)
{
    ui::shell::BatchRow row;
    row.id = outcome.id;
    row.label = QString::fromStdString(outcome.label_zh);
    row.state = state_text(outcome.state);
    row.live = outcome.state == application::BatchState::kRunning;
    row.planned = outcome.planned;
    row.accepted = outcome.accepted;
    row.succeeded = outcome.succeeded;
    row.failed = outcome.failed;
    row.cancelled = outcome.cancelled;
    row.rejected = outcome.rejected;
    row.skipped = outcome.skipped;
    row.first_error_code = QString::fromStdString(outcome.first_error_code);
    row.first_error_message = QString::fromStdString(outcome.first_error_message);
    row.failures_total = static_cast<std::uint32_t>(outcome.child_failures.size());
    for (const application::ChildFailure &failure : outcome.child_failures) {
        if (row.failures.size() >= BatchQueryAdapter::kMaxFailureRows) {
            break;
        }
        ui::shell::BatchFailureRow f;
        // 通道号 -1 / 特征号 0 = "未知"，**不猜 0**：猜出来的 0 号通道在真实文件里
        // 是合法的振动通道，用户会照着错的通道去查。
        f.channel = static_cast<int>(failure.channel);
        f.feature = static_cast<int>(failure.feature.value);
        f.code = QString::fromStdString(failure.error_code);
        f.message = QString::fromStdString(failure.error_message);
        row.failures.push_back(std::move(f));
    }
    return row;
}

} // namespace

std::vector<ui::shell::BatchRow> BatchQueryAdapter::recent(std::size_t limit)
{
    std::vector<ui::shell::BatchRow> out;
    if (batches_ == nullptr || limit == 0) {
        return out;
    }
    const std::vector<application::BatchId> ids = batches_->batch_ids();
    // `batch_ids()` 是升序；页面要"新的在前"，所以从尾部往回取。
    for (auto it = ids.rbegin(); it != ids.rend() && out.size() < limit; ++it) {
        application::BatchOutcome outcome;
        if (!batches_->find(*it, &outcome)) {
            continue;
        }
        out.push_back(to_row(outcome));
    }
    return out;
}

ui::shell::BatchStats BatchQueryAdapter::stats()
{
    ui::shell::BatchStats stats;
    if (batches_ == nullptr) {
        return stats;
    }
    for (const application::BatchId id : batches_->batch_ids()) {
        application::BatchOutcome outcome;
        if (!batches_->find(id, &outcome)) {
            continue;
        }
        ++stats.total;
        if (outcome.state == application::BatchState::kRunning) {
            ++stats.live;
        }
        stats.succeeded += outcome.succeeded;
        stats.failed += outcome.failed;
    }
    return stats;
}

} // namespace app
} // namespace dva
