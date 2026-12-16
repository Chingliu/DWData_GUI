# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# P9 测试（S0：只有 GUI 探针）。
#
# 探针**不是** ctest 用例：它要建真窗口、点真按钮，在无桌面的 CI job 上要么 not_run
# 要么假绿。所以它由 `tools/p9_gates.py --only ela-build` 调用，退出码与输出行
# （`P9_ELA_PROBE_OK`）由门禁解释——与 P6 的 `plot_probe` 同一套口径。

# 需要 Qt5::Test（QTest::mouseClick）。DvaDependencies 只 find_package 了
# Core/Gui/Widgets/PrintSupport，这里单独要一个组件——**不能**改成全局
# find_package，那会把"只有测试要的依赖"变成"产品构建的依赖"。
find_package(Qt5 ${DVA_QT_MIN_VERSION} QUIET COMPONENTS Test)
if(NOT Qt5Test_FOUND)
    message(FATAL_ERROR
        "P9 探针需要 Qt5::Test（QTest 合成鼠标事件）。\n"
        "  Windows: C:/Qt/Qt5.14.2/5.14.2/msvc2017_64 自带 Qt5Test\n"
        "  麒麟: apt 包 qtbase5-dev 自带；若用自建 Qt，确认 -DFEATURE_testlib=ON")
endif()


# ---- p9 测试的运行期 PATH -------------------------------------------------
#
# 这些测试要加载 Qt / Qwt / Dewesoft 的 DLL。**不能靠调用方的 PATH**：
# CI 上没有人在 shell 里 export 过，症状是"找不到 Qt5Core.dll"，而那看起来
# 像"测试写错了"。这里在 configure 期把目录算出来写进 ctest 的 ENVIRONMENT。
#
# ENVIRONMENT 的每项是 `VAR=value`，值里的 `;` 必须转义成 `\;`，否则 CMake
# 会把它当成列表分隔符——转义错了的表现是 PATH 只剩第一段。
get_target_property(_p9_qt_core Qt5::Core IMPORTED_LOCATION_RELEASE)
if(NOT _p9_qt_core)
    get_target_property(_p9_qt_core Qt5::Core IMPORTED_LOCATION)
endif()
get_filename_component(_p9_qt_bin "${_p9_qt_core}" DIRECTORY)
set(_p9_path "${_p9_qt_bin}")
if(QWT_ROOT)
    list(APPEND _p9_path "${QWT_ROOT}/lib")
endif()
# Dewesoft 运行时（`DWDataReaderLib64.dll`）：`io.dxd` 插件靠它读文件。
# 两个来源：cache 变量 `DVA_DXD_SDK_DIR`，或环境变量 `DVA_DXD_SDK`（既有约定）。
# 都没有时**不猜**——测试会以"未找到 Dewesoft 运行时"失败，而那正是真实原因。
if(NOT DEFINED DVA_DXD_SDK_DIR AND DEFINED ENV{DVA_DXD_SDK})
    set(DVA_DXD_SDK_DIR "$ENV{DVA_DXD_SDK}")
endif()
# 2026-11-07 麒麟实测：上面两条在 Linux 上一条都命中不了——vendored 副本由上层
# 解析成**完整文件路径**（`DVA_DWREADER_RUNTIME`），而 Windows 上 DLL 就在 exe 旁边
# 所以不需要 PATH。Linux 的 `dlopen("DWDataReaderLib64.so")` 只按 soname 找，
# 不会去 `third_party/` 里翻，于是 p9 用例报"未找到 Dewesoft 运行时"。
# 这里补上 vendored 副本所在目录（`DVA_DXD_SDK_EFFECTIVE` 定义在 tests/CMakeLists.txt）。
if(DEFINED DVA_DXD_SDK_EFFECTIVE AND EXISTS "${DVA_DXD_SDK_EFFECTIVE}")
    get_filename_component(_p9_sdk_dir "${DVA_DXD_SDK_EFFECTIVE}" DIRECTORY)
    list(APPEND _p9_path "${_p9_sdk_dir}")
endif()
string(REPLACE ";" "\\;" _p9_path_escaped "${_p9_path}")
# **PATH 在 Linux 上对 `dlopen("DWDataReaderLib64.so")` 无效**：加载器只查
# `ld.so.cache` 与 `LD_LIBRARY_PATH`，PATH 是给 `exec` 找可执行文件用的。
# 插件自己认的是 `DVA_DXD_SDK_PATH`（完整路径优先，`sdk_binding.cpp:204`），
# 与 `tests/CMakeLists.txt` 给 dxd 用例注入的是同一个变量——这里也注入，
# 否则 p9 用例在麒麟上永远报"未找到 Dewesoft 运行时"（2026-11-07 实测）。
set(DVA_P9_TEST_ENV "PATH=${_p9_path_escaped};QT_QPA_PLATFORM=offscreen")
if(DEFINED DVA_DXD_SDK_EFFECTIVE AND EXISTS "${DVA_DXD_SDK_EFFECTIVE}")
    set(DVA_P9_TEST_ENV "${DVA_P9_TEST_ENV};DVA_DXD_SDK_PATH=${DVA_DXD_SDK_EFFECTIVE}")
