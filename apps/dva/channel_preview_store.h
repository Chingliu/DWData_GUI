// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 通道曲线预览的**捕获存储**（T-UI-021，设计 `docs/design/SOURCE-DATA-CHANNEL-CURVES-DESIGN.md`
// §3.2/§3.3）。
//
// ## 为什么它必须存在（设计 D2）
//
// `ParsedRun` 是样本的唯一拥有者，而它的驻留是**短命的**：批次终态即 `release`
// （`PipelineConfig::release_run_after_batch` 默认 true），"分析未装配"时甚至
// 根本不进仓库。GUI 的 500ms 轮询与它天然错拍。所以预览数据必须在**解析完成
// 当场**捕获并降采样（`capture_channel_preview()`，声明见 `channel_preview.h`），
// 这里只负责"存最新一份、读时值拷贝"。
//
// ## 线程纪律
//
// 写入方只有一个：解析 worker 线程（`PipelineHost::handle()` 内，单线程串行）。
// 读取方是 GUI 线程（`PipelineView::channel_curves()`）。一把互斥锁够了；
// 快照是值语义——读出来的数据与仓库的 add/release、与下一次捕获都无关，
// "批次终态释放数据集"伤不到它（tests/p9/channel_preview_test.cpp 的 T6）。
//
// ## 本头必须 Qt-free
//
// 它被 `dva_pipeline_host`（不链 Qt 的静态库）包含；翻译成 QString 是
// `pipeline_view.cpp`（UI 门内）的事。所以这里只有 std 类型。

#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace dva {
namespace app {

/// 一个通道的显示序列（捕获期已降采样）。
struct ChannelPreviewChannel
{
    std::string name; ///< UTF-8（io 层已统一编码，宪法 C-13）
    std::string unit; ///< 空串 = 无量纲
    /// 非空时随标题上屏。两类来源：`ParsedRun` 不保留时间戳数组，非等间隔通道
    /// 按点号显示并说明（设计 §8.3，不静默）；0 样本/无效通道给 `quality_note`
    /// 或"无样本"（0 样本是合法状态，`domain/Channel.h` 的 quality 语义）。
    std::string axis_note;
    std::vector<double> x; ///< 秒（uniform_time）或点号（见 axis_note），与 y 一一对应
    std::vector<double> y; ///< min/max 包络显示序列
    std::uint64_t sample_count = 0; ///< 源点数（上屏"约 N 点"用）
};

/// 最新解析完成文件的快照。generation 由 store 递增；0 = 本会话尚无解析完成文件。
struct ChannelPreviewData
{
    std::uint64_t generation = 0;
    std::string display_name; ///< 与最近文件表同源的文件名
    int test_item_index = -1;
    std::vector<ChannelPreviewChannel> channels;
};

/// 最新一份快照（mutex + 值拷贝）。**只存最新**：解析严格串行（单 worker），
/// "最新解析完成的文件"由捕获顺序自证（generation 单调递增），不依赖准入墙钟
/// `discovered_at`——大文件可能比后到的文件更晚完成。
class ChannelPreviewStore
{
public:
    /// 存一份新快照：generation = 上一次 + 1。`data.generation` 的传入值被忽略。
    void store(ChannelPreviewData data);

    /// 锁内值拷贝。generation 为 0 表示尚无捕获（快照其它字段无意义）。
    ChannelPreviewData load() const;

    /// 只取代数（GUI 500ms 轮询用：变了才调 `load()`，避免每 500ms 拷贝向量）。
    std::uint64_t generation() const;

private:
    mutable std::mutex mu_;
    ChannelPreviewData data_;
};

} // namespace app
} // namespace dva
