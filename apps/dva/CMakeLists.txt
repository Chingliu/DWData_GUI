# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# app 层：可执行入口与依赖装配（DVA-OWN-001 §3）。
# 不直接 dlopen（那是 bridge 的事），不包含业务规则——业务从 P3 才开始。

# 适配器：把 `application` 的端口落到 `bridge` / `platform` 的实现上。
#
# P5-S1 时它是 INTERFACE 库（只有 `LogDiagnosticsSink` 一个纯头适配器）。
# P5-S2 起它有了真正的翻译单元（`reader.cpp` 要调 `io.dxd`、`dvres_store.cpp`
# 要做文件格式），所以改成 STATIC：**"有没有 .cpp" 是判断一个适配器是否真的
# 存在的唯一硬指标**，纯头库 + 一个空 .cpp 的写法会让"接线完成"变成自欺。
add_library(dva_app_adapters STATIC
    adapters/dvres_store.cpp
    adapters/reader.cpp
    # T-UI-013 生产装配（规格：P9 详细设计 §8.7）。放这里的理由见两个头文件的
    # 头注释：它们要 include json / bridge，而 application 的白名单里没有这两层。
    adapters/op_catalog.cpp
    adapters/engine_facade.cpp
    # S2-I2：IFileQuery 的 session 域实现（规格 §8.5.1）
    adapters/file_query.cpp
    adapters/file_scan.cpp
    # P7-A2（T-STORE-020/021）：IResultStore 的 SQLite 实现。
    # 放这里的理由与 dvres_store 相同：要同时看见 application 的结果契约、
    # store 的仓库与 dva::json 门面（DEV-039 / C-25）。
    adapters/sqlite_result_store.cpp
    # P7-A3：run 历史（只读端口）与持久化 id（IRunIdSource / IResultIdSource）。
    adapters/sqlite_run_history.cpp
    adapters/sqlite_id_source.cpp
    # P7-A4：结果清单与趋势查询（IResultQuery）。
    adapters/sqlite_result_query.cpp
    # 结果明细的特征序列查询（feature_points + 旧行载荷兜底）
    adapters/sqlite_feature_query.cpp
    adapters/sqlite_file_query.cpp
    # P7-A2.5-2（T-STORE-037）：结果库的打开 → 迁移 → 恢复 → 装配。
    # 放 app 层：它要同时看见 store 的 Database 与四个适配器，而 store 层
    # 不能 include application（DEV-039）。
    store_bootstrap.cpp
    # 试验项目上下文持久化（设计 §7）：ITestItemContextSink 的 SQLite 实现。
    adapters/test_item_context_store.cpp
    # 统计卡的持久域（IDailyStatsSource）：按自然日聚合 source_occurrences。
    # 事故 2026-11-06：重启后"今日发现"显示 0——因为此前只读内存计数器。
    adapters/sqlite_daily_stats.cpp
    # 最近文件表的持久域（IRecentFilesSource）：同一时间窗的**明细**。
    # 与统计卡同一次事故的两面——卡上有"今日 12"，表里却只有本次运行的 1 行。
    adapters/sqlite_recent_files.cpp
    # P7-A5（T-STORE-025）：备份/恢复 = 库 + 载荷 + manifest。
    # 放 app 层：manifest 是 JSON，而 store 层只许 include domain/store/third_party/std
    # （C-25 只允许 src/json/Json.cpp 引 nlohmann，其余走 dva::json 门面）。
    adapters/backup_service.cpp
    # 绑定表解析器：**探针与 dva.exe 共用一份**（原先在 apps/plot_probe 里私有，
    # 导致离线页只能写死一条 binding——复制一份必然漂移）。
    plot_bindings.cpp
    # S3（T-UI-016/020）：配置服务、引擎路由、能力探测、设置页适配器。
    # 放 app 层的理由同 op_catalog/engine_facade：都要 include json 与 bridge。
    settings.cpp
    engine_router.cpp
    engine_capabilities.cpp
    # S3：结果历史索引（扫 `.dvres` 目录重建，不做第二份清单）。
    result_index.cpp
    # S2 批量：EventBus 终态 → BatchCoordinator。没有它批次永远停在 kRunning
    # （协调器不拥有子任务生命周期，终态必须由外部喂）。
    adapters/batch_terminal_pump.cpp
)
target_include_directories(dva_app_adapters PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
# bridge 是 PUBLIC：`reader.h` 的成员里有 `bridge::plugin_ref`，
# 使用者（测试、main）必须能看到同一个定义，否则 ODR 会把两个 plugin_ref 当成两种类型。
target_link_libraries(dva_app_adapters PUBLIC
    dva::application dva::platform dva::bridge
    # P7：结果落库要 json（列里存的是 JSON 文本）与 store（SQLite 仓库）。
    dva::json dva::store)
add_library(dva::app_adapters ALIAS dva_app_adapters)
dva_apply_compile_options(dva_app_adapters)

# 离线闭环的工作流（S4a-I3）：实现 `ui::shell::IOfflineWorkflow`，
# 要碰 adapters + application 服务，所以只能放 app 层。
#
# **只在 UI 构建里存在**：offline_workflow.cpp 用 QString/QStringLiteral，
# 头还 include 了 `src/ui/shell/OfflineWorkflow.h`——无头构建（CI 的 Linux job，
# 无 Qt）既找不到那个头，也编译不了 QString。它的全部消费者（`dva` 可执行文件、
# `dva_p9_offline_flow`、`dva_mcr_e2e`）本来就在 UI 门内，无头构建没人引用它。
# 2026-11-02 实测：不设门时 CI 的 gcc:9.3 job 在这里红三天
# （`fatal error: OfflineWorkflow.h: No such file or directory`）。
if(NOT DEFINED DVA_BUILD_UI)
    set(DVA_BUILD_UI OFF)
endif()

if(DVA_BUILD_UI)
    add_library(dva_offline_workflow STATIC
        offline_workflow.cpp
    )
    target_include_directories(dva_offline_workflow
        PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
        # `display/DisplaySampler.h`（T-UI-022 的 source_series 降采样）：include 根
        # `src/ui` 是 dva_ui 的私有目录；app 层 may_include ui，放 PRIVATE。
        PRIVATE ${PROJECT_SOURCE_DIR}/src/ui
    )
    # T-UI-022：`ui::sample` 在 dva::ui 里（PUBLIC 传递 Qt/Qwt 给消费者）。
    target_link_libraries(dva_offline_workflow PUBLIC dva::ui)
    add_library(dva::offline_workflow ALIAS dva_offline_workflow)
    dva_apply_compile_options(dva_offline_workflow)
endif()

# 采集流水线的装配（S1）：M1 监控 → M2 准入 → M4 复制 → M3 解析。
# 单独成库是为了让 `tests/p9/pipeline_host_test.cpp` 能链接它而不带 `main()`。
# `channel_preview_store`（T-UI-021）是纯 std：快照存储必须留在 Qt-free 侧，
# 捕获函数（要 `ui::sample`）在 UI 门内的 `dva_pipeline_view`，由 main 注入。
add_library(dva_pipeline_host STATIC
    pipeline_host.cpp
    channel_preview_store.cpp
)
target_include_directories(dva_pipeline_host PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
# dva::platform：预览捕获的日志走 `dva::log` facade（工程基线 §17.3）。
target_link_libraries(dva_pipeline_host PUBLIC dva::application dva::domain dva::platform)
add_library(dva::pipeline_host ALIAS dva_pipeline_host)
dva_apply_compile_options(dva_pipeline_host)

# `PipelineRunner`（S2 执行器）：把 `ExecutionTask` 变成一次真实算子调用 + 可追溯结果。
#
# **单独成库的理由**：它只依赖 application（不碰 Qt）。原先它和 `pipeline_view.cpp`
# 编在同一个库里，于是任何要用执行器的用例都被迫链接 `ui_shell`（Qwt/Ela），
# 而"在线批量"的用例本来与界面无关。库边界按依赖画，不按文件个数画。
add_library(dva_pipeline_runner STATIC
    pipeline_runner.cpp
)
target_include_directories(dva_pipeline_runner PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(dva_pipeline_runner PUBLIC
    dva::app_adapters
    dva::application
    dva::domain
)
add_library(dva::pipeline_runner ALIAS dva_pipeline_runner)
dva_apply_compile_options(dva_pipeline_runner)

# `IPipeline` 的生产实现（S1）：只做"POD 快照 → 页面结构"的翻译。
# 单独成库是因为它依赖 `ui_shell`（要 QString），而 `pipeline_host` 不依赖 Qt。
#
# `adapters/batch_query.cpp` 也在这里：它把 `BatchCoordinator` 的 outcome 翻成
# `ui::shell::IBatchQuery` 的页面结构（要 QString），与 `pipeline_view.cpp`
# 同一类工作。放进 `dva_app_adapters` 会让那个库反向依赖 `ui_shell` 的头。
# 只在 UI 构建里存在：三个源文件都要 QString。
#
# `DVA_BUILD_UI` 的 option() 声明在顶层**本目录之后**，命令行没传时这里读不到，
# 所以补一次默认值（与顶层 option 的默认一致：OFF）。不补的话 `if(DVA_BUILD_UI)`
# 在没传参时恒假，UI 构建会静默少一个库。
if(NOT DEFINED DVA_BUILD_UI)
    set(DVA_BUILD_UI OFF)
endif()

if(DVA_BUILD_UI)
    add_library(dva_pipeline_view STATIC
        pipeline_view.cpp
        # T-UI-021：预览捕获（要 `ui::sample`，所以在这边而不在 pipeline_host）。
        channel_preview.cpp
        adapters/batch_query.cpp
        adapters/result_catalog.cpp
    )
    target_include_directories(dva_pipeline_view
        PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
        # `display/DisplaySampler.h` 的 include 根（`src/ui`）是 dva_ui 的私有目录，
        # 捕获函数要用它——app 层 may_include ui（dependency-rules.json），放 PRIVATE。
        PRIVATE ${PROJECT_SOURCE_DIR}/src/ui
    )
    # **不在这里链 `dva::ui_shell`**：`src/ui/shell` 在顶层比本目录晚 add_subdirectory，
    # 此刻那个目标还不存在，写了就是 configure 期报 "target was not found"。
    # 由顶层 UI 块补链接（与 `dva` 自己的接壳方式一致）。
    target_link_libraries(dva_pipeline_view PUBLIC
        dva::pipeline_host
        dva::pipeline_runner
        dva::app_adapters
        # T-UI-021：`ui::sample`（DisplaySampler）在 dva::ui 里。
        dva::ui
    )
    add_library(dva::pipeline_view ALIAS dva_pipeline_view)
    dva_apply_compile_options(dva_pipeline_view)
endif()

add_executable(dva
    main.cpp
)

# Windows 可执行文件图标（Explorer / 快捷方式 / 任务栏 / Alt-Tab）。
#
# 用 configure_file 生成 .rc 而不是直接把仓库里的 .rc 加进源码：rc.exe 解析
# `ICON "dva.ico"` 时以它自己的 CWD（构建目录）为基准，写相对路径会找不到文件。
# 这里把绝对路径注入模板，且统一成正斜杠（CMake 的路径本来就是正斜杠）。
# Linux/无头构建不编 RC——Windows 资源脚本没有对应工具链。
if(WIN32)
    set(DVA_APP_ICON "${CMAKE_CURRENT_SOURCE_DIR}/resources/dva.ico")
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/resources/dva.rc.in"
                   "${CMAKE_CURRENT_BINARY_DIR}/dva.rc" @ONLY)
    target_sources(dva PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/dva.rc")
endif()

target_link_libraries(dva PRIVATE
    dva::bridge
    dva::platform
    dva::app_adapters
    dva::pipeline_host
)
# `dva::pipeline_view` 与 `dva::ui_shell` 由顶层 UI 块补链接：它们依赖的目标
# 在 `src/ui` 之后才存在，而本目录先被 add_subdirectory。

dva_apply_compile_options(dva)
dva_set_runtime_output(dva)

# 运行期清单（`ops/*.json`、`config/TestItems.ini`、`plugins/`）由 `dva_bin`
# 统一摆好，见 `cmake/DvaOptions.cmake` 的 `dva_add_runtime_manifest`。
#
# 为什么不再挂在 `dva` 的 POST_BUILD 上：那样**只构建 p9 用例或某个插件时
# 这些文件不会就位**，于是"配置缺失/插件缺失"在只跑测试的构建里必然出现，
# 看起来像产品缺陷（2026-11-07 实测：`build/_scratch` 只有 `bin/Release/plugins`，
# 没有 `ops/` 与 `config/`）。挂到独立目标后，谁需要完整的 `bin/<cfg>/`，
# 谁自己 `add_dependencies(... dva_bin)`。
add_dependencies(dva dva_bin)
