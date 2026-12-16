# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# io.dxd 插件（P3-S3）
#
# 依赖纪律：只允许 abi / std（dependency-rules.json 的 plugins 层规则）。
# 不链接 dva::platform —— 插件的诊断走 error_buffer，不用宿主的日志设施
# （否则插件被卸载时日志句柄会悬垂）。
#
# **编译期完全不需要 SDK**：sdk_types.h 自己声明结构体与函数指针签名，
# 运行时才 dlopen。所以 CI 无 SDK 也能构建本插件（ADR-0007 的正面后果）。

add_library(dva_io_dxd SHARED
    src/io_dxd.cpp
    src/sdk_binding.cpp
)

target_include_directories(dva_io_dxd PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

set_target_properties(dva_io_dxd PROPERTIES
    WINDOWS_EXPORT_ALL_SYMBOLS OFF
    OUTPUT_NAME dva_io_dxd
)
# hidden 之下仍会漏模板实例化的 weak 符号（麒麟实测 5 个），
# 所以 ELF 侧由版本脚本兜底成白名单，见 cmake/plugin_exports.map。
dva_apply_plugin_visibility(dva_io_dxd)

# POSIX 侧 dlopen/dlsym 需要 libdl。
if(NOT WIN32)
    target_link_libraries(dva_io_dxd PRIVATE ${CMAKE_DL_LIBS})
endif()

dva_apply_compile_options(dva_io_dxd)

# 产品布局：额外复制一份到 bin/<config>/plugins（见 DvaOptions.cmake 的说明）。
dva_copy_plugin_to_bin(dva_io_dxd)