endif()
message(STATUS "p9 测试 PATH=${_p9_path}")

# ---- 插件落点：一个宏，不再让每个用例各写一张候选表（DVA-BTL-001 B）----
#
# 六个 p9 用例原先各自维护 `{"build-p9/", "build/", "build-ui/"}` 这类候选表，
# 或用 `ifstream` 直接试 `build-p9/plugins/<name>/Release/*.dll`。换一棵构建
# 树（换目录名、或按 BTL-001 §1 改成 `build/<tree>/`）之后，这些路径集体失效，
# 而失败形态是打印 SKIP（断言"缺插件"）——看起来像"没构建"，不像路径错。
#
# 现在只由这里决定：`dva_copy_plugin_to_bin` 已经保证每个插件在
# `bin/$<CONFIG>/plugins/` 有一份，那就是产品布局。`$<TARGET_FILE_DIR:...>`
# 在生成期展开成**绝对路径**，所以用例不再依赖 CWD 与树名。
#
# 插件目标只在 DVA_BUILD_UI 块里被 add_subdirectory，而本目录也在那个块里
# （顶层 `if(DVA_BUILD_UI AND DVA_BUILD_SHELL)` → `add_subdirectory(tests/p9)`），
# 所以这里两个目标必然存在；仍然用 TARGET 判一下，让"漏了构建"变成配置期
# 可见的警告而不是编译期的一串未定义宏。
# 2026-11-07：这里原有一个 `DVA_P9_PLUGIN_DIR` 宏（构建树里的 `plugins/` 根）。
# 路径改由 `$<TARGET_FILE:...>` 注入之后它**没有任何调用点**了，而留着它会继续
# 诱导下一个人去拼 `<root>/<插件>/<cfg>/<dll>`——那正是这次集体 SKIP 的写法。
# 删掉比留一条"别这么用"的注释管用。

function(dva_p9_plugin_dir target)
    # `tests/plugin_paths.h` 在 `tests/` 根下（p7 与 p9 共用）。这里直接加 include
    # 路径，**不依赖** `dva_test_plugin_paths()` 顺带加的目录——那个函数在
    # `tests/CMakeLists.txt` 里定义，p9 的用例在 `include` 上只要少一条就报
    # "dva_test has not been declared"，而错误信息指向的地方离原因很远。
    target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
    # **完整产物路径**：扩展名、`lib` 前缀、配置子目录全部由生成器决定。
    # 用例自己拼 "Release/" + ".dll" 只在 MSVC 上成立，麒麟上六条 p9 用例因此集体
    # SKIP（2026-11-07 实测）。见 `tests/plugin_paths.h`。
    dva_test_plugin_paths(${target})
    # 插件由 `dva_copy_plugin_to_bin` 落到 `bin/<cfg>/plugins/`；`dva_bin`
    # 保证"构建这个用例之前，bin/<cfg>/ 已经是完整的产品布局"。
    if(TARGET dva_bin)
        add_dependencies(${target} dva_bin)
    endif()
endfunction()

add_executable(dva_p9_ela_probe ela_probe/main.cpp)

# **链接 dva::ela 是这条探针的全部意义**：GATE-P9-06 要求 `dva_ui` 不链接 Ela，
# 而壳层要链接——探针就是"能链接、能跑"的最小证明（P9 详细设计 §3.5 第 1 条）。
target_link_libraries(dva_p9_ela_probe PRIVATE
    dva::ela
    Qt5::Widgets
    Qt5::Test
)
dva_apply_compile_options(dva_p9_ela_probe)
dva_apply_origin_rpath(dva_p9_ela_probe)
dva_set_runtime_output(dva_p9_ela_probe)

