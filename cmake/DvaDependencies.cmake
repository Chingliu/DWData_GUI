# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# 外部依赖的版本下限与"找不到时怎么说清楚"（T-ENG-013 / 014 / 018）。
#
# 三条规则：
#   1. 版本下限在这里定义一次，业务 CMakeLists 不许自己写 find_package；
#   2. 找不到依赖时给**可执行的提示**（该传哪个 -D 变量），而不是让 find_package
#      自己吐一段"could not find Qt5"就完事——现场机器上照后者排错要半小时；
#   3. 平台产物不混用：Windows 用 msvc2017_64 那份，麒麟用 gcc_64 那份，
#      Qwt 与 Qt 版本绑定，换错组合是链接地狱（P0 已实测过一次）。

# ---------------------------------------------------------------- 版本下限
set(DVA_QT_MIN_VERSION 5.14.2)   # 双平台 API 下限：Windows 5.14.2 / 麒麟 5.15.2
set(DVA_QWT_VERSION 7.5.2)       # 分支 feat/qwt7-3d-waterfall：非官方 fork 快照，固定 commit

# ---------------------------------------------------------------- Qt
#
# **必须是 `macro`，不能是 `function`**（2026-10-29，麒麟 CMake 3.16 实测）：
# `find_package(Qt5)` 把 `QT_MOC_EXECUTABLE` / `Qt5Core_VERSION_STRING` 等变量
# 设在**当前作用域**。用 `function` 时它们在函数返回时就没了，于是调用方拿到的是空：
#
#   - `qt5_wrap_cpp()` 生成 `cd <dir> && @<params>`（moc 可执行文件部分是空的）
#     → `/bin/sh: 1: @..._parameters: not found`，退出码 127；
#   - `AUTOMOC` 打印 `AUTOGEN: No valid Qt version found for target ... AUTOMOC disabled`，
#     **只警告不中断**，链接期才炸 `undefined reference to staticMetaObject`。
#
# 这两个坑都只在 CMake 3.16（麒麟）露头：CMake 4.x 改从 `Qt5::Core` 的 imported
# target 属性取版本/moc 路径，所以"只在 Windows 上编"永远碰不到。
# `macro` 不建作用域，变量直接落在调用者（顶层）目录里，两个版本行为一致。
macro(dva_require_qt)
    # `Svg` / `OpenGL` / `Concurrent` 是**树内 Qwt** 要的（`qwt_plot_svgitem.cpp`、
    # `qwt_plot_opengl_canvas.cpp`、`qwt_polar_renderer.cpp`）。它们随 Qt 5.14.2 一起装，
    # 不额外增加部署负担——而少要一个，`target_link_libraries` 就会报
    # "links to Qt5::Svg but the target was not found"，错误点在 Qwt 的 CMake 里。
    find_package(Qt5 ${DVA_QT_MIN_VERSION} QUIET
                 COMPONENTS Core Gui Widgets PrintSupport Svg OpenGL Concurrent)
    if(NOT Qt5_FOUND)
        message(FATAL_ERROR
            "找不到 Qt5 >= ${DVA_QT_MIN_VERSION}。\n"
            "  Windows（VS2019 + Qt 5.14.2）：\n"
            "    -DQt5_DIR=C:/Qt/Qt5.14.2/5.14.2/msvc2017_64/lib/cmake/Qt5\n"
            "  麒麟 V10 SP1（gcc 9.3 + Qt 5.15.2）：\n"
            "    -DQt5_DIR=/opt/qt5.15.2/gcc_64/lib/cmake/Qt5\n"
            "版本下限定义在 dva/cmake/DvaDependencies.cmake，不要绕过它。")
    endif()
    message(STATUS "Qt ${Qt5_VERSION}（下限 ${DVA_QT_MIN_VERSION}）")
endmacro()

# ---------------------------------------------------------------- Qwt
# Qwt 6.3.0 不提供 CMake config package（随 Qt 版本分别构建），所以按
# 头文件 + 库文件查找，并生成 imported target，调用方只链接 dva::qwt。
function(dva_require_qwt)
    if(TARGET dva::qwt)
        return()
    endif()
    # **优先用仓库内的源码**。
    #
    # 分支 `feat/qwt7-3d-waterfall` 起同时收了两份源码，**7.5.2 优先**：
    #   * `third_party/qwt-7.5.2` + `qwt7.cmake` → 三 target（qwtcore/qwtplot/qwtplot3d）
    #   * `third_party/qwt-6.3.0` + `qwt.cmake`  → 单 target
    # 要回退到 6.3.0，删掉 `third_party/qwt-7.5.2/` 即可，不必改这里——
    # 这也是把判断写成"看目录在不在"而不是编译开关的原因（少一个要同步的状态）。
    #
    # 旧做法要求机器上先有一个为特定 Qt/编译器编好的安装前缀（`QWT_ROOT`），
    # 而它放在被 gitignore 的 `.workbuddy-ai/` 下——新克隆的仓库因此配不出 UI 构建。
    # 源码在树里之后，"能不能编"只取决于 Qt 是否装了。
    #
    # 保留下面的 `QWT_ROOT` 回退：麒麟上 Qwt 可能需要用发行版包或不同 Qt 版本编译，
    # 那时 `-DQWT_ROOT=...` 仍然可用，不必改 CMake。
    if(EXISTS "${PROJECT_SOURCE_DIR}/third_party/qwt-7.5.2/src/plot/qwt_plot.h")
        include("${PROJECT_SOURCE_DIR}/third_party/qwt7.cmake")
        message(STATUS "Qwt ${DVA_QWT_VERSION}（vendored 源码，third_party/qwt-7.5.2，三 target）")
        return()
    endif()
    if(EXISTS "${PROJECT_SOURCE_DIR}/third_party/qwt-6.3.0/src/qwt_plot.h")
        include("${PROJECT_SOURCE_DIR}/third_party/qwt.cmake")
        message(STATUS "Qwt ${DVA_QWT_VERSION}（vendored 源码，third_party/qwt-6.3.0）")
        return()
    endif()

    find_path(QWT_INCLUDE_DIR NAMES qwt_plot.h
              HINTS ${QWT_ROOT} ENV QWT_ROOT
              PATH_SUFFIXES include)
    find_library(QWT_LIBRARY NAMES qwt qwt-qt5
                 HINTS ${QWT_ROOT} ENV QWT_ROOT
                 PATH_SUFFIXES lib lib64)
    if(NOT QWT_INCLUDE_DIR OR NOT QWT_LIBRARY)
        message(FATAL_ERROR
            "找不到 Qwt ${DVA_QWT_VERSION}（QWT_ROOT=${QWT_ROOT}）。\n"
            "  仓库内本该有源码：third_party/qwt-6.3.0/src/qwt_plot.h。\n"
            "  **先检查它是不是被删了**（它随仓库走，正常情况下不需要 QWT_ROOT）。\n"
            "  确实要用外部安装时：-DQWT_ROOT=<Qwt 安装前缀>，例如麒麟上的发行版包。\n"
            "  Qwt 与 Qt 版本绑定，产物不可互换：换 Qt 就要换 Qwt。")
    endif()
    if(NOT TARGET dva::qwt)
        add_library(dva::qwt UNKNOWN IMPORTED)
        set_target_properties(dva::qwt PROPERTIES
            IMPORTED_LOCATION "${QWT_LIBRARY}"
            INTERFACE_INCLUDE_DIRECTORIES "${QWT_INCLUDE_DIR}")
    endif()
    message(STATUS "Qwt ${DVA_QWT_VERSION}（${QWT_LIBRARY}）")
endfunction()
