// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
#pragma once

// platform 层的版本查询。放这里是刻意的：它是叶子依赖，谁都可以 include，
// 因此"版本号怎么算"只能有一个地方，不能每个模块各写一份。
namespace dva {
namespace platform {
// 形如 "0.1.0"；与顶层 CMake 的 project(dva VERSION x.y.z) 同源。
const char *version() noexcept;

// 形如 "g1a2b3c4d5e6" 或 "g1a2b3c4d5e6-dirty"；由顶层 CMake 在配置期注入
// （git rev-parse，失败时为 "unknown"）。崩溃转储、dva-cli diag bundle、
// manifest 都用它对齐"dump 与符号是否同一构建"（AGENTS §17.3）。
const char *build_id() noexcept;

int version_major() noexcept;
int version_minor() noexcept;
int version_patch() noexcept;
} // namespace platform
} // namespace dva
