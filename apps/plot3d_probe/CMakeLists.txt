# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# 3D 瀑布渲染探针（分支 `feat/qwt7-3d-waterfall` 的评测件）。
#
# 只在 `dva::qwt3d` 存在时构建——没有 qwtplot3d 时 `kHeatmap` 仍是二维热力图，
# 这个探针也就没有可测的对象。
#
# 与 `plot_probe` 一样落 `probe/` 而不是 `bin/`：它是评测工具，不是产品可执行文件，
# 不该被 `tools/package.py` 收进可分发包（那里按 `dva_p6_/p7_/p9_` 前缀过滤，
# 这个前缀不在名单里，所以显式放 probe/ 更清楚）。

if(NOT TARGET dva::qwt3d)
    return()
endif()

add_executable(plot3d_probe main.cpp)

target_link_libraries(plot3d_probe PRIVATE
    dva::ui dva::domain dva::qwt3d
    Qt5::Widgets Qt5::Gui Qt5::Core)

# **故意不调 `dva_copy_qwt_runtime()`**：探针在 probe/ 下，一旦拷过一次 DLL，
# Windows 会优先从 exe 同目录加载它们；之后 qwt7 重建出的新 DLL 留在 bin/，
# 探针却一直加载 probe/ 里的旧副本。2026-11-24 为此白追了半天"3D 全白"——
# 真因是 probe/Release/qwtplot3d.dll 比 bin/Release 的那份早了一个小时。
# 这里靠 RPATH/LD_LIBRARY_PATH（Linux）或 PATH（Windows）指到 bin/<cfg>。
set_target_properties(plot3d_probe PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/probe")

dva_apply_compile_options(plot3d_probe)
