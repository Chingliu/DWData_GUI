# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# platform 层（叶子依赖）：被所有层依赖，自己不依赖别人。
# P1-S2 只放"证明依赖接线正确"的最小内容；日志 facade 属 T-ENG-049。

add_library(dva_platform STATIC
    Crash.cpp
    Log.cpp
    LogEventCatalog.cpp
    LogReader.cpp
    LogProbe.cpp
    Process.cpp
    Version.cpp
)
add_library(dva::platform ALIAS dva_platform)

target_include_directories(dva_platform PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_compile_definitions(dva_platform PRIVATE
    DVA_VERSION_STRING="${PROJECT_VERSION}"
    DVA_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
    DVA_VERSION_MINOR=${PROJECT_VERSION_MINOR}
    DVA_VERSION_PATCH=${PROJECT_VERSION_PATCH}
)

# 构建标识（T-ENG-050）：配置期读 git。二进制、dump、bundle 的 manifest 都带它，
# "dump 与符号是否同一构建"靠它判定。找不到 git（现场源码包）降级为 unknown
# ——诚实降级，不编造。
find_package(Git QUIET)
set(DVA_BUILD_ID "unknown")
if(Git_FOUND)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" rev-parse --short=12 HEAD
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}/.."
        OUTPUT_VARIABLE _dva_git_sha
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
        RESULT_VARIABLE _dva_git_rc)
    if(_dva_git_rc EQUAL 0 AND _dva_git_sha)
        # dirty 状态不进 build id（它随每次保存变动，会让 id 不可比对）；
        # 源码是否干净由打包工具写进 manifest 的 git_sha 字段。
        set(DVA_BUILD_ID "g${_dva_git_sha}")
    endif()
endif()
target_compile_definitions(dva_platform PRIVATE DVA_BUILD_ID="${DVA_BUILD_ID}")
message(STATUS "dva build id: ${DVA_BUILD_ID}")

# spdlog 只在这里链接一次：业务模块不许直接 include spdlog，
# 统一走 dva::log facade（T-ENG-049）。
target_link_libraries(dva_platform PRIVATE dva::spdlog)
# 日志行由 `dva::json::Writer` 产出（宪法 C-25：禁手写转义）。
# 层规则里 platform 允许依赖 json（dependency-rules.json 的 platform.may_include），
# 所以这不是破例；反过来 json 不依赖 platform，没有环。
target_link_libraries(dva_platform PRIVATE dva::json)

# 崩溃转储（T-ENG-050）：MiniDumpWriteDump 在 dbghelp。
if(WIN32)
    target_link_libraries(dva_platform PRIVATE dbghelp)
endif()

dva_apply_compile_options(dva_platform)
