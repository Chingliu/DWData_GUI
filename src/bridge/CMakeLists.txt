# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# bridge 层：dlopen 插件、ABI 协商、（后续）invoke 翻译。
# 本层是全仓库唯一允许 dlopen/LoadLibrary 的地方（DVA-OWN-001 §3）。

add_library(dva_bridge STATIC
    PluginHost.cpp
    Manifest.cpp
    Catalog.cpp
    Call.cpp
    Capability.cpp
    Value.cpp
    OpCatalog.cpp
)
add_library(dva::bridge ALIAS dva_bridge)

target_include_directories(dva_bridge PUBLIC "${PROJECT_SOURCE_DIR}/include")

# 头文件不暴露 platform，实现里用 dva::log —— PRIVATE。
target_link_libraries(dva_bridge PRIVATE dva::platform dva::json)

# POSIX 侧 dlopen/dlsym 需要 libdl（MSVC 侧是 LoadLibrary，不需要）。
if(NOT WIN32)
    target_link_libraries(dva_bridge PRIVATE ${CMAKE_DL_LIBS})
endif()

dva_apply_compile_options(dva_bridge)
