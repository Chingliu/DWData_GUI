// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// T-VIEW-022：本仓引擎的端到端探针（`plot_probe --engine`）
//
// ## 这条探针存在的唯一理由
//
// P6 的 22 页图像全部来自 `m2c_dump` 的参照数组（`--qbin`），**本仓引擎一次都没被调用过**。
// 所以 `visual` 门禁证明的是"渲染器对同一份输入稳定"，**不是"本仓引擎算对了"**：
// 假设 `spectrum.bode` 的相位算错，图像仍然和基线一模一样，因为两边都绕过了引擎。
//
// 这里把引擎接上：**加载 `dva_engine_m2c.dll`（走 ABI，不是直接链静态库）**，
// 用与 `m2c_dump` 相同的输入调 `spectrum.bode`，再把结果与参照 qbin 逐点比。
//
// ## 为什么不经过 `IOpCatalog` / `IEngineFacade`
//
// 那两个端口在 `src/`、`apps/` 里**只有测试 fake，没有生产实现**（P5 欠账）。
// 探针是 app 层，允许直接用 `bridge`，所以这一版先证明"ABI 调用链通"；
// 生产装配（端口适配器）仍归 P9，不在本文件里假装做了。
//
// ## 与 `--qbin` 的分工
//
// `--qbin`：参照数组 → PlotSpec → PNG（**渲染**链路）
// `--engine`：输入 → 引擎 → 输出 → 与参照数组比（**计算**链路）
// 两条都通，才谈得上"图可信"。

#pragma once

#include <string>

namespace dva {
namespace probe {

/// `plot_probe --engine <inputs 目录> <page> <catalog.json>`
///
/// 成功返回 0（引擎输出与参照一致），不一致返回 1，环境不具备返回 2。
int run_engine_e2e(const std::string &inputs_dir, const std::string &page,
                   const std::string &catalog_path);

} // namespace probe
} // namespace dva
