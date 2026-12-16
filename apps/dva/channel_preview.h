// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 通道曲线预览的**捕获函数**（T-UI-021，设计 §3.2）。
//
// ## 为什么声明与存储分两个文件，而且捕获在 UI 门内的库里
//
// 捕获要调 `ui::sample`（min/max 桶降采样，`dva::ui` 目标），而 `dva_pipeline_host`
// 必须保持 Qt-free（无头 CI 与 tests/p9 的非 Qt 用例要链接它）。所以：
//
//     ChannelPreviewStore（纯 std）   → dva_pipeline_host（本存储随宿主编译）
//     capture_channel_preview（ui::sample）→ dva_pipeline_view（UI 门内）
//     main.cpp 在 DVA_WITH_SHELL 块里把捕获函数注入 PipelineHost
//
// 注入而不是让 host 反向依赖：`pipeline_view` 本来就依赖 `pipeline_host`，
// 再反过来就是环。头本身只有 std/Ingestion 类型，不把 Qt 带进任何无头构建。

#pragma once

#include "channel_preview_store.h"

#include "dva/application/IngestionService.h"

#include <cstddef>
#include <string>

namespace dva {
namespace app {

/// 预览点数预算（每通道，min/max 桶）。典型画布 1100–2000px，4096 ≥ 2×px，
/// A-4 的"峰值位置差 ≤ 1 像素"绰绰有余（设计 §3.4）。**放大窗口不重采样**——
/// 要逐点保真就得走 reader 重读路径（SDK 槽位 + 归档搬移），本期明确不做。
inline constexpr std::size_t kPreviewPoints = 4096;

/// 从解析产物捕获一份通道曲线快照（`PipelineHost::handle()` 的挂钩实现）。
///
/// - `io.run.channels` 逐通道处理：`io.samples` 里有的 → `ui::sample` 降采样 +
///   轴换算；没有的（0 样本 / 无效）→ 空序列 + `axis_note`，不静默丢弃；
/// - `uniform_time` 轴换算成秒（t0 + src_index/fs）；其余轴按点号显示并写
///   `axis_note`（`ParsedRun` 不保留时间戳数组，设计 §8.3）；
/// - 失败（`io.ok` 为假等编程性错误）时 `*skip_reason` 非空——调用方不把返回值
///   进 store，generation 保持不变（页面上一次显示保持，日志记 captured_skipped）。
///
/// 线程：解析 worker（串行）。不碰 QWidget、不碰 Qt 类型。
ChannelPreviewData capture_channel_preview(const application::IngestOutcome &io,
                                           const std::string &display_name,
                                           std::string *skip_reason);

} // namespace app
} // namespace dva
