# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# Qwt 6.3.0 的 CMake 目标（**从源码编译**，P7 期间的依赖整理）。
#
#   include(${CMAKE_SOURCE_DIR}/dva/third_party/qwt.cmake)
#   target_link_libraries(<target> PRIVATE dva::qwt)
#
# ## 为什么不再用"外部安装树 + QWT_ROOT"
#
# 旧做法要求机器上先有一个为 **Qt 5.14.2 + MSVC 2019 + x64** 编好的 Qwt 安装前缀
# （`QWT_ROOT`）。它放在 `.workbuddy-ai/` 下——那是 agent 的工作目录、被 gitignore、
# 而且是机器相关的。后果很具体：**新克隆的仓库配不出 UI 构建**，而错误信息只说
# "找不到 Qwt"，不告诉你从哪弄。
#
# 现在与 fftw / sqlite 一样：源码在 `third_party/`，随仓库一起编。`git clone` 之后
# 只要装了 Qt 就能配。代价是首次构建多约一分钟。
#
# ## 为什么是 SHARED（而不是静态库）
#
# Qwt 是 **LGPL-2.1 + 例外**。本项目虽然是 GPL-3.0-or-later（静态链接在许可上可行），
# 但 `LICENSE-AUDIT.md` 声明的分发形态是"动态链接"，而且产品侧一直按 `qwt.dll` 部署。
# 改成静态库会让"声明的许可姿态"与"实际产物"不一致——那种不一致在发布时才被发现。
#
# ## 特性开关
#
# 不定义 `QWT_NO_SVG` / `QWT_NO_OPENGL`：`qwt_plot_svgitem.cpp` 与
# `qwt_plot_opengl_canvas.cpp` 都需要对应 Qt 模块，而这些模块随 Qt 5.14.2 一起装。
# 关掉它们省不了多少编译时间，却会让"能不能画 SVG 背景"变成取决于构建配置的事。

if(TARGET dva::qwt)
    return()
endif()

set(DVA_QWT_ROOT "${CMAKE_CURRENT_LIST_DIR}/qwt-6.3.0")

if(NOT EXISTS "${DVA_QWT_ROOT}/src/qwt_plot.h")
    message(FATAL_ERROR
        "找不到 vendored Qwt：${DVA_QWT_ROOT}/src/qwt_plot.h\n"
        "检查 dva/third_party/qwt-6.3.0 是否完整（见同目录 README.dva.md）。")
endif()

file(GLOB DVA_QWT_SOURCES CONFIGURE_DEPENDS "${DVA_QWT_ROOT}/src/*.cpp")

add_library(dva_qwt SHARED ${DVA_QWT_SOURCES})
add_library(dva::qwt ALIAS dva_qwt)

# 导出/导入要**两个**宏配合（`qwt_global.h:27-35`）：
#   * `QWT_DLL`      —— 声明"这是 DLL 形态"，PUBLIC（使用方也要，否则读成空宏）
#   * `QWT_MAKEDLL`  —— 声明"我正在**编**这个 DLL"，PRIVATE（只有本 target）
#
# 只给 `QWT_DLL` 的实测症状：moc 生成的 `staticMetaObject` 定义报 C2491
# "不允许 dllimport 静态数据成员的定义"——因为编译自己的源文件时也走了 import 分支。
target_compile_definitions(dva_qwt
    PUBLIC QWT_DLL
    PRIVATE QWT_MAKEDLL)

target_include_directories(dva_qwt
    PUBLIC "${DVA_QWT_ROOT}/src"
    # 只给 Qwt 自己：它的 .cpp 之间互相 include 用的是 "qwt_xxx.h"，不需要额外前缀。
    PRIVATE "${DVA_QWT_ROOT}/src"
)

# Q_OBJECT 类散落在 src 里且没有 .moc include，必须开 AUTOMOC。
set_target_properties(dva_qwt PROPERTIES
    AUTOMOC ON
    OUTPUT_NAME qwt
    VERSION 6.3.0
    SOVERSION 6
    # Qwt 源码在 `/W4` 下有一堆 C4244/C4267；它不归我们修，也不该让产品构建红。
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL"
)

target_link_libraries(dva_qwt
    PUBLIC Qt5::Core Qt5::Gui Qt5::Widgets
    PRIVATE Qt5::PrintSupport Qt5::Svg Qt5::OpenGL Qt5::Concurrent
)

# 告警：与 SQLite 同理，第三方源码不参与本项目的 /W4 + /WX 纪律。
if(MSVC)
    target_compile_options(dva_qwt PRIVATE /W0)
else()
    target_compile_options(dva_qwt PRIVATE -w)
endif()
