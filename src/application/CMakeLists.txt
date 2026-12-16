# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# application 层：P5 的应用服务、任务调度与可追溯结果（P5-S0-10…14）。
#
# 依赖纪律（dependency-rules.json）：application 只允许 include
# domain / application / store / std。
#   - 不 include bridge（插件租约）、json（catalog 原文）、platform（日志）：
#     这三样都通过 `include/dva/application/ports/` 的端口注入，适配器在 apps 层。
#   - 这条限制不是形式主义：P5 的 M5/M10/M12 分别需要 json/bridge/platform，
#     若放开，"应用层"就变成什么都依赖的万能层，arch_check 从此对它失效。

add_library(dva_application STATIC
    AnalysisService.cpp
    CacheKey.cpp
    BackendGate.cpp
    Archive.cpp
    Batch.cpp
    BatchCoordinator.cpp
    Comparison.cpp
    ComparisonCoordinator.cpp
    MonitorSession.cpp
    DirectoryProbe.cpp
    EventBus.cpp
    ExecutionBackend.cpp
    Feature.cpp
    FileAdmission.cpp
    Identity.cpp
    Ingestion.cpp
    IngestionService.cpp
    Journal.cpp
    Ledger.cpp
    Ports.cpp
    ProgressWatchdog.cpp
    Range.cpp
    Resource.cpp
    Result.cpp
    ResultAssembler.cpp
    RunRepository.cpp
    Scheduler.cpp
    SerialEngineFacade.cpp
    Shutdown.cpp
    ShutdownController.cpp
    TaskManager.cpp
    TaskStateMachine.cpp
)
add_library(dva::application ALIAS dva_application)

target_include_directories(dva_application PUBLIC "${PROJECT_SOURCE_DIR}/include")

# domain 是 PUBLIC：`ParamValue` / `ParameterSet` 出现在应用层的公开头里。
target_link_libraries(dva_application PUBLIC dva::domain)

# P5-S1 的编排层**自带线程**（EventBus 的单投递线程、Scheduler 的单派发器）。
# 用 std::thread 而不是平台线程：ADR-0018 v2 已确认 P2 没有任何回调/订阅设施可复用，
# 而 `platform` 不在 application 的 may_include 里。PUBLIC 是因为头文件里出现了
# `std::thread` 成员（`EventBus` / `Scheduler`），使用者必须同样链接线程库。
find_package(Threads REQUIRED)
target_link_libraries(dva_application PUBLIC Threads::Threads)

dva_apply_compile_options(dva_application)
