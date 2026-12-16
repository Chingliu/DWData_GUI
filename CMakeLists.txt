# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# DVA 产品工程顶层构建（T-ENG-009 / T-ENG-011）。
#
# 与 dva/p0/ 的关系：P0 是验证工程（证据件），它的目录形态不是产品模板。
# 默认**不**构建 P0——需要时显式 -DDVA_BUILD_P0=ON，并且要另外提供
# Qt/Qwt/m2c 路径（见 p0/CMakeLists.txt 的 CACHE 变量）。
#
# CMake 版本下限是 3.16（麒麟 apt 里是 3.16.3），因此：
#   * 不用 CMakePresets.json（3.19+）——用 tools/build_clean.sh 达到同样效果；
#   * 不用 add_compile_definitions（3.12 可用，但这里统一走 dva::compile_options）；
#   * 不用 target_link_options 的 SHELL: 前缀语法之外的 3.13+ 特性。
# 加新命令前先确认 3.16 是否支持，否则麒麟上会静默失败。

cmake_minimum_required(VERSION 3.16)
# `C` 必须显式启用：P7 引入的 SQLite 是 amalgamation（`sqlite3.c`）。
# 只声明 CXX 时，`add_library(dva_sqlite STATIC sqlite3.c)` 在 Linux 上直接报
# "Cannot determine link language"——Windows 的 MSBuild 恰好能推出来，
# 所以这个错只在麒麟上出现（A1-9 抓到的第一件事）。
project(dva LANGUAGES C CXX VERSION 0.1.0)

# 所有静态库/目标文件都按 PIC 编。理由：plugins 下是**共享库**，而它们链接的是
# 静态库（dva::json、m2c、platform 的一部分）。静态库不带 -fPIC 时，Linux 链接期报
#   relocation R_X86_64_PC32 against ... can not be used when making a shared object
# 麒麟 2026-10-27 实测：先只给 m2c 与 engine.m2c 的 objs 加 PIC，下一次链接换成
# dva::json 报同样的错——**逐个 target 列清单必然漂移**，所以改成全局。
# x86-64 上 PIC 的运行时代价可忽略；MSVC 没有这个概念，设置无副作用。
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

include(DvaOptions)
# 运行时清单（`bin/<cfg>/{ops,config,plugins}`）：必须在任何 `add_subdirectory`
# 之前建出来——`apps/dva` 与各插件都会 `add_dependencies` 到它（见
# `cmake/DvaOptions.cmake`）。这里只建目标，内容由 POST_BUILD 之外的
# custom target 在每个配置下摆好。
dva_add_runtime_manifest()
# 内存检查的 configure 期接线，必须在 include(CTest) 之前把缓存变量钉住。
include(DvaMemcheck)

