# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# io.dvc 插件（C5）：`.dvc` 容器只读读取器。
#
# 依赖纪律：abi / std / json（dependency-rules.json 的 plugins 层允许 json）。
# **零外部库**——不链接 SDK、不链接 miniz，只解析一个 JSON 头 + 一次 seek。
# 这是全仓最容易做对的 io 插件：没有厂商运行时、没有二进制描述符协商。

add_library(dva_io_dvc SHARED
    src/io_dvc.cpp
)

target_include_directories(dva_io_dvc PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

# JSON 头解析走 dva::json 门面（宪法 C-25：不自研、不手写转义）。
target_link_libraries(dva_io_dvc PRIVATE dva::json)

set_target_properties(dva_io_dvc PROPERTIES
    WINDOWS_EXPORT_ALL_SYMBOLS OFF
    OUTPUT_NAME dva_io_dvc
)
dva_apply_plugin_visibility(dva_io_dvc)
dva_apply_compile_options(dva_io_dvc)

dva_copy_plugin_to_bin(dva_io_dvc)