# ELA-FORK-SWAP-PLAN §4.2：换库特征化基线。先在当前 aae58f5 树上生成基线，
# 换库后用同一测试逐字段比对；16 张方法卡 PNG 也在这里落盘/比对。
add_executable(dva_p9_ela_compat ela_compat.cpp)
target_link_libraries(dva_p9_ela_compat PRIVATE
    dva::ela
    dva::ui_shell
    Qt5::Widgets
    Qt5::Test
)
set(_dva_ela_baseline "${CMAKE_CURRENT_SOURCE_DIR}/baseline/ela")
file(TO_CMAKE_PATH "${_dva_ela_baseline}" _dva_ela_baseline)
target_compile_definitions(dva_p9_ela_compat PRIVATE
    DVA_P9_ELA_BASELINE_DIR=${_dva_ela_baseline}
    DVA_ELA_HAS_FOLLOW_SYSTEM=${DVA_ELA_HAS_FOLLOW_SYSTEM}
)
dva_apply_compile_options(dva_p9_ela_compat)
dva_apply_origin_rpath(dva_p9_ela_compat)
dva_set_runtime_output(dva_p9_ela_compat)
add_test(NAME p9.ela_compat COMMAND dva_p9_ela_compat)
set_tests_properties(p9.ela_compat PROPERTIES
    LABELS "p9;interaction"
    ENVIRONMENT "${DVA_P9_TEST_ENV}")

# T-UI-013 契约测试（§8.7.5）：**只碰真目录与真插件**，不用 tests/p5 的 fake。
# 插件不在时打印 SKIP 并返回 2（not_run，不是 fail）。
add_executable(dva_p9_production_assembly production_assembly.cpp)
target_link_libraries(dva_p9_production_assembly PRIVATE
    dva::app_adapters
    dva::bridge
)
dva_apply_compile_options(dva_p9_production_assembly)
dva_p9_plugin_dir(dva_p9_production_assembly)
dva_set_runtime_output(dva_p9_production_assembly)
# 测试从仓库的 `dva/` 目录跑（读 ops/catalog.json 与 plugins/*.manifest.json）。
add_test(NAME p9.production_assembly COMMAND dva_p9_production_assembly)
set_tests_properties(p9.production_assembly PROPERTIES
    LABELS "p9;contract"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    ENVIRONMENT "${DVA_P9_TEST_ENV}")

# T-APP-043：矩阵输出的二维形状回填（生产同构链：真目录 + 真 m2c 插件 + 真调度）。
# 修复前 imf/freq/mag 的 dims 是一维 {written}（ExecutionBackend 从不回填），
# expand:"rows" 因此把 k×n 扁平矩阵当 1 条序列 → 离线分解图谱全部空白。
add_executable(dva_p9_decomp_matrix_dims decomp_matrix_dims.cpp)
target_link_libraries(dva_p9_decomp_matrix_dims PRIVATE
    dva::pipeline_runner
    dva::app_adapters
    dva::bridge
)
dva_apply_compile_options(dva_p9_decomp_matrix_dims)
dva_p9_plugin_dir(dva_p9_decomp_matrix_dims)
dva_set_runtime_output(dva_p9_decomp_matrix_dims)
add_test(NAME p9.decomp_matrix_dims COMMAND dva_p9_decomp_matrix_dims)
set_tests_properties(p9.decomp_matrix_dims PROPERTIES
    LABELS "p9;contract"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    ENVIRONMENT "${DVA_P9_TEST_ENV}")

# 主壳冒烟（P9-S1-PLAN 的 A2/A3/A4/A5）：断言状态变化，不是"没崩"。
# 只在 DVA_BUILD_SHELL 时存在——没建壳层的机器上这条测试不存在（不是失败）。
add_executable(dva_p9_shell_smoke shell_smoke.cpp)
target_link_libraries(dva_p9_shell_smoke PRIVATE
    dva::ui_shell
    Qt5::Widgets
    Qt5::Test
)
dva_apply_compile_options(dva_p9_shell_smoke)
dva_apply_origin_rpath(dva_p9_shell_smoke)
dva_set_runtime_output(dva_p9_shell_smoke)
add_test(NAME p9.shell_smoke COMMAND dva_p9_shell_smoke)
set_tests_properties(p9.shell_smoke PROPERTIES
    LABELS "p9;interaction"
    ENVIRONMENT "${DVA_P9_TEST_ENV}")

# SC-P9-01 的垂直切片（P9-S1-PLAN 的 I4）：真 .dxd → 生产装配 → 任务 → 结果 →
# PlotSpec → Qwt → PNG。缺样本/缺插件时返回 2（not_run，不是 fail）。
add_executable(dva_p9_vertical_slice vertical_slice.cpp)
target_link_libraries(dva_p9_vertical_slice PRIVATE
    dva::app_adapters
    dva::ui
    dva::qwt
    Qt5::Widgets
)
dva_apply_compile_options(dva_p9_vertical_slice)
dva_p9_plugin_dir(dva_p9_vertical_slice)
dva_apply_origin_rpath(dva_p9_vertical_slice)
dva_set_runtime_output(dva_p9_vertical_slice)
add_test(NAME p9.vertical_slice COMMAND dva_p9_vertical_slice)
set_tests_properties(p9.vertical_slice PROPERTIES
    LABELS "p9;acceptance"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    ENVIRONMENT "${DVA_P9_TEST_ENV}")

