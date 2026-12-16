// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
#pragma once

namespace dva {
namespace worker {

/// `ops/matlab-bindings.json` 的原文（构建期嵌入）。
///
/// 为什么嵌入而不是运行时读文件：绑定表与 worker 是**同一个交付物**，分开装就会出现
/// "换了 exe 没换 json"这种版本错配——症状是某个算子突然算错，而两边都"看起来对"。
/// 与 engine.m2c 嵌入 `catalog.json` 是同一条理由。
const char *bindings_json() noexcept;

} // namespace worker
} // namespace dva
