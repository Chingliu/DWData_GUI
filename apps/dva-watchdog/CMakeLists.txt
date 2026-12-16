# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# dva-watchdog：外部兜底转储（T-ENG-050）。仅 Windows——Linux 的 core dump
# 归 systemd-coredump / core_pattern（Crash.h 头注释）。

if(NOT WIN32)
    return()
endif()

add_executable(dva_watchdog
    main.cpp
)

target_link_libraries(dva_watchdog PRIVATE
    dva::platform
)

dva_apply_compile_options(dva_watchdog)
# 与 dva.exe 同目录：宿主按"同目录兄弟"找它（见 DvaOptions 的 dva_set_runtime_output）。
dva_set_runtime_output(dva_watchdog)
