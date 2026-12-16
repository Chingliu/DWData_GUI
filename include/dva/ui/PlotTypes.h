// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// UI 层公共类型（P6-S2，设计 §9.1）
//
// **本头只允许 Qt 基础类型**（QWidget/QImage/QColor/QFont），不许出现任何 Qwt
// 符号——`GATE-P6-06` 用 `grep -rn "qwt" include/dva/ui` 守这一条。理由不是洁癖：
// Qwt 类型一旦出现在公开头，换渲染库（ADR-0030 的复评条件）就要改所有调用方。

#pragma once

#include "dva/domain/PlotSpec.h"

#include <QColor>
#include <QImage>
#include <QString>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace dva {
namespace ui {

using domain::PlotDiagnostic;
using domain::PlotSpecHeader;
using domain::PlotViewport;
using domain::SeriesData;

/// Header + Payload 的一对。**Payload 不拥有数据**，靠 `keep_alive` 保活（ADR-0029）。
struct PlotSpec
{
    PlotSpecHeader header;
    domain::PlotPayload payload;
};

// ---------------------------------------------------------------- 交互

enum class InteractionFlag : std::uint32_t {
    kNone = 0,
    kZoomRect = 1u << 0,
    kZoomWheel = 1u << 1,
    kPan = 1u << 2,
    kCursorRead = 1u << 3,
    kRangeSelect = 1u << 4,
    kLegendToggle = 1u << 5,
    kExport = 1u << 6,
};
using InteractionFlags = std::uint32_t;

inline InteractionFlags operator|(InteractionFlag a, InteractionFlag b)
{
    return static_cast<InteractionFlags>(a) | static_cast<InteractionFlags>(b);
}

struct PlotRange
{
    double x_min = 0.0;
    double x_max = 0.0;
    std::string x_unit;
};

/// 读数样本（S4 用；S2 只定义类型，不实现取点）。
struct ReadoutSample
{
    bool valid = false;
    std::size_t series_index = 0;
    std::uint64_t src_index = 0; ///< **源数据**下标，不是显示序列下标
    double x = 0.0;
    double y = 0.0;
    std::string x_unit;
    std::string y_unit;
    std::string series_label;
};

enum class ExportFormat : std::uint8_t { kPng = 0, kSvg, kPdf };

struct ExportRequest
{
    QString path;
    int width = 1280;
    int height = 720;
    double device_pixel_ratio = 1.0;
    ExportFormat format = ExportFormat::kPng;
};

/// `set_spec` / `update_series` 的返回值。**不用 bool**——"为什么没生效"必须可分。
enum class UpdateStatus : std::uint8_t {
    kApplied = 0, ///< 已生效
    kRejectedInvalid, ///< 契约校验失败（诊断里有码），**上一张图保留**
    kStaleGeneration, ///< 序号比当前小 → 过期结果，静默丢弃（记 info）
    kHostInvalid, ///< host 已销毁 / 控件失效（§9.3 规则 L-3）
};

struct PlotUpdateResult
{
    UpdateStatus status = UpdateStatus::kApplied;
    std::vector<PlotDiagnostic> diagnostics;
};

} // namespace ui
} // namespace dva
