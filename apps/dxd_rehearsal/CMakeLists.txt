# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# dva_dxd_rehearsal：两段式打开的第一段（DEV-012）。
#
# 它是一个**只做一件事**的小程序：加载 io.dxd、调一次 io.probe、用退出码
# 回答"这个文件会不会把读取器打死"。宿主在进程内打开之前先跑它，
# 崩在它身上就等于崩在一个一次性进程里。
#
# 为什么不并进 dva-cli：命令行工具的参数面是用户面，加一个"内部用"的子命令
# 会让"用户能传的参数"和"内部契约"混在一起。独立目标也让它的依赖面最小
# （只需要 bridge），它崩了不会带走任何宿主状态。

add_executable(dva_dxd_rehearsal
    main.cpp
)

target_link_libraries(dva_dxd_rehearsal PRIVATE
    dva::bridge
    dva::platform
)

dva_apply_compile_options(dva_dxd_rehearsal)
# 与 dva.exe 同目录：宿主按"同目录兄弟"找它（platform::sibling_executable）。
dva_set_runtime_output(dva_dxd_rehearsal)
