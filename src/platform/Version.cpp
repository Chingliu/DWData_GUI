// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
#include "dva/platform/Version.h"

// 版本号由 CMake 的 project(dva VERSION x.y.z) 注入，源码里不写字面量——
// 否则改版本要动两处，而两处不一致时没人会发现。
#ifndef DVA_VERSION_STRING
#  define DVA_VERSION_STRING "0.0.0-dev"
#endif
#ifndef DVA_VERSION_MAJOR
#  define DVA_VERSION_MAJOR 0
#endif
#ifndef DVA_VERSION_MINOR
#  define DVA_VERSION_MINOR 0
#endif
#ifndef DVA_VERSION_PATCH
#  define DVA_VERSION_PATCH 0
#endif
// 构建标识：配置期由 CMake 执行 git rev-parse 注入；找不到 git 时为 unknown。
#ifndef DVA_BUILD_ID
#  define DVA_BUILD_ID "unknown"
#endif

namespace dva {
namespace platform {
const char *version() noexcept
{
    return DVA_VERSION_STRING;
}

const char *build_id() noexcept
{
    return DVA_BUILD_ID;
}

int version_major() noexcept
{
    return DVA_VERSION_MAJOR;
}

int version_minor() noexcept
{
    return DVA_VERSION_MINOR;
}

int version_patch() noexcept
{
    return DVA_VERSION_PATCH;
}
} // namespace platform
} // namespace dva
