# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# mcr_worker：MATLAB 侧的执行进程（设计 §8.2 / T-MAT-012、T-MAT-015）。
#
# 与插件的分工：插件（dva_engine_matlab）不链接 MCR，只拉起本程序并用匿名管道说话；
# MCR 只在这个进程里初始化，崩了也只崩它（§8.1）。
#
# 协议实现**共用插件的 worker_protocol.cpp**：同一份代码、同一个版本，
# 不复制成两份——两端的帧格式一旦各写一遍，就一定会有一次对不上。
#
# 绑定表（`ops/matlab-bindings.json`）在配置期**嵌入**：它与 worker 是同一个交付物，
# 运行时再读文件会出现"换了 exe 没换 json"的版本错配。

# 绑定表 → C 数组（与 engine.m2c 嵌入 catalog.json 同一手法）
file(READ "${PROJECT_SOURCE_DIR}/ops/matlab-bindings.json" DVA_BINDINGS_HEX HEX)
# 登记成 configure 依赖（2026-11-11）。
#
# 上面是 configure 期的 `file(READ)` + `configure_file`，**不是**构建期规则。不登记
# 依赖的话，改完 json 直接 `cmake --build` 会重编 `bindings_generated.cpp` 吗？会——
# 但那一步用的是 `configure_file` 的**上一次**输出，因为重跑 `configure_file` 只在
# configure 期发生。实测（2026-11-11）：给 `plot.polar.phases` 加了 `"scale"`，
# 重建后 worker 交出的仍是 ±3.1416 弧度，而构建全绿、`git diff` 也显示 json 改了。
# 这类"改了没生效且不报错"只能靠 CMake 自己比时间戳来防。
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             "${PROJECT_SOURCE_DIR}/ops/matlab-bindings.json")
string(REGEX REPLACE "(..)" "0x\\1," DVA_BINDINGS_BYTES "${DVA_BINDINGS_HEX}")
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/bindings_data.cpp.in"
    "${CMAKE_CURRENT_BINARY_DIR}/bindings_generated.cpp"
    @ONLY)

add_executable(mcr_worker
    main.cpp
    "${CMAKE_CURRENT_BINARY_DIR}/bindings_generated.cpp"
    "${PROJECT_SOURCE_DIR}/plugins/engine.matlab/src/worker_protocol.cpp"
)

target_include_directories(mcr_worker PRIVATE
    "${PROJECT_SOURCE_DIR}/plugins/engine.matlab/src"
    "${CMAKE_CURRENT_SOURCE_DIR}")

# 绑定表用 dva::json 解析（C-25：只有 src/json/Json.cpp 可 include，其余走 facade）。
target_link_libraries(mcr_worker PRIVATE dva::json)

# 默认不链接 MCR（--stub 形态）：协议与生命周期测试要能在任何机器上跑，
# 不该为了跑 8 条协议测试先装 3.5 GB 运行时。
option(DVA_WITH_MCR "mcr_worker 链接 MATLAB Runtime（需要 MCR_ROOT）" OFF)
set(MCR_ROOT "" CACHE PATH "MATLAB Runtime 9.9 安装目录（含 runtime/win64 与 extern/）")
if(DVA_WITH_MCR AND MCR_ROOT)
    target_compile_definitions(mcr_worker PRIVATE DVA_WITH_MCR=1)
    target_include_directories(mcr_worker PRIVATE "${MCR_ROOT}/extern/include")
    target_link_directories(mcr_worker PRIVATE "${MCR_ROOT}/extern/lib/win64/microsoft")
    target_link_libraries(mcr_worker PRIVATE mclmcrrt libmx libmat)
else()
    target_compile_definitions(mcr_worker PRIVATE DVA_WITH_MCR=0)
endif()

dva_apply_compile_options(mcr_worker)
dva_set_runtime_output(mcr_worker)

# DEV-009 路线①：C++/CLI 桥。整个 target 开 /clr（托管类型只在 dotnet_bridge.cpp 里），
# 于是 worker 能真的调用 MATLAB Compiler 生成的 .NET 组件。
if(DVA_WITH_DOTNET AND DVA_MATLAB_ASSEMBLY_DIR)
    target_sources(mcr_worker PRIVATE
        "${PROJECT_SOURCE_DIR}/plugins/engine.matlab/src/dotnet_bridge.cpp")
    # 两个宏都要：DVA_WITH_BRIDGE 让 worker 派发算子，DVA_WITH_DOTNET 让
    # dotnet_bridge.cpp 编出真实现而不是 stub。
    # （漏了后者会得到"本构建未编入 C++/CLI 桥"，但 HELLO 却报告了 25 个算子——
    #   这种"能力声明有、实现是 stub"的组合最难查。）
    target_compile_definitions(mcr_worker PRIVATE DVA_WITH_BRIDGE=1 DVA_WITH_DOTNET=1)
    target_compile_options(mcr_worker PRIVATE
        "/AI${DVA_MATLAB_ASSEMBLY_DIR}" "/Zc:twoPhase-")
    set_target_properties(mcr_worker PROPERTIES COMMON_LANGUAGE_RUNTIME "")
    if(MCR_ROOT AND EXISTS "${MCR_ROOT}/toolbox/dotnetbuilder/bin/win64/v4.0/MWArray.dll")
        target_compile_options(mcr_worker PRIVATE
            "/AI${MCR_ROOT}/toolbox/dotnetbuilder/bin/win64/v4.0")
        add_custom_command(TARGET mcr_worker POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${MCR_ROOT}/toolbox/dotnetbuilder/bin/win64/v4.0/MWArray.dll"
                "$<TARGET_FILE_DIR:mcr_worker>/MWArray.dll")
    endif()
    add_custom_command(TARGET mcr_worker POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${DVA_MATLAB_ASSEMBLY_DIR}/plotAnalysis.dll"
            "$<TARGET_FILE_DIR:mcr_worker>/plotAnalysis.dll"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${DVA_MATLAB_ASSEMBLY_DIR}/plotAnalysisNative.dll"
            "$<TARGET_FILE_DIR:mcr_worker>/plotAnalysisNative.dll")
endif()
