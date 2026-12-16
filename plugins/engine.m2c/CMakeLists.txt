# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# engine.m2c 插件（P4-S2 骨架：三个元 op；分析算子从 S3 起接 m2c）。
#
# 依赖纪律：只允许 abi / std / json（dependency-rules.json 的 plugins 层规则）。
# 不链接 dva::platform —— 插件不写日志，诊断走 error_buffer 与 diagnostics 输出。

# 目录原文在配置期嵌入（catalog_data.cpp.in -> catalog_generated.cpp）。
file(READ "${PROJECT_SOURCE_DIR}/ops/catalog.json" DVA_CATALOG_HEX HEX)
# 登记成 configure 依赖（2026-11-11）：`file(READ)` 只在 configure 期跑，不登记的话
# 改完 catalog.json 直接构建，编进二进制的是上一次 configure 的原文，而构建全绿。
# 同一个坑在 `apps/mcr_worker`（matlab-bindings.json）当场踩到过：改了 `scale`
# 但 worker 仍交弧度。详见 `src/store/CMakeLists.txt` 里 .sql 的同类说明。
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             "${PROJECT_SOURCE_DIR}/ops/catalog.json")
# 变成 0x7b,0x0a,... 的字节序列：绕开 MSVC 单字面量 64 KB 上限（C2026）。
string(REGEX REPLACE "(..)" "0x\\1," DVA_CATALOG_BYTES "${DVA_CATALOG_HEX}")
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/src/catalog_data.cpp.in"
    "${CMAKE_CURRENT_BINARY_DIR}/catalog_generated.cpp"
    @ONLY)

# 对象库：让"共享库"与"直接链接的测试"共用同一份目标文件，
# 避免测试为了 dlopen 而复制源码（那会变成两份实现）。
add_library(dva_engine_m2c_objs OBJECT
    src/module_entry.cpp
    src/analysis.cpp
    src/fft_backend.cpp
    src/dispatch.cpp
    src/diagnostics.cpp
    "${CMAKE_CURRENT_BINARY_DIR}/catalog_generated.cpp"
)

# 记账 JSON 走 dva::json facade（C-25）：插件层 may_include = abi/json/std/third_party。
target_link_libraries(dva_engine_m2c_objs PRIVATE dva::json)

target_include_directories(dva_engine_m2c_objs PUBLIC
    "${PROJECT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(dva_engine_m2c_objs PRIVATE DVA_ABI_BUILDING_PLUGIN)

# m2c 的引用方式：**路径变量，不 vendor**。理由：m2c 是独立交付物（自己的 LICENSE-AUDIT、
# 自己的 172 个金样），vendor 进 dva/third_party 会让同一份算法在仓库里出现两份。
# 未设置时插件仍可构建，但分析算子一律返回 UNSUPPORTED（诚实降级，不假装实现）。
#
# 默认值指向**仓库内**的 m2c 位置，不是空：2026-10-25 审查实测，默认空 + 三份 workflow
# 都没传 -DDVA_M2C_ROOT，导致干净 clone 构建出 DVA_ENGINE_WITH_M2C=0，
# `engine.meta` 直接 20 条 FAIL——本机之所以绿，是因为 CMakeCache 里存着手工传的绝对路径。
#
# **只在 MSVC 上默认打开**：m2c 的 172 条金样是 Windows 上的 MATLAB 产出，
# Linux 侧要等 S6 在麒麟实机跑通双平台数值探针（T-ANA-015）之后再把默认改成全平台。
# 在那之前，Linux CI 会得到 `engine.meta: SKIP`（ctest 显示 Skipped），
# 既不是假绿也不是假红。要提前打开就显式传 -DDVA_M2C_ROOT。
set(DVA_M2C_ROOT_DEFAULT "${PROJECT_SOURCE_DIR}/../matlab2cpp")
if(NOT MSVC OR NOT EXISTS "${DVA_M2C_ROOT_DEFAULT}/include/m2c/m2c.hpp")
    set(DVA_M2C_ROOT_DEFAULT "")
endif()
set(DVA_M2C_ROOT "${DVA_M2C_ROOT_DEFAULT}" CACHE PATH "m2c 源码根目录（含 include/m2c/m2c.hpp）")
if(DVA_M2C_ROOT AND EXISTS "${DVA_M2C_ROOT}/include/m2c/m2c.hpp")
    message(STATUS "engine.m2c: 链接 m2c（${DVA_M2C_ROOT}）")
    add_subdirectory("${DVA_M2C_ROOT}" "${CMAKE_CURRENT_BINARY_DIR}/m2c")
    # PIC 由顶层 CMakeLists 的 CMAKE_POSITION_INDEPENDENT_CODE 统一打开：
    # m2c 是 static 库，不带 -fPIC 时链进 .so 会报 R_X86_64_TPOFF32 / R_X86_64_PC32。
    target_link_libraries(dva_engine_m2c_objs PRIVATE m2c)
    target_compile_definitions(dva_engine_m2c_objs PRIVATE DVA_ENGINE_WITH_M2C=1)
    # 测试也要知道这个开关：没有 m2c 时分析算子一律 UNSUPPORTED，
    # 那时 engine.meta 应当 **SKIP**（ctest 显示 Skipped），不是 FAIL、也不是 PASS。
    set(DVA_ENGINE_WITH_M2C 1 CACHE INTERNAL "engine.m2c 是否链接了 m2c")
else()
    message(STATUS "engine.m2c: 未设置 DVA_M2C_ROOT —— 分析算子返回 UNSUPPORTED")
    target_compile_definitions(dva_engine_m2c_objs PRIVATE DVA_ENGINE_WITH_M2C=0)
    set(DVA_ENGINE_WITH_M2C 0 CACHE INTERNAL "engine.m2c 是否链接了 m2c")
endif()
dva_apply_compile_options(dva_engine_m2c_objs)

add_library(dva_engine_m2c SHARED $<TARGET_OBJECTS:dva_engine_m2c_objs>)
# $<TARGET_OBJECTS:> 不传递链接依赖：共享库也要显式 link m2c 与 json，否则 LNK2019。
target_link_libraries(dva_engine_m2c PRIVATE dva::json)
if(TARGET m2c)
    target_link_libraries(dva_engine_m2c PRIVATE m2c)
endif()
target_include_directories(dva_engine_m2c PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/src")

set_target_properties(dva_engine_m2c PROPERTIES
    WINDOWS_EXPORT_ALL_SYMBOLS OFF
    OUTPUT_NAME dva_engine_m2c
    PREFIX "")

# 导出面收口必须作用在**编译**代码的 target 上（这里是 objs），
# 只设在 SHARED 上等于没设——麒麟实测导出 961 个符号（见 DvaOptions.cmake）。
dva_apply_plugin_visibility(dva_engine_m2c_objs)
dva_apply_plugin_visibility(dva_engine_m2c)

dva_apply_compile_options(dva_engine_m2c)

# 产品布局：额外复制一份到 bin/<config>/plugins（见 DvaOptions.cmake 的说明）。
dva_copy_plugin_to_bin(dva_engine_m2c)
