# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# FFTW 的 CMake 接入目标。P4 的 engine.m2c include 本文件即可，
# 不要在别处再写一遍 FFTW 的构建参数——"同一套码集"这条承诺只能有一个事实源。
#
#   include(${CMAKE_SOURCE_DIR}/dva/third_party/fftw.cmake)
#   target_link_libraries(dva_engine_m2c_objs PRIVATE dva::fftw)
#
# 上游：https://www.fftw.org/fftw-3.3.10.tar.gz（GPL-2.0-or-later）
# 裁剪与构建参数的完整说明见 `fftw-3.3.10/README.dva.md`。

if(TARGET dva::fftw)
    return()
endif()

set(DVA_FFTW_ROOT "${CMAKE_CURRENT_LIST_DIR}/fftw-3.3.10")

if(NOT EXISTS "${DVA_FFTW_ROOT}/CMakeLists.txt")
    message(FATAL_ERROR
        "找不到 vendored FFTW：${DVA_FFTW_ROOT}/CMakeLists.txt\n"
        "检查 dva/third_party/fftw-3.3.10 是否完整（见同目录 README.dva.md）。")
endif()

# ---- 构建参数：两平台必须一致（§6.8.3 前提 3）-------------------------------
# 这些 option 在 add_subdirectory **之前**设置才会生效（上游用 option()，带 cache）。
set(BUILD_SHARED_LIBS   OFF CACHE BOOL "" FORCE)
set(BUILD_TESTS         OFF CACHE BOOL "" FORCE)
set(ENABLE_FLOAT        OFF CACHE BOOL "" FORCE)
set(ENABLE_LONG_DOUBLE  OFF CACHE BOOL "" FORCE)
set(ENABLE_QUAD_PRECISION OFF CACHE BOOL "" FORCE)
# **全关**：一个 SIMD 码集都不编。理由（设计 §6.8.3 前提 3 要求"两平台同一套码集"）：
# FFTW 的 CMake 用 `check_c_compiler_flag` 探测 `/arch:SSE2`，而 **MSVC x64 不接受这个开关**
# （实测 HAVE_SSE2 - Failed），GCC 9.3 接受 `-msse2`。于是"两平台都编 SSE2"在这套
# 构建下根本做不到——硬开的结果是 Windows 出标量码、麒麟出 SSE2 码，
# 正是该前提要防的"同一输入在两平台结果不同"。
# 标量码集是 MSVC 与 GCC 9.3 **都能**产出的唯一共同子集；pocketfft 同样不用 SIMD 内在函数，
# 所以两个后端是同一量级的对手。代价是 FFTW 慢一截，记入 P4-fftw-eval.md。
set(ENABLE_SSE          OFF CACHE BOOL "" FORCE)
set(ENABLE_SSE2         OFF CACHE BOOL "" FORCE)
set(ENABLE_AVX          OFF CACHE BOOL "" FORCE)
set(ENABLE_AVX2         OFF CACHE BOOL "" FORCE)
set(ENABLE_THREADS      OFF CACHE BOOL "" FORCE)
set(ENABLE_OPENMP       OFF CACHE BOOL "" FORCE)
set(DISABLE_FORTRAN      ON CACHE BOOL "" FORCE)

# 上游 CMakeLists 声明 `cmake_minimum_required(VERSION 3.0)`，而 CMake 4.x 已移除
# 对 <3.5 的兼容。**不改 vendored 源码**（"一个字节都不要改"是许可登记的承诺），
# 用官方逃生口 CMAKE_POLICY_VERSION_MINIMUM 把下限抬到 3.5。它必须在
# add_subdirectory 之前设好，且只影响这个子工程。
if(CMAKE_VERSION VERSION_GREATER_EQUAL "4.0")
  set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
endif()

# 上游 CMakeLists 的工程名是 `fftw`，产物是 `fftw3`（静态库）。
# 二进制目录放在 third_party 自己的 build 树下，不污染 dva/build 的目录结构。
add_subdirectory("${DVA_FFTW_ROOT}" "${CMAKE_CURRENT_BINARY_DIR}/fftw-3.3.10" EXCLUDE_FROM_ALL)

if(NOT TARGET fftw3)
    message(FATAL_ERROR "FFTW 构建没有产出 fftw3 目标（上游 CMakeLists 变了？）")
endif()

add_library(dva::fftw INTERFACE IMPORTED)
set_target_properties(dva::fftw PROPERTIES INTERFACE_LINK_LIBRARIES fftw3)

# SYSTEM：FFTW 的告警不归我们修。项目开了 -Werror（GCC）/ /WX（MSVC），
# 上游一条告警就能让产品构建失败。
get_target_property(DVA_FFTW_INCLUDES fftw3 INTERFACE_INCLUDE_DIRECTORIES)
if(NOT DVA_FFTW_INCLUDES)
    set(DVA_FFTW_INCLUDES "${DVA_FFTW_ROOT}/api")
endif()

# 上游 fftw3.h 在 api/ 下，且 fftw3 目标不一定带 include 目录（取决于上游版本），
# 这里显式补一次，避免"链接得上、编译不过"。
add_library(dva_fftw_include INTERFACE)
target_include_directories(dva_fftw_include SYSTEM INTERFACE "${DVA_FFTW_ROOT}/api")
target_link_libraries(dva::fftw INTERFACE dva_fftw_include)
