// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// FFT 后端选择（ADR-0009 决策 2 / 设计 §6.8.3 前提 5）。
//
// 单独一个文件而不是塞进 module_entry.cpp：**需要 m2c 内部头**（`core/core.hpp` 的
// `m2c::detail::FftBackend`）的编译单元越少越好，而要用到这个选择的文件有两个
// （module_entry.cpp 的 engine.configure、analysis.cpp 的记账）。
//
// 覆盖规格：REQ-ANA-008（引擎元算子）

#pragma once

#include "dva/abi/dva_abi.h"

#include <cstdint>
#include <string_view>

namespace dva {
namespace engine {

#if DVA_ENGINE_WITH_M2C

/// 当前生效的后端名（"pocketfft" / "fftw"）。懒解析：宿主没配过时读一次
/// 环境变量 `DVA_FFT_BACKEND`，再没有就用编译期默认（`M2C_FFT_DEFAULT`）。
const char *effective_backend_name();

/// 把宿主给的字符串解析成后端名。允许 "pocketfft" / "fftw"。
/// 返回 false 时 *out 不变（调用方报 INVALID_VALUE 并给出允许值）。
bool parse_backend_name(std::string_view text, const char **out);

/// 会话级切换。返回false 表示 text 不是合法后端名（*out 不会被写）。
/// 调用方必须保证此刻没有在飞的算子调用（§6.8.3 前提 5）。
bool select_backend(std::string_view text, const char **out);

#else

inline const char *effective_backend_name() { return "pocketfft"; }
inline bool parse_backend_name(std::string_view, const char **) { return false; }
inline bool select_backend(std::string_view, const char **) { return false; }

#endif  // DVA_ENGINE_WITH_M2C

}  // namespace engine
}  // namespace dva
