# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# spdlog 的 CMake 接口目标。P1 的骨架 CMakeLists 直接 include 本文件即可，
# 不要在别处再写一遍 include 路径——版本与路径只能有一个事实源。
#
#   include(${CMAKE_SOURCE_DIR}/dva/third_party/spdlog.cmake)
#   target_link_libraries(dva_platform PRIVATE dva::spdlog)
#
# 头文件模式：不定义 SPDLOG_COMPILED_LIB，因此不需要编译任何 spdlog 源文件。

if(TARGET dva::spdlog)
    return()
endif()

set(DVA_SPDLOG_ROOT "${CMAKE_CURRENT_LIST_DIR}/spdlog-1.17.0")

if(NOT EXISTS "${DVA_SPDLOG_ROOT}/include/spdlog/spdlog.h")
    message(FATAL_ERROR
        "找不到 vendored spdlog：${DVA_SPDLOG_ROOT}/include/spdlog/spdlog.h\n"
        "检查 dva/third_party/spdlog-1.17.0 是否完整（见同目录 README.dva.md）。")
endif()

add_library(dva_spdlog INTERFACE)
add_library(dva::spdlog ALIAS dva_spdlog)

target_include_directories(dva_spdlog INTERFACE "${DVA_SPDLOG_ROOT}/include")
# SYSTEM 对所有编译器生效：vendored 依赖的告警不归我们修，而 -Werror 打开时
# 第三方头文件的一条告警就能让产品构建失败（MSVC 与 GCC 都一样）。
# 只对 MSVC 做这件事是个陷阱——GCC 侧 -Werror 更容易被 spdlog 的第三方告警打断。
target_include_directories(dva_spdlog SYSTEM INTERFACE "${DVA_SPDLOG_ROOT}/include")

# spdlog 的异步 logger 用 std::thread；GCC 下 pthread_create 不在默认链接集里，
# 必须在**接口目标**上传递 Threads::Threads，否则每个消费者都要自己记得加 -pthread。
# 这个缺陷在 Windows 上完全看不出来（MSVC 没有独立的 pthread 库）——
# 2026-10-23 在麒麟 GCC 9.3 上第一次跑探针就撞上：undefined reference to `pthread_create'。
find_package(Threads REQUIRED)
target_link_libraries(dva_spdlog INTERFACE Threads::Threads)

# 注意：spdlog 内部用 `#if defined(X)` 判断这些宏，**不能定义为 0**——
# 定义成 0 等价于开启。所以这里不定义，只说明"必须保持未定义"：
#   SPDLOG_FMT_EXTERNAL     → 未定义 = 用捆绑的 fmt 12.1.0（我们不要外部 fmt）
#   SPDLOG_NO_ATOMIC_LEVELS → 未定义 = 允许运行时改级别（diag 通道依赖它）
#   SPDLOG_COMPILED_LIB     → 未定义 = 头文件模式，不需要编译 spdlog 的 .cpp

# 编译期级别裁剪**不在接口层定义** `SPDLOG_ACTIVE_LEVEL`：
# 一旦接口目标定义它，任何想在自己文件里收窄级别的源文件都会撞上 C4005（宏重定义），
# 而"编译期裁剪"和"运行时可调级别（diag 通道）"是互相冲突的两种需求——
# 本项目选后者：接口层不定义，spdlog 默认即 INFO；需要更细的级别用
# `dva::log` facade 的运行时接口（`spdlog::set_level`），不要靠宏。
# 若某个 target 确实要编译期裁掉 trace/debug，在**该 target** 上自行定义，
# 并且不许与任何源文件内的定义重复。

# 注意：SYSTEM 降级已在上面统一做（见 target_include_directories SYSTEM），
# 这里不再按编译器重复——重复写两遍正是"两份事实源"的开端。
