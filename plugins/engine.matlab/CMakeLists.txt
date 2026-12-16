# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# engine.matlab 插件（P4-S5 / T-MAT-001…003、007）。
#
# 依赖纪律：只允许 abi / json / std（dependency-rules.json 的 plugins 层）。
# **不链接 MCR**：MCR 只在 worker 进程里（设计 §8.1），插件只负责拉起进程与说话。
# 这样插件在没装 MCR 的机器上也能编译、加载、把"为什么用不了"说清楚。

# 与 engine.m2c 一样在配置期嵌入目录原文（同一份 catalog.json 生成，不是拷贝副本）。
# 为什么要嵌入：engine.matlab 的 `engine.catalog` 要按 worker 自报的能力**过滤目录**，
# 没有目录就只能返回一个猜的清单——"目录里声明过"不等于"MATLAB 能算"。
file(READ "${PROJECT_SOURCE_DIR}/ops/catalog.json" DVA_CATALOG_HEX HEX)
string(REGEX REPLACE "(..)" "0x\\1," DVA_CATALOG_BYTES "${DVA_CATALOG_HEX}")
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/src/catalog_data.cpp.in"
    "${CMAKE_CURRENT_BINARY_DIR}/catalog_generated.cpp"
    @ONLY)

add_library(dva_engine_matlab_objs OBJECT
    src/module_entry.cpp
    src/worker_protocol.cpp
    "${CMAKE_CURRENT_BINARY_DIR}/catalog_generated.cpp"
)

target_include_directories(dva_engine_matlab_objs PUBLIC
    "${PROJECT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(dva_engine_matlab_objs PRIVATE DVA_ABI_BUILDING_PLUGIN)
target_link_libraries(dva_engine_matlab_objs PRIVATE dva::json)
dva_apply_compile_options(dva_engine_matlab_objs)

add_library(dva_engine_matlab SHARED $<TARGET_OBJECTS:dva_engine_matlab_objs>)
target_link_libraries(dva_engine_matlab PRIVATE dva::json)
target_include_directories(dva_engine_matlab PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/src")
set_target_properties(dva_engine_matlab PROPERTIES
    WINDOWS_EXPORT_ALL_SYMBOLS OFF
    OUTPUT_NAME dva_engine_matlab
    PREFIX "")
# 与 engine.m2c 同理：可见性必须设在编译代码的 objs 上（麒麟实测漏了 21 个符号）。
dva_apply_plugin_visibility(dva_engine_matlab_objs)
dva_apply_plugin_visibility(dva_engine_matlab)
dva_apply_compile_options(dva_engine_matlab)

# 产品布局：额外复制一份到 bin/<config>/plugins（见 DvaOptions.cmake 的说明）。
dva_copy_plugin_to_bin(dva_engine_matlab)
