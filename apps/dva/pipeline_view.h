// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `ui::shell::IPipeline` 的实现声明（S1）。头文件只声明，避免把
// `pipeline_host.h`（application 依赖）带进 ui 层。

#pragma once

#include "pipeline_host.h"

#include "PipelineView.h"

namespace dva {
namespace app {

class PipelineView final : public ui::shell::IPipeline
{
public:
    /// `host` 不拥有：由 `main.cpp` 持有，生命周期长于所有页面。
    explicit PipelineView(PipelineHost *host);

    ui::shell::PipelineStatus status() const override;
    bool start(QString *err) override;
    bool select_test_item(int test_item_index, QString *err) override;
    int active_test_item_index() const override;
    void pause() override;
    bool resume(QString *err) override;
    std::pair<int, int> scan_once() override;
    application::FileQueryPage files(const application::FileFilter &filter,
                                     application::FileSortKey sort, const std::string &cursor,
                                     std::size_t limit) override;
    /// 最近文件（今日优先）：持久域与会话行合并，`page.scope` 决定表头写"今日"
    /// 还是"仅本次运行"。实现在 `PipelineHost::recent_files()`。
    application::FileQueryPage recent_files(std::size_t limit) override;
    ui::ChannelCurveSnapshot channel_curves() const override;

    /// 四张统计卡（`DailyStatsView`：文件数口径 + 范围说明）。
    ui::shell::DailyStatsView daily_stats() const override;

private:
    PipelineHost *host_ = nullptr;
};

} // namespace app
} // namespace dva
