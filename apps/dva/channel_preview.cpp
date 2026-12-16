// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu

#include "channel_preview.h"

#include "display/DisplaySampler.h"

#include "dva/domain/Axis.h"
#include "dva/domain/Channel.h"

#include <utility>

namespace dva {
namespace app {
namespace {

/// 轴换算（设计 §3.2 第 2 步）。返回 false = 没有可用的均匀时间轴，x 落在点号上。
///
/// `fs <= 0` 的均匀轴同样按点号处理：`index / 0` 是 Inf（Axis.h 文件头的
/// "fs 必须 > 0"硬约束），静默画出 Inf 轴正是旧系统阶次图的病根。
bool axis_to_seconds(const domain::Channel &channel, double *t0_s, double *dt_s)
{
    if (channel.axis.kind != domain::AxisSpec::Kind::uniform_time) {
        return false;
    }
    if (!(channel.axis.uniform.sample_rate_hz > 0.0)) {
        return false;
    }
    *t0_s = channel.axis.uniform.t0_s;
    *dt_s = 1.0 / channel.axis.uniform.sample_rate_hz;
    return true;
}

} // namespace

ChannelPreviewData capture_channel_preview(const application::IngestOutcome &io,
                                           const std::string &display_name,
                                           std::string *skip_reason)
{
    if (skip_reason != nullptr) {
        skip_reason->clear();
    }
    if (!io.ok) {
        if (skip_reason != nullptr) {
            *skip_reason = "ingest_not_ok";
        }
        return {};
    }

    ChannelPreviewData out;
    out.display_name = display_name;
    out.test_item_index = static_cast<int>(io.run.test_item_index);

    for (const domain::Channel &channel : io.run.run.channels) {
        ChannelPreviewChannel out_ch;
        out_ch.name = channel.name;
        out_ch.unit = channel.unit;
        out_ch.sample_count = channel.sample_count;

        // 样本唯一拥有者是 ParsedRun（io.run）；无效通道不进 samples map。
        const auto it = io.run.samples.find(channel.id);
        if (it == io.run.samples.end() || it->second.empty()) {
            // 0 样本 / 无效通道：空序列 + 说明，不静默丢（设计 §3.1 状态表）。
            // 无效原因优先（"read_partial:…"比"无样本"更能定位问题）。
            out_ch.axis_note =
                    channel.quality_note.empty() ? std::string("无样本") : channel.quality_note;
            out.channels.push_back(std::move(out_ch));
            continue;
        }

        // min/max 桶降采样。x 传 nullptr：DisplaySampler 用源下标当 x
        // （xat() 的空指针分支），随后按轴换算成秒——不复制源样本。
        ui::SampleRequest req;
        req.y = it->second.data();
        req.count = it->second.size();
        req.first = 0;
        req.last = it->second.size() - 1;
        req.px_width = kPreviewPoints;
        std::vector<std::string> diags;
        const ui::DisplaySeries series = ui::sample(req, &diags);

        double t0_s = 0.0;
        double dt_s = 0.0;
        if (axis_to_seconds(channel, &t0_s, &dt_s)) {
            out_ch.x.reserve(series.x.size());
            for (const double index : series.x) {
                out_ch.x.push_back(t0_s + index * dt_s);
            }
        } else {
            // 点号显示（非等间隔 / fs 未知）。x 保持源下标，上屏说明不静默。
            out_ch.x = std::move(series.x);
            out_ch.axis_note = "非等间隔通道，按点号显示";
        }
        out_ch.y = std::move(series.y);
        out.channels.push_back(std::move(out_ch));
    }

    // 通道一个都没有（ingest 不会让这发生——kNoChannel 会失败），防御到底：
    // 空 channels 的快照会被 UI 当"无数据"而不是崩溃源。
    return out;
}

} // namespace app
} // namespace dva