# IFileQuery 契约测试（S2-I1/I2，判据 A1 + A3）。不碰文件系统：端口契约与
# "目录能不能读"是两件事，混在一起会让失败原因不可分辨。
add_executable(dva_p9_file_query file_query_contract.cpp)
target_link_libraries(dva_p9_file_query PRIVATE dva::app_adapters)
dva_apply_compile_options(dva_p9_file_query)
dva_set_runtime_output(dva_p9_file_query)
add_test(NAME p9.file_query COMMAND dva_p9_file_query)
set_tests_properties(p9.file_query PROPERTIES LABELS "p9;contract")

# 真实目录扫描（S2-I2，判据 A2 + A3）：真文件进表 + 三态各一条。
add_executable(dva_p9_file_scan file_scan_test.cpp)
target_link_libraries(dva_p9_file_scan PRIVATE dva::app_adapters)
dva_apply_compile_options(dva_p9_file_scan)
dva_set_runtime_output(dva_p9_file_scan)
add_test(NAME p9.file_scan COMMAND dva_p9_file_scan)
set_tests_properties(p9.file_scan PROPERTIES
    LABELS "p9;contract"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")

# 离线闭环用例（S4a-I5，判据 A1…A7）：第一段用脚本化工作流验页面逻辑，
# 第二段用真装配验"选文件 → 提交 → 出图"。
add_executable(dva_p9_offline_flow offline_flow.cpp)
target_link_libraries(dva_p9_offline_flow PRIVATE
    dva::ui_shell
    dva::offline_workflow
    dva::pipeline_view
    dva::app_adapters
    Qt5::Widgets
    Qt5::Test
)
dva_apply_compile_options(dva_p9_offline_flow)
dva_p9_plugin_dir(dva_p9_offline_flow)
dva_apply_origin_rpath(dva_p9_offline_flow)
dva_set_runtime_output(dva_p9_offline_flow)
add_test(NAME p9.offline_flow COMMAND dva_p9_offline_flow)
set_tests_properties(p9.offline_flow PROPERTIES
    LABELS "p9;interaction"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    ENVIRONMENT "${DVA_P9_TEST_ENV}")

# S1 采集 + S2 在线批量（M1 监控 → M2 准入 → M4 复制 → M3 解析 → 批次 → 执行 → 释放）。
# 用假 reader / 假引擎：这条用例验的是**顺序、回写与收敛**，真 `.dxd` 的端到端在
# p5.scenario_s2。**链接 `dva::pipeline_runner` 而不是 `dva::pipeline_view`**：
# 执行器不需要 Qt，把它拖进 ui_shell 只会让这条用例多一份 DLL 依赖。
add_executable(dva_p9_pipeline_host pipeline_host_test.cpp)
target_link_libraries(dva_p9_pipeline_host PRIVATE
    dva::pipeline_host
    dva::pipeline_runner
    dva::app_adapters
    dva::application
    dva::domain
)
dva_apply_compile_options(dva_p9_pipeline_host)
dva_set_runtime_output(dva_p9_pipeline_host)
add_test(NAME p9.pipeline_host COMMAND dva_p9_pipeline_host)
# WORKING_DIRECTORY 是仓库根：用例要读 `ops/catalog.json`（组批次要目录）。
set_tests_properties(p9.pipeline_host PROPERTIES
    LABELS "p9;contract"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    TIMEOUT 180)

# "数据分析与对比"窗口 + 最近文件"在线分析"入口列（T-UI-022）。脚本化 workflow。
add_executable(dva_p9_analysis_compare_window analysis_compare_window.cpp)
target_link_libraries(dva_p9_analysis_compare_window PRIVATE
    dva::ui_shell
    Qt5::Widgets
)
dva_apply_compile_options(dva_p9_analysis_compare_window)
dva_apply_origin_rpath(dva_p9_analysis_compare_window)
dva_set_runtime_output(dva_p9_analysis_compare_window)
add_test(NAME p9.analysis_compare_window COMMAND dva_p9_analysis_compare_window)
set_tests_properties(p9.analysis_compare_window PROPERTIES
    LABELS "p9;interaction"
    ENVIRONMENT "${DVA_P9_TEST_ENV}")

# 「日志记录」页用例（LOG-DESIGN §7 / E-5）。审计（2026-11-05）指出该页此前
# **没有任何自动化用例**，E-5 整体 NOT_RUN。这条用例起真窗口，断言过滤矩阵、
# v1/v2 混排与损坏行呈现、20 万行分页，以及"读取不在 UI 线程"。
# 日志根目录由夹具经 `dva::log::init()` 给出，不依赖开发机上的真日志。
add_executable(dva_p9_log_viewer_page log_viewer_page.cpp)
target_link_libraries(dva_p9_log_viewer_page PRIVATE
    dva::ui_shell
    Qt5::Widgets
)
dva_apply_compile_options(dva_p9_log_viewer_page)
dva_apply_origin_rpath(dva_p9_log_viewer_page)
dva_set_runtime_output(dva_p9_log_viewer_page)
target_compile_definitions(dva_p9_log_viewer_page PRIVATE
    DVA_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}")
add_test(NAME p9.log_viewer_page COMMAND dva_p9_log_viewer_page)
set_tests_properties(p9.log_viewer_page PROPERTIES
    LABELS "p9;interaction"
    # 20 万行夹具在慢机器上要几十秒；给它明确的宽限而不是让它随机超时。
    TIMEOUT 300
    ENVIRONMENT "${DVA_P9_TEST_ENV}")

# IOfflineWorkflow 展示形态方法（T-UI-022）：真 m2c 引擎 + attach_parsed_run 合成数据，
# 不依赖 .dxd 样本。插件不在时 SKIP（not_run）。
add_executable(dva_p9_workflow_series workflow_series.cpp)
target_link_libraries(dva_p9_workflow_series PRIVATE
    dva::offline_workflow
    dva::pipeline_runner
    dva::app_adapters
    dva::application
    dva::domain
    Qt5::Widgets
)
dva_apply_compile_options(dva_p9_workflow_series)
dva_p9_plugin_dir(dva_p9_workflow_series)
dva_set_runtime_output(dva_p9_workflow_series)
add_test(NAME p9.workflow_series COMMAND dva_p9_workflow_series)
set_tests_properties(p9.workflow_series PROPERTIES
    LABELS "p9;contract"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    TIMEOUT 180)

# CurvePanelGrid（T-UI-022）：rows×cols Qwt 面板网格 + 轴控行。offscreen 控件用例。
add_executable(dva_p9_curve_panel_grid curve_panel_grid.cpp)
target_link_libraries(dva_p9_curve_panel_grid PRIVATE
    dva::ui
    Qt5::Widgets
)
dva_apply_compile_options(dva_p9_curve_panel_grid)
dva_apply_origin_rpath(dva_p9_curve_panel_grid)
dva_set_runtime_output(dva_p9_curve_panel_grid)
add_test(NAME p9.curve_panel_grid COMMAND dva_p9_curve_panel_grid)
set_tests_properties(p9.curve_panel_grid PROPERTIES
    LABELS "p9;interaction"
    ENVIRONMENT "${DVA_P9_TEST_ENV}")

# 通道曲线预览（T-UI-021）：解析完成当场捕获 → generation → 快照 → PipelineView 翻译。
# 假 reader 跑真流水线；runs/batches 全不装配（最严条件：ParsedRun 连仓库都不进）。
# 捕获函数在 `dva::pipeline_view`（要 `ui::sample`），所以链接它而不是 `pipeline_host`。
add_executable(dva_p9_channel_preview channel_preview_test.cpp)
target_link_libraries(dva_p9_channel_preview PRIVATE
    dva::pipeline_view
    dva::pipeline_host
    dva::app_adapters
    dva::application
    dva::domain
)
dva_apply_compile_options(dva_p9_channel_preview)
dva_set_runtime_output(dva_p9_channel_preview)
add_test(NAME p9.channel_preview COMMAND dva_p9_channel_preview)
set_tests_properties(p9.channel_preview PROPERTIES
    LABELS "p9;contract"
    ENVIRONMENT "${DVA_P9_TEST_ENV}"
    TIMEOUT 120)

# 通道曲线卡的页面行为（U1–U4）：脚本化 `IPipeline`，不碰插件与文件系统。
add_executable(dva_p9_channel_curves_ui channel_curves_ui.cpp)
target_link_libraries(dva_p9_channel_curves_ui PRIVATE
    dva::ui_shell
    Qt5::Widgets
)
dva_apply_compile_options(dva_p9_channel_curves_ui)
dva_apply_origin_rpath(dva_p9_channel_curves_ui)
dva_set_runtime_output(dva_p9_channel_curves_ui)
add_test(NAME p9.channel_curves_ui COMMAND dva_p9_channel_curves_ui)
set_tests_properties(p9.channel_curves_ui PROPERTIES
    LABELS "p9;interaction"
    ENVIRONMENT "${DVA_P9_TEST_ENV}")

# S2：执行器（任务 → 取样本 → 引擎 → 组装 → 结果）。假引擎，不绑插件。
add_executable(dva_p9_pipeline_runner pipeline_runner_test.cpp)
target_link_libraries(dva_p9_pipeline_runner PRIVATE
    dva::pipeline_view
    dva::app_adapters
    dva::application
    dva::domain
)
dva_apply_compile_options(dva_p9_pipeline_runner)
dva_set_runtime_output(dva_p9_pipeline_runner)
add_test(NAME p9.pipeline_runner COMMAND dva_p9_pipeline_runner)
set_tests_properties(p9.pipeline_runner PROPERTIES
    LABELS "p9;contract"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    TIMEOUT 120)

# S2：在线分析页的批次视图。脚本化 `IBatchQuery`，不碰插件与文件系统。
add_executable(dva_p9_online_batches online_batches.cpp)
target_link_libraries(dva_p9_online_batches PRIVATE
    dva::ui_shell
    Qt5::Widgets
)
dva_apply_compile_options(dva_p9_online_batches)
dva_apply_origin_rpath(dva_p9_online_batches)
dva_set_runtime_output(dva_p9_online_batches)
add_test(NAME p9.online_batches COMMAND dva_p9_online_batches)
set_tests_properties(p9.online_batches PROPERTIES
    LABELS "p9;interaction"
    ENVIRONMENT "${DVA_P9_TEST_ENV}")

# **用户路径**的端到端：源数据页点"启动监控" → 丢一个真 `.dxd` → 三个页面各自显示。
# 真端口 + 真页面（`PipelineView` / `BatchQueryAdapter` / `ResultCatalogAdapter`），
# 补的是"各页用例都绿、接到一起却空表"这道缝。
add_executable(dva_p9_gui_ingest gui_ingest.cpp)
target_link_libraries(dva_p9_gui_ingest PRIVATE
    dva::pipeline_host
    dva::pipeline_runner
    dva::pipeline_view
    dva::app_adapters
    dva::application
    dva::domain
    dva::ui_shell
    Qt5::Widgets
)
dva_apply_compile_options(dva_p9_gui_ingest)
dva_p9_plugin_dir(dva_p9_gui_ingest)
dva_apply_origin_rpath(dva_p9_gui_ingest)
dva_set_runtime_output(dva_p9_gui_ingest)
add_test(NAME p9.gui_ingest COMMAND dva_p9_gui_ingest)
set_tests_properties(p9.gui_ingest PROPERTIES
    LABELS "p9;interaction;data"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    ENVIRONMENT "${DVA_P9_TEST_ENV}"
    TIMEOUT 600)

# 源数据页的监控按钮（流水线的唯一入口）。装配好了不会自己启动——用户点这一下
# 才开始，而这一下之前没有任何用例覆盖。
add_executable(dva_p9_source_monitor source_monitor.cpp)
target_link_libraries(dva_p9_source_monitor PRIVATE
    dva::ui_shell
    Qt5::Widgets
)
dva_apply_compile_options(dva_p9_source_monitor)
dva_apply_origin_rpath(dva_p9_source_monitor)
dva_set_runtime_output(dva_p9_source_monitor)
add_test(NAME p9.source_monitor COMMAND dva_p9_source_monitor)
set_tests_properties(p9.source_monitor PROPERTIES
    LABELS "p9;interaction"
    ENVIRONMENT "${DVA_P9_TEST_ENV}")

# S3b：结果记录页。脚本化 `IResultCatalog`，不碰真实 `.dvres`（那由
# `p9.result_persistence` 覆盖）。
add_executable(dva_p9_result_detail result_detail.cpp)
target_link_libraries(dva_p9_result_detail PRIVATE
    dva::ui_shell
    dva::application
    Qt5::Widgets
)
dva_apply_compile_options(dva_p9_result_detail)
dva_apply_origin_rpath(dva_p9_result_detail)
dva_set_runtime_output(dva_p9_result_detail)

add_executable(dva_p9_results_page results_page.cpp)
target_link_libraries(dva_p9_results_page PRIVATE
    dva::ui_shell
    Qt5::Widgets
)
dva_apply_compile_options(dva_p9_results_page)
dva_apply_origin_rpath(dva_p9_results_page)
dva_set_runtime_output(dva_p9_results_page)
# P7-A4（A4-7 / DEV-035 关闭判据）：结果页的七维过滤条。
# 两段：① 脚本化目录验"控件 → 视图"；② 真实 SQLite 目录验"视图 → 数据"。
add_executable(dva_p9_results_filter results_filter.cpp)
target_link_libraries(dva_p9_results_filter PRIVATE
    dva::p7_catalog
    dva::ui_shell
    dva::store
    Qt5::Widgets
)
target_include_directories(dva_p9_results_filter PRIVATE ${CMAKE_SOURCE_DIR}/apps/dva)
dva_apply_compile_options(dva_p9_results_filter)
dva_apply_origin_rpath(dva_p9_results_filter)
dva_set_runtime_output(dva_p9_results_filter)
# P7-B3：用户卡（读 ElaInteractiveCard 的 Title/SubTitle）+ 改密入口。
add_executable(dva_p9_user_card user_card.cpp)
target_link_libraries(dva_p9_user_card PRIVATE
    dva::ui_shell
    dva::p7_auth
    Qt5::Widgets
)
target_include_directories(dva_p9_user_card PRIVATE ${CMAKE_SOURCE_DIR}/apps/dva)
dva_apply_compile_options(dva_p9_user_card)
dva_apply_origin_rpath(dva_p9_user_card)
dva_set_runtime_output(dva_p9_user_card)
add_test(NAME p7.user_card COMMAND dva_p9_user_card)
set_tests_properties(p7.user_card PROPERTIES
    LABELS "p9;interaction"
    ENVIRONMENT "${DVA_P9_TEST_ENV}")

# 系统设置页「数据接入」卡片：标题不带说明性括号 + 三个目录项改为「浏览…」按钮。
# 目录选择用 set_directory_picker() 注入脚本化实现，所以真点击也能在 offscreen 下断言。
add_executable(dva_p9_settings_data_card settings_data_card.cpp)
target_link_libraries(dva_p9_settings_data_card PRIVATE
    dva::ui_shell
    Qt5::Widgets
)
dva_apply_compile_options(dva_p9_settings_data_card)
dva_apply_origin_rpath(dva_p9_settings_data_card)
dva_set_runtime_output(dva_p9_settings_data_card)
add_test(NAME p9.settings_data_card COMMAND dva_p9_settings_data_card)
set_tests_properties(p9.settings_data_card PROPERTIES
    LABELS "p9;interaction"
    ENVIRONMENT "${DVA_P9_TEST_ENV}")

# 设置页「保存后需要重启」提示：改了要重启的项就弹框，热切换项不弹。
# 提示框用 set_restart_prompt() 注入脚本化实现（理由同上：模态框在 offscreen 下没法点）。
add_executable(dva_p9_settings_restart_prompt settings_restart_prompt.cpp)
target_link_libraries(dva_p9_settings_restart_prompt PRIVATE
    dva::ui_shell
    Qt5::Widgets
)
dva_apply_compile_options(dva_p9_settings_restart_prompt)
dva_apply_origin_rpath(dva_p9_settings_restart_prompt)
dva_set_runtime_output(dva_p9_settings_restart_prompt)
add_test(NAME p9.settings_restart_prompt COMMAND dva_p9_settings_restart_prompt)
set_tests_properties(p9.settings_restart_prompt PROPERTIES
    LABELS "p9;interaction"
    ENVIRONMENT "${DVA_P9_TEST_ENV}")

# 离线页「浏览文件…」的起始目录 = 设置页配置的「本地数据文件夹」（T-UI-023）。
# 文件选择用 set_file_picker() 注入脚本化实现（理由同 settings_data_card）。
add_executable(dva_p9_offline_browse_start_dir offline_browse_start_dir.cpp)
target_link_libraries(dva_p9_offline_browse_start_dir PRIVATE
    dva::ui_shell
    Qt5::Widgets
)
dva_apply_compile_options(dva_p9_offline_browse_start_dir)
dva_apply_origin_rpath(dva_p9_offline_browse_start_dir)
dva_set_runtime_output(dva_p9_offline_browse_start_dir)
add_test(NAME p9.offline_browse_start_dir COMMAND dva_p9_offline_browse_start_dir)
set_tests_properties(p9.offline_browse_start_dir PROPERTIES
    LABELS "p9;interaction"
    ENVIRONMENT "${DVA_P9_TEST_ENV}")

# P7-B1/B2：账号与登录门禁（PBKDF2 向量 / 种子 / 唯一性 / 节流 / 首登改密）。
add_executable(dva_p9_login_flow login_flow.cpp)
target_link_libraries(dva_p9_login_flow PRIVATE
    dva::p7_auth
    dva::ui_shell
    dva::store
    Qt5::Widgets
)
target_include_directories(dva_p9_login_flow PRIVATE ${CMAKE_SOURCE_DIR}/apps/dva)
dva_apply_compile_options(dva_p9_login_flow)
dva_apply_origin_rpath(dva_p9_login_flow)
dva_set_runtime_output(dva_p9_login_flow)
add_test(NAME p7.login_flow COMMAND dva_p9_login_flow)
set_tests_properties(p7.login_flow PROPERTIES
    LABELS "p9;interaction"
    ENVIRONMENT "${DVA_P9_TEST_ENV}")

add_test(NAME p9.results_filter COMMAND dva_p9_results_filter)
set_tests_properties(p9.results_filter PROPERTIES
    LABELS "p9;interaction"
    ENVIRONMENT "${DVA_P9_TEST_ENV}")

add_test(NAME p9.results_page COMMAND dva_p9_results_page)
set_tests_properties(p9.results_page PROPERTIES
    LABELS "p9;interaction"
    ENVIRONMENT "${DVA_P9_TEST_ENV}")

# 结果明细窗：特征点二次筛选 / 载荷直读标注 / 35 列透视。
add_test(NAME p9.result_detail COMMAND dva_p9_result_detail)
set_tests_properties(p9.result_detail PROPERTIES
    LABELS "p9;interaction"
    ENVIRONMENT "${DVA_P9_TEST_ENV}")

# 真 `.dxd` 走**完整流水线**（含批次）：SC-ING-06/07 的装配层证据 + R-1 耗时实测。
# 缺样本/缺插件时返回 2（not_run）。耗时长（109 MB 复制 + 60 项特征），
# 所以超时给足 600 s，并**不进** `p9_gates` 的默认门禁（在 nightly 或手动跑）。
add_executable(dva_p9_ingest_real_dxd ingest_real_dxd.cpp)
target_link_libraries(dva_p9_ingest_real_dxd PRIVATE
    dva::pipeline_host
    dva::pipeline_runner
    dva::app_adapters
    dva::application
    dva::domain
)
dva_apply_compile_options(dva_p9_ingest_real_dxd)
dva_p9_plugin_dir(dva_p9_ingest_real_dxd)
dva_set_runtime_output(dva_p9_ingest_real_dxd)
add_test(NAME p9.ingest_real_dxd COMMAND dva_p9_ingest_real_dxd)
# ENVIRONMENT 不能省：这条用例走两段式打开，`dva_dxd_rehearsal` 是**子进程**，
# 它按 `DVA_DXD_SDK_PATH` 找厂商库。不给环境时父进程能读到文件、子进程却报
# "未找到 Dewesoft 运行时"，看起来像插件坏了（2026-11-07 麒麟实测：唯一一条红）。
set_tests_properties(p9.ingest_real_dxd PROPERTIES
    LABELS "p9;acceptance;data"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    ENVIRONMENT "${DVA_P9_TEST_ENV}"
    TIMEOUT 600)

# S3：离线"提交后等终态"。40 次连续分析（> 队列容量 32），判据是
# "没有 queue_full" + "引擎恰好被调 40 次"（双重执行与不执行都会红）。
add_executable(dva_p9_offline_submit_wait offline_submit_wait.cpp)
target_link_libraries(dva_p9_offline_submit_wait PRIVATE
    dva::pipeline_view
    dva::app_adapters
    dva::application
    dva::domain
)
dva_apply_compile_options(dva_p9_offline_submit_wait)
dva_set_runtime_output(dva_p9_offline_submit_wait)
add_test(NAME p9.offline_submit_wait COMMAND dva_p9_offline_submit_wait)
set_tests_properties(p9.offline_submit_wait PROPERTIES
    LABELS "p9;contract"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    TIMEOUT 180)

# S3：结果落盘 + 历史索引。含中文目录（DEV-025 剩余项）与坏文件容错。
add_executable(dva_p9_result_persistence result_persistence.cpp)
target_link_libraries(dva_p9_result_persistence PRIVATE
    dva::app_adapters
    dva::application
    dva::domain
)
dva_apply_compile_options(dva_p9_result_persistence)
dva_set_runtime_output(dva_p9_result_persistence)
add_test(NAME p9.result_persistence COMMAND dva_p9_result_persistence)
set_tests_properties(p9.result_persistence PROPERTIES
    LABELS "p9;contract;persistence"
    TIMEOUT 120)

# LOG-W1 S3：真 `dva::log` facade + LogReader 解析 JSONL，验「日志里真的写了什么」。
# 与 p9.analysis_compare_window（脚本 workflow 验行为）互补：脚本不写日志，
# 光靠它断言日志必然假绿。日志目录专用、每次开跑前清空，不碰产品 logs/。
add_executable(dva_p9_analysis_window_log analysis_window_log.cpp)
target_link_libraries(dva_p9_analysis_window_log PRIVATE
    dva::ui_shell
    dva::platform
    Qt5::Widgets
)
dva_apply_compile_options(dva_p9_analysis_window_log)
dva_apply_origin_rpath(dva_p9_analysis_window_log)
dva_set_runtime_output(dva_p9_analysis_window_log)
target_compile_definitions(dva_p9_analysis_window_log PRIVATE
    DVA_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}")
add_test(NAME p9.analysis_window_log COMMAND dva_p9_analysis_window_log)
set_tests_properties(p9.analysis_window_log PROPERTIES
    LABELS "p9;interaction;log"
    TIMEOUT 180
    ENVIRONMENT "${DVA_P9_TEST_ENV}")
