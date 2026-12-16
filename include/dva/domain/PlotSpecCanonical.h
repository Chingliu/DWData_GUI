// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `PlotSpecHeader` 的**规范化序列化**（P6 I-8，设计 §3.1/§3.7）
//
// ## 只序列化 A 区 + B 区
//
// C 区（`runtime` 的 display_facts、`theme_id`、视口）**必须排除**：
// 它们随视口变化（每次缩放都重采样）。若进摘要，同一张逻辑图缩放一次就产生新摘要，
// P7 重载必然判 `spec_digest_mismatch` —— **重建功能在第一次交互后永久失效**。
//
// ## 为什么是纯文本而不是二进制
//
// 纯文本可 diff、可进日志、可被人读。摘要的唯一用途是"判断两张图是不是同一张"，
// 不需要紧凑。P7 存的是原文 + 摘要，重载后重算摘要比对。
//
// ## 规范化规则（改了就破坏历史摘要）
//
// 1. 字段顺序固定，不按 map 迭代序；
// 2. 浮点用 `%.17g`（double 可无损往返的最短保证），不用默认 6 位；
// 3. 字符串**不做转义**但用长度前缀 `len:content`，避免分隔符歧义；
// 4. 每个字段一行，行首是字段名。
//
// 本头只依赖 std —— domain 层不能用加密库，哈希由上层做（`ui::spec_digest`）。

#pragma once

#include "dva/domain/PlotSpec.h"

#include <string>

namespace dva {
namespace domain {

/// A 区 + B 区的规范化文本。**确定性**：同一份 Header 永远得到同一个字符串。
std::string canonical_spec_text(const PlotSpecHeader &header);

} // namespace domain
} // namespace dva
