// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// M1：结果 + 绑定表 → PlotSpec（P6-S2，设计 §5.2、§3.5）
//
// 纯函数（不建 widget、不碰 Qt 事件循环），输入只有 `AnalysisResult` 与
// `PlotBinding`，输出 Header + Payload + 诊断。纯函数才测得动——这是 P5
// `ResultAssembler::validate()` 的同一条经验。
//
// **数据用共享句柄**（G1 的 `IResultStore::acquire()`）：Payload 里的指针指向
// 结果里的数组，`keep_alive` 持有 `shared_ptr<const AnalysisResult>`，所以
// 结果被从可查询集合里摘掉之后，图仍然有效（ADR-0029）。

#pragma once

#include "dva/application/Result.h"
#include "dva/ui/PlotBindingTable.h"
#include "dva/ui/PlotTypes.h"

#include <memory>
#include <string>
#include <vector>

namespace dva {
namespace ui {

struct BuildResult
{
    PlotSpec spec;
    std::vector<domain::PlotDiagnostic> diagnostics;
    bool ok = false;
};

/// 从一路结果构造一张图。
///
/// - `result`：**共享句柄**（`acquire()` 的产物），不是拷贝；
/// - `outputs`：结果里的输出名 → 下标，由调用方按绑定表的 claim 提供；
/// - 单位：用 `OutputDesc::unit`，`unit_unknown` 时留空并记 `unit_unknown` 诊断。
BuildResult build_plot_spec(std::shared_ptr<const application::AnalysisResult> result,
                            const PlotBinding &binding);

} // namespace ui
} // namespace dva
