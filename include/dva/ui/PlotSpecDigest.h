// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `spec_digest`（P6 I-8）：A 区 + B 区的 sha256，**C 区排除**。
//
// ## 为什么哈希在 ui 而不是 domain
//
// `canonical_spec_text()` 在 domain（纯 std，无加密库）；哈希用 Qt 的
// `QCryptographicHash`。**契约是"规范化文本 + sha256"两段**，所以 P7 若不想链 Qt，
// 拿同一个 canonical 文本 + 任何 sha256 实现都能算出同一个摘要。
//
// 这不是"随手放"，是分层的结果：domain 不该为一次哈希去 vendor 一个 sha256。

#pragma once

#include "dva/domain/PlotSpec.h"

#include <string>

namespace dva {
namespace ui {

/// 返回 64 位小写十六进制（`sha256(A区+B区规范化文本)`）。
std::string spec_digest(const domain::PlotSpecHeader &header);

/// 规范化文本本身（调试与 P7 存原文用）。
std::string spec_canonical_text(const domain::PlotSpecHeader &header);

} // namespace ui
} // namespace dva