# ---------------------------------------------------------------- Dewesoft 运行时定位
#
# `io.dxd` 插件运行期 dlopen 厂商库（不参与链接）。查找顺序（sdk_binding.cpp）：
# 环境变量 DVA_DXD_SDK_PATH → 可执行文件同目录 → 系统路径。ctest 不继承 shell
# 环境（P3-S5 教训），所以测试统一由 `tests/CMakeLists.txt` 的 `DVA_DXD_SDK`
# 注入 ENVIRONMENT——这里只解决"那个变量的默认值从哪来"。
#
# vendored 目录 `third_party/dwdatareader-5.0.8/`（见其 README.dva.md）按平台放
# 官方 5.0.8 运行时；**二进制入库**（2026-11-07 起，再分发授权见 LICENSE-AUDIT.md），
# 所以全新 clone 就该有；但存在与否仍都要能活：
# 有 → 完整路径给 DVA_DWREADER_RUNTIME，配置期打 STATUS；没有 → 空串，
# 相关测试照旧因缺运行时跳过（返回 77），不假失败。
set(DVA_DWREADER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/dwdatareader-5.0.8")
if(WIN32)
    set(DVA_DWREADER_SUB "windows-x64")
    set(DVA_DWREADER_LIB_NAME "DWDataReaderLib64.dll")
else()
    set(DVA_DWREADER_SUB "linux-x64")
    set(DVA_DWREADER_LIB_NAME "DWDataReaderLib64.so")
endif()
if(EXISTS "${DVA_DWREADER_DIR}/${DVA_DWREADER_SUB}/${DVA_DWREADER_LIB_NAME}")
    set(DVA_DWREADER_RUNTIME
        "${DVA_DWREADER_DIR}/${DVA_DWREADER_SUB}/${DVA_DWREADER_LIB_NAME}")
else()
    set(DVA_DWREADER_RUNTIME "")
endif()
if(DVA_DWREADER_RUNTIME)
    message(STATUS "Dewesoft 运行时（vendored，随仓库）：${DVA_DWREADER_RUNTIME}")
else()
    message(STATUS "third_party/dwdatareader-5.0.8 没有厂商运行时 —— dxd 测试将跳过（放置方法见该目录 README.dva.md）")
endif()

option(DVA_BUILD_TESTS "构建产品测试" ON)
option(DVA_BUILD_P0 "构建 P0 验证工程（需要 Qt 5.14.2 / Qwt 6.3.0 / m2c）" OFF)
# 只验证外部依赖能不能找到，不构建任何 Qt/Qwt 目标。给 T-ENG-013/014/018 用：
# 换机器、换 Qt 版本后先跑这个，比等到链接阶段才发现省几小时。
option(DVA_DEPS_PROBE "只探测 Qt/Qwt 是否可达（不构建界面目标）" OFF)

# 报告：版本与工具链。CI 摘要从这里取，避免各 job 自己拼字符串。
message(STATUS "dva ${PROJECT_VERSION} | ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION} | ${CMAKE_BUILD_TYPE}")

# vendored 依赖：路径与版本只有 third_party/*.cmake 一个事实源。
include("${CMAKE_CURRENT_SOURCE_DIR}/third_party/spdlog.cmake")
include("${CMAKE_CURRENT_SOURCE_DIR}/third_party/nlohmann.cmake")
# P7-A1（T-STORE-015）：SQLite 是 amalgamation，独立 STATIC 目标，告警全关。
# 只有 store 层（与它的适配器）可以链接它——`arch_check` 通过 include 路径把关。
include("${CMAKE_CURRENT_SOURCE_DIR}/third_party/sqlite.cmake")

add_subdirectory(src/platform)
# json 层是叶子工具层（只依赖 std + third_party），bridge/platform/apps/plugins 可依赖它。
add_subdirectory(src/json)
# domain 必须在 bridge 之前：bridge 的 may_include 含 domain（依赖方向 domain <- bridge）。
add_subdirectory(src/domain)
# store（P7）：只依赖 domain + third_party/sqlite，不认识 application（DEV-039）。
# 放在 application 之前：将来 store 的仓库会用到 domain 类型，而 application 的端口
# 实现一律在 apps。
add_subdirectory(src/store)
# application（P5）在 bridge 之前：bridge 的 may_include 含 application；
# 反过来 application **不**能 include bridge（插件租约经端口注入，适配器在 apps）。
add_subdirectory(src/application)
add_subdirectory(src/bridge)
add_subdirectory(apps/dva)
# P3 的第一个产品插件。它只依赖 abi/std，不链接产品库。
add_subdirectory(plugins/io.dxd)
# C5：`.dvc` 容器只读插件（abi/std/json，零外部依赖）。
add_subdirectory(plugins/io.dvc)
# P4 的分析引擎插件（S2：三个元 op）。
add_subdirectory(plugins/engine.m2c)
# P4-S5：MATLAB 引擎（Windows 专属能力线，插件不链接 MCR）。
add_subdirectory(plugins/engine.matlab)
# S5 的 worker 进程：MCR 只在这里初始化（默认 --stub 形态，不需要 MCR）。
add_subdirectory(apps/mcr_worker)

# DEV-009 路线①：C++/CLI 桥（调用 MATLAB Compiler 生成的 .NET 组件）。
# 默认 OFF——它需要 plotAnalysis.dll 与 .NET Framework 引用程序集，不是每台机器都有。
option(DVA_WITH_DOTNET "编入 C++/CLI 桥（调用 MATLAB .NET 组件）" OFF)
set(DVA_MATLAB_ASSEMBLY_DIR "" CACHE PATH "plotAnalysis.dll 所在目录")
# watchdog 仅 Windows（内部对非 WIN32 直接 return）。
add_subdirectory(apps/dva-watchdog)
add_subdirectory(apps/dva-cli)
# DEV-012 两段式打开的第一段：一次性子进程只做 io.probe，用退出码判"会不会崩"。
add_subdirectory(apps/dxd_rehearsal)

# P6 的界面层（G8）。默认 OFF：CI 与没有 Qt/Qwt 的机器不构建它。
#
# 变量名沿用 DvaDependencies 的 **QWT_ROOT**（P6 设计 §2.1 写的是 QWT_PREFIX，
# 那是设计时的占位名；实现以既有约定为准，不新增第二个同义变量）。
option(DVA_BUILD_UI "构建 UI 层与 plot_probe（需要 Qt5 >= 5.14.2 + Qwt 6.3.0）" OFF)
# P9-S0：ElaWidgetTools 接入开关。默认跟随 DVA_BUILD_UI。
# 为什么单独一个开关：Ela 单独编译约 2.5 min（Debug/Release 各一份），
# 而 P6 的 UI 目标（dva::ui / plot_probe）**不依赖** Ela——GATE-P9-06 要求
# `dva_ui` 不链接 `dva::ela`，所以"只想跑 P6 门禁"的机器可以关掉它。
option(DVA_BUILD_SHELL "构建 Ela 壳层与 P9 探针（需要 DVA_BUILD_UI=ON）" ON)
if(DVA_BUILD_UI)
    include(DvaDependencies)
    dva_require_qt()
    dva_require_qwt()

    if(DVA_BUILD_SHELL)
        # 必须在 dva_require_qt() 之后（要用 Qt5_VERSION_MAJOR），且只在此处 include。
        include(DvaEla)
        dva_require_ela()
    endif()

    add_subdirectory(src/ui)

    if(DVA_BUILD_SHELL)
        # P9 壳层（设计 §2.6 的 dva_ui_shell）。必须在 src/ui 之后：它链 dva::ui。
        add_subdirectory(src/ui/shell)

        # `dva_pipeline_view` 的壳层依赖在这里补：它在 `apps/dva` 里创建，
        # 而本块比 `apps/dva` 晚，创建时 `dva::ui_shell` 还不存在。
        # 与下面 `dva` 的接壳同理——顺序问题用"后补链接"解决，不靠调整目录次序。
        # P7-B1/B2：口令哈希与本地会话。要 Qt（`QString` / `QMessageAuthenticationCode`）
        # 与 store（`users` 表），所以和无 Qt 的 `app_adapters` 分开——
        # 后者在 CI 的无头 job 里也要编。
        add_library(dva_p7_auth STATIC
            apps/dva/password_hash.cpp
            apps/dva/user_session.cpp
        )
        target_include_directories(dva_p7_auth PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/apps/dva)
        # 链 ui_shell 是为了它的**头**（`IUserSession` 定义在壳层，实现在 apps）——
        # 这正是设计 §10 的分工：壳层定接口，apps 定口令与库。
        target_link_libraries(dva_p7_auth PUBLIC dva::store dva::ui_shell Qt5::Core)
        dva_apply_compile_options(dva_p7_auth)
        add_library(dva::p7_auth ALIAS dva_p7_auth)

        # P7-A4（A4-7）：结果页的 SQLite 目录实现。**只在这里**定义——
        # 它同时要 Qt 与 store，而无 Qt 的构建（CI 无头 job）编不了它。
        add_library(dva_p7_catalog STATIC apps/dva/adapters/sqlite_result_catalog.cpp)
        target_include_directories(dva_p7_catalog PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/apps/dva)
        target_link_libraries(dva_p7_catalog PUBLIC
            dva::ui_shell dva::app_adapters dva::store Qt5::Widgets)
        dva_apply_compile_options(dva_p7_catalog)
        add_library(dva::p7_catalog ALIAS dva_p7_catalog)

        if(TARGET dva::pipeline_view)
            target_link_libraries(dva_pipeline_view PUBLIC dva::ui_shell)
            target_link_libraries(dva PRIVATE dva::pipeline_view)
        endif()

        # 主程序接壳：`apps/dva` 在本块**之前**已 add_subdirectory，所以这里补链接。
        # 用编译定义而不是"换一个 exe"：无壳构建（CI 的 Linux 无头 job）必须仍然
        # 编得出同一个 `dva` 目标，否则 CI 会因为"找不到 dva"而红在无关的地方。
        # offline_workflow 实现 ui 层的接口，所以它链 ui_shell；dva 再链两者。
        target_link_libraries(dva_offline_workflow PUBLIC dva::ui_shell)

        # 设置页适配器（T-UI-017）：实现 `ui::shell::ISettingsPanel`，所以它必须同时
        # 看见 ui_shell 的头与 app 的配置/引擎服务。单独成一个 target 而不是塞进
        # `dva_app_adapters`：后者在**不带 Qt 的构建里也要编**（CI 的 Linux 无头 job），
        # 加一个 include <QString> 的 .cpp 会逼所有构建都装 Qt。
        add_library(dva_settings_panel STATIC apps/dva/settings_panel_adapter.cpp)
        target_include_directories(dva_settings_panel PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/apps/dva)
        target_link_libraries(dva_settings_panel PUBLIC dva::app_adapters dva::ui_shell Qt5::Widgets)
        dva_apply_compile_options(dva_settings_panel)
        add_library(dva::settings_panel ALIAS dva_settings_panel)

        # 运行时窗口图标（标题栏 / 任务栏，麒麟侧没有 exe 资源这一层）。
        # 与 dva_plot_bridge 同款纪律：**用 `qt5_add_resources` 显式生成 qrc 源**，
        # 不靠 AUTORCC——CMake 3.16（麒麟）的 AUTOGEN 认不出 Qt 版本时会静默
        # 不生成 qrc_*.cpp，编译能过、运行时才看到"图标没了"。
        # 放在本块而不是 apps/dva：那里比 dva_require_qt() 早，Qt5 宏还不存在。
        qt5_add_resources(DVA_APP_ICON_RES
            "${CMAKE_CURRENT_SOURCE_DIR}/apps/dva/resources/dva.qrc")
        # 用 OBJECT 库绕一道，而不是把生成文件直接 `target_sources(dva ...)`：
        # `dva` 定义在 apps/dva（更早的目录作用域），而 qrc_*.cpp 是本目录的
        # 自定义命令输出；cmake_minimum_required=3.16 下 CMP0118 是 OLD，
        # GENERATED 属性不跨目录可见，直接加会报 "Cannot find source file"。
        # OBJECT 库在本目录创建（能看到 GENERATED），链接进 dva 时对象一定被
        # 带入——换成 STATIC 库反而会被链接器丢掉（没人引用 qrc 的初始化符号）。
        add_library(dva_app_icon OBJECT ${DVA_APP_ICON_RES})
        # 统一编译选项不能漏：这里是唯一一个没接 dva::compile_options 的产品
        # 目标，2026-11-06 加 /wd4819 时被 tools/check_msvc_utf8.py 抓到
        # （缺 /utf-8）。qrc_*.cpp 现在是纯 ASCII，但「今天没中文」不是理由——
        # 选项只有一份事实源，新增目标不该靠人记得接。
        dva_apply_compile_options(dva_app_icon)
        target_link_libraries(dva_app_icon PRIVATE Qt5::Core)
        target_link_libraries(dva PRIVATE dva_app_icon)

        target_link_libraries(dva PRIVATE dva::ui_shell dva::offline_workflow dva::settings_panel
            dva::p7_auth dva::p7_catalog dva::store
            Qt5::Widgets)
        target_compile_definitions(dva PRIVATE DVA_WITH_SHELL=1)
        dva_apply_origin_rpath(dva)
    endif()

    # G4 跨线程桥：**单独 target**（需要 moc）。不塞进 `dva_app_adapters`——
    # 那个库在不带 Qt 的构建里也要编，加了 Q_OBJECT 会逼所有构建都装 Qt。
    #
    # **用 `qt5_wrap_cpp` 显式 moc，不用 `AUTOMOC ON`**：
    # CMake 3.16（麒麟）的 AUTOGEN 认不出 Qt 版本，只打印一行警告
    #   `AUTOGEN: No valid Qt version found for target dva_plot_bridge. AUTOMOC disabled`
    # 然后**静默不生成 moc**；链接期才炸 `undefined reference to staticMetaObject`。
    # CMake 4.x（Windows）认得出来，于是这个坑"只在 Windows 上编"永远碰不到。
    # `qt5_wrap_cpp` 是 Qt5 自带的显式接口，两个平台走同一条路，不依赖版本嗅探。
    qt5_wrap_cpp(DVA_PLOT_BRIDGE_MOC apps/dva/adapters/PlotEventBridge.h)
    add_library(dva_plot_bridge STATIC
        apps/dva/adapters/PlotEventBridge.cpp
        apps/dva/adapters/PlotEventBridge.h
        ${DVA_PLOT_BRIDGE_MOC})
    add_library(dva::plot_bridge ALIAS dva_plot_bridge)
    target_include_directories(dva_plot_bridge PUBLIC ${CMAKE_SOURCE_DIR}/apps/dva)
    target_link_libraries(dva_plot_bridge PUBLIC dva::application Qt5::Core)
    dva_apply_compile_options(dva_plot_bridge)

    add_subdirectory(apps/plot_probe)
    # 3D 瀑布渲染探针：只在 qwtplot3d 存在时真正构建（子目录自己 return）。
    add_subdirectory(apps/plot3d_probe)
endif()

if(DVA_BUILD_TESTS)
    # include(CTest) 而不是裸 enable_testing()：只有它会生成 DartConfiguration.tcl，
    # 而 `ctest -T memcheck`（夜间 Valgrind）从那个文件读 MemoryCheckCommand。
    # BUILD_TESTING 由 DVA_BUILD_TESTS 接管，避免两个开关互相打架。
    set(BUILD_TESTING ON CACHE BOOL "由 DVA_BUILD_TESTS 接管" FORCE)
    include(CTest)
    add_subdirectory(tests)
endif()

if(DVA_BUILD_P0)
    # P0 的 CMakeLists 自带 CACHE 变量；这里只负责把它接进来，不复制它的任何内容。
    add_subdirectory(p0)
endif()

if(DVA_DEPS_PROBE)
    include(DvaDependencies)
    dva_require_qt()
    dva_require_qwt()
    message(STATUS "dva deps probe OK（未构建任何 Qt/Qwt 目标）")
endif()

