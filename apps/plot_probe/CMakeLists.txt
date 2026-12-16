# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# P6-S0 探针：离屏出图 + 交互实测 + 字体/DPI 清单（设计 §11.1、§8.1）。
#
# 只由 DVA_BUILD_UI 引入（见顶层 CMakeLists）——默认 OFF，所以 CI 与
# 没有 Qt/Qwt 的机器不受影响。依赖由 cmake/DvaDependencies.cmake 统一提供
# （dva_require_qt / dva_require_qwt），这里不自己 find_package。

add_executable(plot_probe
    main.cpp
    qbin_loader.cpp      # 读旧算法（m2c）的参照数组
    engine_e2e.cpp       # T-VIEW-022：本仓引擎插件端到端
)

target_include_directories(plot_probe PRIVATE ${PROJECT_SOURCE_DIR}/src/ui)

target_link_libraries(plot_probe PRIVATE dva::ui dva::json dva::qwt dva::app_adapters dva::bridge
                      Qt5::Widgets Qt5::Gui Qt5::Core)

# plot_probe 落在 apps/plot_probe/<config>/，不在 bin/<config>/：qwt.dll 要显式部署。
dva_copy_qwt_runtime(plot_probe)

# Qwt 6.3.0 的 Windows 构建是 DLL；不定义 QWT_DLL 会链接到静态符号表。
if(WIN32)
    target_compile_definitions(plot_probe PRIVATE QWT_DLL)
endif()

# 探针要生成文件（PNG / JSON），给一个固定的输出目录，避免落到构建树根。
set_target_properties(plot_probe PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/probe")

dva_apply_compile_options(plot_probe)
