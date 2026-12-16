# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# nlohmann/json 的 CMake 接口目标（ADR-0008）。
# 版本与路径只有本文件一个事实源，别处不要再写 include 路径。
#
#   include(${CMAKE_SOURCE_DIR}/dva/third_party/nlohmann.cmake)
#   target_link_libraries(dva_json PRIVATE dva::nlohmann_json)
#
# 头文件模式：nlohmann 是纯 header-only，没有需要编译的源文件。

if(TARGET dva::nlohmann_json)
    return()
endif()

set(DVA_NLOHMANN_ROOT "${CMAKE_CURRENT_LIST_DIR}/nlohmann-json-3.11.3")

if(NOT EXISTS "${DVA_NLOHMANN_ROOT}/include/nlohmann/json.hpp")
    message(FATAL_ERROR
        "找不到 vendored nlohmann/json：${DVA_NLOHMANN_ROOT}/include/nlohmann/json.hpp\n"
        "检查 dva/third_party/nlohmann-json-3.11.3 是否完整（见同目录 README.dva.md）。")
endif()

add_library(dva_nlohmann_json INTERFACE)
add_library(dva::nlohmann_json ALIAS dva_nlohmann_json)

# SYSTEM：第三方头的告警不归我们修。本项目开了 -Werror（GCC）与 /W4（MSVC），
# 不加 SYSTEM 的话，一次上游版本升级就可能让产品构建失败。
target_include_directories(dva_nlohmann_json SYSTEM INTERFACE
    "${DVA_NLOHMANN_ROOT}/include")

# 不定义任何 nlohmann 宏：
#   JSON_USE_IMPLICIT_CONVERSIONS → 保持默认（1）。关掉会让 `j.get<T>()` 行为变化，
#     而 facade 层依赖显式 get<T>()，与宏无关；保持默认减少"宏影响语义"的面。
#   JSON_NOEXCEPTION             → **不定义**。facade 内部用 try/catch 转错误码，
#     不用 -fno-exceptions 构建（GCC 9.3 + MSVC 都支持异常，且 engineering-baseline §1.6
#     允许单 TU 内用异常做 RAII/错误转换）。
#   JSON_DIAGNOSTICS             → 不定义（Release 下额外开销，调试时可临时打开）。
#
# 若将来要压缩编译时间，可在**单个 target** 上定义 JSON_NO_IO / JSON_NOEXCEPTION，
# 但必须同步改 facade 的异常处理——不许只在一处改。
