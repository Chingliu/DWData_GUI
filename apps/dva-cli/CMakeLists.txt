# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# dva-cli：现场诊断入口（T-ENG-051）。刻意不依赖 bridge/application——
# 现场工具越薄越可信，崩溃现场只信静态链接的最小依赖。

add_executable(dva-cli
    main.cpp
)

target_link_libraries(dva-cli PRIVATE
    dva::platform
    # manifest 走 dva::json（宪法 C-25：禁手写转义，T-ENG-052）。
    dva::json
)

dva_apply_compile_options(dva-cli)
# 与 dva / dva_watchdog 一样落到 bin/<config>：现场工具通常整包拷贝，
# 三个可执行文件分在三层目录里会让"打包"变成手工活。
dva_set_runtime_output(dva-cli)
