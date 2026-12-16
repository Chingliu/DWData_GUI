# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# 产品测试（P1-S2）。目标：骨架接线 + 平台层冒烟。
# 分层的完整设计见 docs/architecture/engineering-baseline.md §9.3。
#
# 标签 `memcheck`：夜间 Valgrind 只跑打了这个标签的测试，也就是**原生可执行**的那批。
# 为什么不能全跑：abi.layout.mirror / *.exports / app.diag 的命令是 python / cmake，
# 把解释器塞进 valgrind 会得到成百上千条 CPython 自身的 uninitialized read 假阳性，
# 再叠加 --error-exitcode 就是一片红——2026-10-24 在麒麟上用真实 valgrind 实测：
# 全跑 11 条 → 3 条失败 + 483 条 Uninitialized Memory Read；只跑本标签 → 全绿。
# 解释器不是我们的代码，不该由我们的内存门禁负责。

# ---------------------------------------------------------------- dxd 测试的 SDK 定位
#
# `.dxd` 测试需要 Dewesoft 运行时。插件按 `DVA_DXD_SDK_PATH` → 可执行文件同目录 →
# 插件同目录 → 系统路径查找，但 **ctest 不继承调用者的 shell 环境**——只 export
# 一下就以为配好了，结果是"手动跑能过、ctest 全红"（P3-S5 踩过）。
# 所以这里显式接受一个配置项，并把它注入到每个 dxd 测试的 ENVIRONMENT。
set(DVA_DXD_SDK "" CACHE FILEPATH "Dewesoft 运行时（DWDataReaderLib64.dll / .so）的完整路径；不设则用 third_party 的 vendored 副本，再没有则 dxd 测试跳过")

# 插件产物的**完整路径**注入（p9 与 p7 共用，见 `tests/plugin_paths.h`）。
#
# 为什么需要：用例原先自己拼 `<root>/<plugin>/Release/<target>.dll`，那套形状
# 只在多配置生成器（MSVC）上成立。麒麟是 Unix Makefiles：产物叫
# `libdva_io_dxd.so`、`dva_engine_m2c.so`，也没有 `Release/` 子目录——
# 六条 p9 用例 + 两条 p7 重启用例因此全部 SKIP（2026-11-07 实测）。
#
# 用 `$<TARGET_FILE:...>`：扩展名、`lib` 前缀、配置子目录全交给生成器决定。
function(dva_test_plugin_paths target)
    target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    if(TARGET dva_io_dxd)
        target_compile_definitions(${target} PRIVATE
            "DVA_P9_IO_PLUGIN_PATH=\"$<TARGET_FILE:dva_io_dxd>\"")
    endif()
    if(TARGET dva_engine_m2c)
        target_compile_definitions(${target} PRIVATE
            "DVA_P9_ENGINE_PLUGIN_PATH=\"$<TARGET_FILE:dva_engine_m2c>\"")
    endif()
endfunction()

# 默认值：顶层把 vendored 副本（随仓库，2026-11-07 起入库）解析进 DVA_DWREADER_RUNTIME。
# 显式 -DDVA_DXD_SDK 永远优先；指向**已不存在**的文件时（换机器后的陈旧缓存）
# 也回落到 vendored，避免"配置期看着没错、运行期才 126"的暗坑。
set(DVA_DXD_SDK_EFFECTIVE "${DVA_DXD_SDK}")
if(NOT DVA_DXD_SDK_EFFECTIVE AND DVA_DWREADER_RUNTIME)
    set(DVA_DXD_SDK_EFFECTIVE "${DVA_DWREADER_RUNTIME}")
endif()
if(DVA_DXD_SDK_EFFECTIVE AND NOT EXISTS "${DVA_DXD_SDK_EFFECTIVE}" AND DVA_DWREADER_RUNTIME)
    message(STATUS "DVA_DXD_SDK 指向不存在的文件（${DVA_DXD_SDK}）——改用 vendored 副本")
    set(DVA_DXD_SDK_EFFECTIVE "${DVA_DWREADER_RUNTIME}")
endif()
if(DVA_DXD_SDK_EFFECTIVE)
    set(DVA_DXD_TEST_ENV "DVA_DXD_SDK_PATH=${DVA_DXD_SDK_EFFECTIVE}")
    message(STATUS "dxd 测试使用 SDK：${DVA_DXD_SDK_EFFECTIVE}")
else()
    set(DVA_DXD_TEST_ENV "")
    message(STATUS "未设置 DVA_DXD_SDK —— dxd 标签的测试会因缺运行时而跳过")
endif()

# ------------------------------------- 两段式打开（DEV-012）的探测子进程定位
#
# `PluginTestDataReader` 用 `platform::sibling_executable()` 找 `dva_dxd_rehearsal`
# ——**按"同目录兄弟"解析**，和产品部署形态一致（`dva.exe` 旁边就有一个）。
# 但测试程序在 `build/tests/<Config>/`、产品在 `build/bin/<Config>/`，
# 所以必须复制一份到测试程序旁边。
#
# 不复制会怎样：解析失败 → 降级成"进程内直接探"（旧行为）→ **测试仍然全绿**，
# 只是两段式打开根本没生效。这是本缺陷最容易被掩盖的形态：保护静默失效，
# 而所有断言都通过。所以复制不是"方便"，是让测试真的测到东西。
function(dva_deploy_rehearsal_for target)
    if(NOT TARGET ${target})
        return()
    endif()
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:dva_dxd_rehearsal>
                $<TARGET_FILE_DIR:${target}>
        COMMENT "把 dva_dxd_rehearsal 放到 ${target} 旁边（两段式打开按同目录兄弟解析）")
endfunction()

add_executable(dva_platform_smoke platform_smoke.cpp)
target_link_libraries(dva_platform_smoke PRIVATE dva::platform)
dva_apply_compile_options(dva_platform_smoke)

# 测试写临时文件要写到构建目录，不许写进源码树（否则干净构建检查会误判有产物）。
target_compile_definitions(dva_platform_smoke PRIVATE
    DVA_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}")

add_test(NAME platform.smoke COMMAND dva_platform_smoke)
set_tests_properties(platform.smoke PROPERTIES LABELS "fast;platform;memcheck")

# ------------------------------------------------- 子进程派生（DEV-012 两段式打开的底座）
#
# 派自己来造"真的会崩"的子进程：段错误不能靠返回值模拟。
# 这条用例的红是**真的**——把 kCrashed/kExited 的区分去掉，它立刻变红。
add_executable(dva_platform_process platform_process_test.cpp)
target_link_libraries(dva_platform_process PRIVATE dva::platform)
dva_apply_compile_options(dva_platform_process)
add_test(NAME platform.process COMMAND dva_platform_process)
set_tests_properties(platform.process PROPERTIES LABELS "fast;platform")

# ---------------------------------------------------------------- 日志 facade
# 覆盖 engineering-baseline §5 的 T-ENG-049 验收：schema 校验、隐私 scrub、丢弃计数。
add_executable(dva_log_smoke log_smoke.cpp)
target_link_libraries(dva_log_smoke PRIVATE dva::platform)
dva_apply_compile_options(dva_log_smoke)
target_compile_definitions(dva_log_smoke PRIVATE
    DVA_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}")

add_test(NAME platform.log COMMAND dva_log_smoke)
set_tests_properties(platform.log PROPERTIES LABELS "fast;platform;memcheck")

# LogReader（LOG-DESIGN §7，L-D12）：v1/v2 兼容、channel 推导、过滤矩阵、增量跟随。
add_executable(dva_log_reader_test log_reader_test.cpp)
target_link_libraries(dva_log_reader_test PRIVATE dva::platform)
dva_apply_compile_options(dva_log_reader_test)
target_compile_definitions(dva_log_reader_test PRIVATE
    DVA_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}")
add_test(NAME platform.log_reader COMMAND dva_log_reader_test)
set_tests_properties(platform.log_reader PROPERTIES LABELS "fast;platform;memcheck")

# 事件目录加载（LOG-VIEWER-REDESIGN §6）。读取与解析从 UI 搬到 platform 之后，
# 它必须有不依赖 DVA_BUILD_UI 的用例——否则 p9 那条界面用例是唯一防线，
# 而它只在不带 `--only fast` 的 UI 树上才存在。
add_executable(dva_log_event_catalog_test log_event_catalog_test.cpp)
target_link_libraries(dva_log_event_catalog_test PRIVATE dva::platform)
dva_apply_compile_options(dva_log_event_catalog_test)
target_compile_definitions(dva_log_event_catalog_test PRIVATE
    DVA_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}")
# 不设 WORKING_DIRECTORY：默认在构建目录跑，用例第 7 条正好走"默认探测"
# （`self_dir()` 指向 build/<tree>/bin/<cfg>，要能往上找到仓库根的 ops/）。
add_test(NAME platform.log_event_catalog COMMAND dva_log_event_catalog_test)
set_tests_properties(platform.log_event_catalog PROPERTIES LABELS "fast;platform;memcheck")

# LOG-DESIGN §5.2：独立性能 target，不进入默认 CTest。
add_executable(dva_log_bench bench/log_bench.cpp)
target_link_libraries(dva_log_bench PRIVATE dva::platform)
dva_apply_compile_options(dva_log_bench)
execute_process(COMMAND git rev-parse --short=12 HEAD
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    OUTPUT_VARIABLE DVA_BENCH_COMMIT OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)
if(NOT DVA_BENCH_COMMIT)
    set(DVA_BENCH_COMMIT "unknown")
endif()
target_compile_definitions(dva_log_bench PRIVATE
    DVA_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}"
    DVA_BENCH_COMMIT="${DVA_BENCH_COMMIT}"
    DVA_BENCH_BUILD_TYPE="$<CONFIG>")

# ---------------------------------------------------------------- JSON facade（C-25 / T-ENG-052）
# 语料覆盖 Manifest 解析器的既有语义（BOM / 深度 32 / 重复键 / 尾部垃圾 / 数字溢出）
# 与 writer 的转义往返。S8b 迁移 Manifest 时，同一批输入要能同时喂新旧两个实现。
add_executable(dva_json_corpus json_corpus.cpp)
target_link_libraries(dva_json_corpus PRIVATE dva::json)
dva_apply_compile_options(dva_json_corpus)

add_test(NAME json.corpus COMMAND dva_json_corpus)
set_tests_properties(json.corpus PROPERTIES LABELS "fast;json;memcheck")

# ---------------------------------------------------------------- AnalysisTask（P4-S1 / T-ANA-025）
add_executable(dva_domain_analysis_task domain_analysis_task.cpp)
target_link_libraries(dva_domain_analysis_task PRIVATE dva::domain)
dva_apply_compile_options(dva_domain_analysis_task)

add_test(NAME domain.analysis_task COMMAND dva_domain_analysis_task)
set_tests_properties(domain.analysis_task PROPERTIES LABELS "fast;domain;memcheck")

# ---------------------------------------------------------------- engine.m2c 元 op（P4-S2）
# 链接插件的**目标文件**而不是 dlopen：测的是同一份实现，也不需要在测试里写平台加载代码。
add_executable(dva_engine_meta engine_meta.cpp $<TARGET_OBJECTS:dva_engine_m2c_objs>)
target_include_directories(dva_engine_meta PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${PROJECT_SOURCE_DIR}/plugins/engine.m2c/src")
dva_apply_compile_options(dva_engine_meta)
# 插件对象里调了 m2c 与 dva::json：$<TARGET_OBJECTS:> 不会传递链接依赖，这里必须显式补。
target_link_libraries(dva_engine_meta PRIVATE dva::json)
if(TARGET m2c)
    target_link_libraries(dva_engine_meta PRIVATE m2c)
endif()
# 让测试知道分析算子编进来了没有：没有 m2c 时它们一律返回 UNSUPPORTED，
# 那时应当 SKIP（退出码 77）而不是 FAIL——把"配置缺依赖"伪装成"代码有缺陷"
# 是 2026-10-25 审查里那条"干净 clone 20 条 FAIL"的根因。
target_compile_definitions(dva_engine_meta PRIVATE DVA_ENGINE_WITH_M2C=${DVA_ENGINE_WITH_M2C})

add_test(NAME engine.meta COMMAND dva_engine_meta)
set_tests_properties(engine.meta PROPERTIES LABELS "fast;engine;memcheck" SKIP_RETURN_CODE 77)

# ---------------------------------------------------------------- tests/ops（P4 审查 R04）
# 设计 §4/§6 点名要求的两条契约测试：
#   * never_partial.cpp —— 逐槽位收紧输出容量，断言"全失败、零写入"；
#     引擎侧一律不返回 PARTIAL（设计 §7.6.1 末段）。
#   * negative_all.cpp  —— 28 个 op 逐个制造失败，断言诊断非空、payload 未写；
#     外加输入描述符不自洽（§5.2）与 configure 事务性（R03）。
# 两者共用 op_table.h 的算子清单：清单只允许一份，否则"覆盖了 25 个 / 22 个"没人发现。
add_executable(dva_ops_never_partial ops/never_partial.cpp
    $<TARGET_OBJECTS:dva_engine_m2c_objs>)
add_executable(dva_ops_negative_all ops/negative_all.cpp
    $<TARGET_OBJECTS:dva_engine_m2c_objs>)
foreach(target dva_ops_never_partial dva_ops_negative_all)
    target_include_directories(${target} PRIVATE
        "${PROJECT_SOURCE_DIR}/include"
        "${PROJECT_SOURCE_DIR}/plugins/engine.m2c/src")
    dva_apply_compile_options(${target})
    target_link_libraries(${target} PRIVATE dva::json)
    if(TARGET m2c)
        target_link_libraries(${target} PRIVATE m2c)
    endif()
    target_compile_definitions(${target} PRIVATE DVA_ENGINE_WITH_M2C=${DVA_ENGINE_WITH_M2C})
endforeach()

add_test(NAME engine.ops.never_partial COMMAND dva_ops_never_partial)
set_tests_properties(engine.ops.never_partial PROPERTIES
    LABELS "fast;engine;memcheck" SKIP_RETURN_CODE 77)
add_test(NAME engine.ops.negative COMMAND dva_ops_negative_all)
set_tests_properties(engine.ops.negative PROPERTIES
    LABELS "fast;engine;memcheck" SKIP_RETURN_CODE 77)

# ---------------------------------------------------------------- MATLAB worker 协议（P4-S5）
# 链接插件的目标文件（不是 dlopen）：测的是同一份实现。
# 不需要 MCR：worker 以 --stub 形态跑（只有 engine.echo 与协议），
# 所以这套测试在任何机器上都能跑——包括 Linux CI（那里整个文件走 SKIP 分支）。
add_executable(dva_worker_protocol worker_protocol_test.cpp
    $<TARGET_OBJECTS:dva_engine_matlab_objs>)
target_include_directories(dva_worker_protocol PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${PROJECT_SOURCE_DIR}/plugins/engine.matlab/src")
target_link_libraries(dva_worker_protocol PRIVATE dva::json)
target_compile_definitions(dva_worker_protocol PRIVATE
    DVA_MCR_WORKER_PATH="$<TARGET_FILE:mcr_worker>")
dva_apply_compile_options(dva_worker_protocol)
add_dependencies(dva_worker_protocol mcr_worker)

add_test(NAME worker.protocol COMMAND dva_worker_protocol)
set_tests_properties(worker.protocol PROPERTIES LABELS "fast;engine" SKIP_RETURN_CODE 77)

# ---------------------------------------------------------------- C++/CLI 桥（DEV-009 路线①）
# 整个 target 用 /clr（COMMON_LANGUAGE_RUNTIME）：托管类型只允许出现在 dotnet_bridge.cpp
# 里，主程序仍是普通 C++——这就是桥的意义（managed 不越过 C ABI）。
if(DVA_WITH_DOTNET AND DVA_MATLAB_ASSEMBLY_DIR)
    add_executable(dva_mcr_bridge_test mcr_bridge_test.cpp
        "${PROJECT_SOURCE_DIR}/plugins/engine.matlab/src/dotnet_bridge.cpp")
    target_include_directories(dva_mcr_bridge_test PRIVATE
        "${PROJECT_SOURCE_DIR}/plugins/engine.matlab/src")
    target_compile_definitions(dva_mcr_bridge_test PRIVATE DVA_WITH_DOTNET=1)
    # /AI：让 `#using <plotAnalysis.dll>` 能按文件名找到程序集（源码里不写绝对路径）。
    target_compile_options(dva_mcr_bridge_test PRIVATE "/AI${DVA_MATLAB_ASSEMBLY_DIR}")
    # MWArray.dll 是公共依赖，在 MCR 的 toolbox/dotnetbuilder 下（不在 plotAnalysis 输出目录）。
    if(MCR_ROOT AND EXISTS "${MCR_ROOT}/toolbox/dotnetbuilder/bin/win64/v4.0/MWArray.dll")
        target_compile_options(dva_mcr_bridge_test PRIVATE
            "/AI${MCR_ROOT}/toolbox/dotnetbuilder/bin/win64/v4.0")
        add_custom_command(TARGET dva_mcr_bridge_test POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${MCR_ROOT}/toolbox/dotnetbuilder/bin/win64/v4.0/MWArray.dll"
                "$<TARGET_FILE_DIR:dva_mcr_bridge_test>/MWArray.dll")
    endif()
    set_target_properties(dva_mcr_bridge_test PROPERTIES COMMON_LANGUAGE_RUNTIME "")
    # /utf-8 必须在：源码是无 BOM 的 UTF-8 且含中文，按代码页解析会把下一行吞掉
    # （这一条不是"风格"，是编译能不能过的问题）。
    dva_apply_compile_options(dva_mcr_bridge_test)
    # /clr 与 DvaOptions 里的 /permissive- 冲突：C++/CLI 不支持两阶段名字查找，
    # 必须显式关掉（MSVC 的报错是 C2338，看着像语法错，其实是开关冲突）。
    target_compile_options(dva_mcr_bridge_test PRIVATE "/Zc:twoPhase-")
    # 运行时程序集必须与 exe 同目录（CLR 的探测顺序：exe 目录优先）。
    add_custom_command(TARGET dva_mcr_bridge_test POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${DVA_MATLAB_ASSEMBLY_DIR}/plotAnalysis.dll"
            "$<TARGET_FILE_DIR:dva_mcr_bridge_test>/plotAnalysis.dll"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${DVA_MATLAB_ASSEMBLY_DIR}/plotAnalysisNative.dll"
            "$<TARGET_FILE_DIR:dva_mcr_bridge_test>/plotAnalysisNative.dll")
    # ---- 运行期环境：**MCR 不会自己"被找到"** ----------------------------
    #
    # `plotAnalysis.dll` 的托管初始化（`MWArray` 的静态构造）要加载
    # `mclmcrrt9_9.dll`，它是 MCR **运行时**，按 Win32 DLL 搜索顺序找
    # （exe 目录 → PATH → …）。MCR 装在 `MCR_ROOT` 下时它位于
    # `<MCR_ROOT>/runtime/win64`，**不在** PATH 里——于是初始化抛
    # `TypeInitializationException → DllNotFoundException 0x8007007E`，
    # 看起来像"桥坏了"，其实是缺一条搜索路径。
    #
    # 另外 MCR 要一个**可写**的组件缓存目录（`MCR_CACHE_ROOT`）。它默认落在
    # `%TEMP%` 下，而只读/被清理的临时目录会让 MCR 报
    # "component cache extracted by the application is corrupt"。
    # 给每个构建树一个自己的缓存目录，互不污染。
    #
    # 两条都只在 `MCR_ROOT` 存在时才加——没装/没拷贝 MCR 的机器上仍然按
    # "缺运行时 → SKIP"处理（见 `mcr_bridge_test.cpp` 的退出码判定）。
    set(_dva_mcr_runtime_dir "${MCR_ROOT}/runtime/win64")
    if(MCR_ROOT AND EXISTS "${_dva_mcr_runtime_dir}/mclmcrrt9_9.dll")
        set(_dva_mcr_cache "${CMAKE_BINARY_DIR}/mcrCache")
        file(MAKE_DIRECTORY "${_dva_mcr_cache}")
        set(_dva_mcr_runtime_env
            "MCR_CACHE_ROOT=${_dva_mcr_cache}"
            "DVA_MCR_RUNTIME_DIR=${_dva_mcr_runtime_dir}")
        # `PATH` 必须在**进程启动前**就含 MCR 运行时目录：CLR 的 DLL 搜索
        # 发生在 `MWArray` 静态构造里，那时改环境变量已经晚了。
        list(APPEND _dva_mcr_runtime_env "PATH=${_dva_mcr_runtime_dir};$ENV{PATH}")
        message(STATUS "mcr.bridge 运行时：${_dva_mcr_runtime_dir}；缓存 ${_dva_mcr_cache}")
    else()
        set(_dva_mcr_runtime_env "")
        message(STATUS "mcr.bridge：未找到 MCR 运行时（${_dva_mcr_runtime_dir}），用例将 SKIP")
    endif()

    add_test(NAME mcr.bridge COMMAND dva_mcr_bridge_test)
    set_tests_properties(mcr.bridge PROPERTIES
        LABELS "mcr"
        SKIP_RETURN_CODE 77
        ENVIRONMENT "${_dva_mcr_runtime_env}")
endif()

# ---------------------------------------------------------------- 目录 -> 领域视图（P4-S2）
add_executable(dva_bridge_op_catalog bridge_op_catalog.cpp)
target_link_libraries(dva_bridge_op_catalog PRIVATE dva::bridge)
dva_apply_compile_options(dva_bridge_op_catalog)
target_compile_definitions(dva_bridge_op_catalog PRIVATE
    DVA_CATALOG_PATH="${PROJECT_SOURCE_DIR}/ops/catalog.json")

add_test(NAME bridge.op_catalog COMMAND dva_bridge_op_catalog)
set_tests_properties(bridge.op_catalog PROPERTIES LABELS "fast;bridge;memcheck")

# L3 分类单测（P3-S5）：五类不支持通道的分类逻辑。真实样本里一个都没有，
# 所以这条路径只能靠单测证伪（见 plugins/io.dxd/src/classify.h 的注释）。
add_executable(dva_io_dxd_classify_test ${PROJECT_SOURCE_DIR}/plugins/io.dxd/tests/classify_test.cpp)
dva_apply_compile_options(dva_io_dxd_classify_test)
add_test(NAME io.dxd.classify COMMAND dva_io_dxd_classify_test)
set_tests_properties(io.dxd.classify PROPERTIES LABELS "fast;domain;memcheck")

# L4 负向与降级（P3-S5）：四个模式，各自需要不同的进程环境。
add_executable(dva_io_dxd_negative dxd/io_dxd_negative.cpp)
target_link_libraries(dva_io_dxd_negative PRIVATE dva::bridge)
dva_apply_compile_options(dva_io_dxd_negative)

add_test(NAME io.dxd.nosdk
    COMMAND dva_io_dxd_negative $<TARGET_FILE:dva_io_dxd> nosdk
            ${PROJECT_SOURCE_DIR}/../data/dxd/my_data_zhongjian.dxd)
set_tests_properties(io.dxd.nosdk PROPERTIES LABELS "dxd"
    ENVIRONMENT "DVA_DXD_SDK_PATH=${CMAKE_BINARY_DIR}/__no_such_sdk__" SKIP_RETURN_CODE 77)

add_test(NAME io.dxd.badfiles
    COMMAND dva_io_dxd_negative $<TARGET_FILE:dva_io_dxd> badfiles
            ${CMAKE_BINARY_DIR}/dxd_bad)
set_tests_properties(io.dxd.badfiles PROPERTIES LABELS "dxd" ENVIRONMENT "${DVA_DXD_TEST_ENV}" SKIP_RETURN_CODE 77)

add_test(NAME io.dxd.slots
    COMMAND dva_io_dxd_negative $<TARGET_FILE:dva_io_dxd> slots
            ${PROJECT_SOURCE_DIR}/../data/dxd/my_data_zhongjian.dxd
            ${CMAKE_BINARY_DIR}/dxd_slot)
set_tests_properties(io.dxd.slots PROPERTIES LABELS "dxd" ENVIRONMENT "${DVA_DXD_TEST_ENV}" SKIP_RETURN_CODE 77)

# L5 全量一致性（P3-S4 / T-IO-015 / DEV-001 ⑤）：与 golden 逐位比对。
# golden 由 tools/gen_dxd_golden.py 用 raw SDK 生成——**不是**旧进程内实现，
# 因为旧实现在 rc=10 时 continue，会把转速通道整条丢掉（详见 §8.1 的实现注记）。
add_executable(dva_io_dxd_consistency dxd/io_dxd_consistency.cpp)
target_link_libraries(dva_io_dxd_consistency PRIVATE dva::bridge)
dva_apply_compile_options(dva_io_dxd_consistency)

add_test(NAME io.dxd.consistency
    COMMAND dva_io_dxd_consistency
            $<TARGET_FILE:dva_io_dxd>
            ${PROJECT_SOURCE_DIR}/../data/dxd/my_data_zhongjian.dxd
            ${PROJECT_SOURCE_DIR}/tests/fixtures/dxd_golden/my_data_zhongjian.golden.json)
set_tests_properties(io.dxd.consistency PROPERTIES LABELS "dxd;consistency"
    ENVIRONMENT "${DVA_DXD_TEST_ENV}" SKIP_RETURN_CODE 77)

# ---------------------------------------------------------------- io.dxd 真实数据（P3-S3 的 L4）
# 标签 dxd：`.dxd` 无法合成（SDK 只读不写），所以这一层只在"有 SDK + 有样本"
# 的机器上跑。CI 上全部 SKIP，p3_gates.py 会把"全 SKIP"判为"未执行"而非"通过"。
add_executable(dva_io_dxd_smoke dxd/io_dxd_smoke.cpp)
target_link_libraries(dva_io_dxd_smoke PRIVATE dva::bridge)
dva_apply_compile_options(dva_io_dxd_smoke)

add_test(NAME io.dxd.smoke
    COMMAND dva_io_dxd_smoke
            $<TARGET_FILE:dva_io_dxd>
            ${PROJECT_SOURCE_DIR}/../data/dxd/my_data_zhongjian.dxd)
set_tests_properties(io.dxd.smoke PROPERTIES LABELS "dxd" ENVIRONMENT "${DVA_DXD_TEST_ENV}" SKIP_RETURN_CODE 77)

# ---------------------------------------------------------------- io.dvc 读回（C5，K8）
# Python 写的合法 .dvc（tests/io/fixtures/valid.dvc）→ C++ 插件读，逐点比；
# 再基于它的字节构造 5 类畸形，逐一证明读侧拒绝。跨实现互验，不是自证。
if(TARGET dva_io_dvc)
    add_executable(dva_io_dvc_read io/dvc_read_test.cpp)
    target_link_libraries(dva_io_dvc_read PRIVATE dva::bridge)
    dva_apply_compile_options(dva_io_dvc_read)
    add_test(NAME io.dvc.read
        COMMAND dva_io_dvc_read
                $<TARGET_FILE:dva_io_dvc>
                ${CMAKE_CURRENT_SOURCE_DIR}/io/fixtures/valid.dvc)
    set_tests_properties(io.dvc.read PROPERTIES LABELS "fast;io;dvc" SKIP_RETURN_CODE 77)
endif()

# ---------------------------------------------------------------- bridge 数据面（P3-S2）
# mock io 插件：用固定数据实现 5 个 op，让 bridge 的多入多出/命名参数/两段式/
# PARTIAL 有可证伪的测试。真实 SDK 在 CI 上不可用（设计 §10.3）。
add_library(dva_mock_io_plugin SHARED fixtures/mock_io_plugin/mock_io_plugin.cpp)
target_include_directories(dva_mock_io_plugin PRIVATE "${PROJECT_SOURCE_DIR}/include")
set_target_properties(dva_mock_io_plugin PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN YES
    WINDOWS_EXPORT_ALL_SYMBOLS OFF
    OUTPUT_NAME dva_mock_io
)
dva_apply_compile_options(dva_mock_io_plugin)

add_executable(dva_io_data_plane contract/io_data_plane.cpp)
target_link_libraries(dva_io_data_plane PRIVATE dva::bridge)
dva_apply_compile_options(dva_io_data_plane)

add_test(NAME io.contract.dataplane
    COMMAND dva_io_data_plane $<TARGET_FILE:dva_mock_io_plugin>)
set_tests_properties(io.contract.dataplane PROPERTIES LABELS "fast;bridge;memcheck")

# ---------------------------------------------------------------- domain 单元测试（P3-S1）
# 这一层只依赖 std，不碰插件也不碰 SDK —— 所以它在任何机器上都能跑，
# 是"改了领域模型有没有把不变量搞坏"最快的反馈回路。
add_executable(dva_domain_test unit/domain_test.cpp)
target_link_libraries(dva_domain_test PRIVATE dva::domain)
dva_apply_compile_options(dva_domain_test)

add_test(NAME domain.unit COMMAND dva_domain_test)
set_tests_properties(domain.unit PROPERTIES LABELS "fast;domain;memcheck")

# ---------------------------------------------------------------- bridge 最小闭环
# echo 夹具是共享源码（ADR-0002）：p0/abi 的 9 门禁与产品测试各编一份、
# 共用同一份源码。产品树这份不依赖 p0 的构建产物。
set(DVA_ECHO_FIXTURE_DIR "${PROJECT_SOURCE_DIR}/tests/fixtures/echo_plugin")

function(dva_add_echo_plugin target output_name)
    add_library(${target} SHARED "${DVA_ECHO_FIXTURE_DIR}/echo_plugin.cpp")
    target_include_directories(${target} PRIVATE "${PROJECT_SOURCE_DIR}/include")
    set_target_properties(${target} PROPERTIES
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN YES
        WINDOWS_EXPORT_ALL_SYMBOLS OFF
        OUTPUT_NAME ${output_name}
    )
    if(UNIX AND NOT APPLE)
        target_link_options(${target} PRIVATE
            "-Wl,--version-script=${DVA_ECHO_FIXTURE_DIR}/exports.map"
        )
    endif()
    dva_apply_compile_options(${target})
endfunction()

dva_add_echo_plugin(dva_echo_plugin dva_echo)
# v1.0 模拟插件：兼容矩阵的另一半（新宿主 × 旧插件）。
dva_add_echo_plugin(dva_echo_plugin_v10 dva_echo_v10)
target_compile_definitions(dva_echo_plugin_v10 PRIVATE DVA_ABI_EMULATE_V1_0=1)

add_executable(dva_bridge_smoke contract/bridge_smoke.cpp)
target_link_libraries(dva_bridge_smoke PRIVATE dva::bridge)
dva_apply_compile_options(dva_bridge_smoke)
target_compile_definitions(dva_bridge_smoke PRIVATE
    DVA_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}")

add_test(NAME bridge.smoke
    COMMAND dva_bridge_smoke
            $<TARGET_FILE:dva_echo_plugin>
            $<TARGET_FILE:dva_echo_plugin_v10>
)
set_tests_properties(bridge.smoke PROPERTIES LABELS "fast;bridge;memcheck")

# invoke / 诊断 / 取消通道（T-ENG-041）
add_executable(dva_bridge_invoke contract/bridge_invoke.cpp)
target_link_libraries(dva_bridge_invoke PRIVATE dva::bridge)
dva_apply_compile_options(dva_bridge_invoke)
target_compile_definitions(dva_bridge_invoke PRIVATE
    DVA_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}")

add_test(NAME bridge.invoke
    COMMAND dva_bridge_invoke
            $<TARGET_FILE:dva_echo_plugin>
            $<TARGET_FILE:dva_echo_plugin_v10>
)
set_tests_properties(bridge.invoke PROPERTIES LABELS "fast;bridge;memcheck")

# ---------------------------------------------------------------- Manifest v0 与确定性发现（P2-S1）
# 负向用例与正向用例同等重要：拒绝必须带稳定错误码 + 具体字段。
add_executable(dva_bridge_manifest contract/bridge_manifest.cpp)
target_link_libraries(dva_bridge_manifest PRIVATE dva::bridge)
dva_apply_compile_options(dva_bridge_manifest)
target_compile_definitions(dva_bridge_manifest PRIVATE
    DVA_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}"
    DVA_MANIFEST_FIXTURES="${PROJECT_SOURCE_DIR}/tests/fixtures/manifests")

add_test(NAME bridge.manifest
    COMMAND dva_bridge_manifest
            $<TARGET_FILE:dva_echo_plugin>
            $<TARGET_FILE:dva_echo_plugin_v10>
)
set_tests_properties(bridge.manifest PROPERTIES LABELS "fast;bridge;memcheck")

# ---------------------------------------------------------------- 生命周期与安全卸载（P2-S2）
# 并发用例需要线程；租约/排空/超时三个判据都必须能证伪。
find_package(Threads REQUIRED)

add_executable(dva_bridge_lifecycle contract/bridge_lifecycle.cpp)
target_link_libraries(dva_bridge_lifecycle PRIVATE dva::bridge Threads::Threads)
dva_apply_compile_options(dva_bridge_lifecycle)
target_compile_definitions(dva_bridge_lifecycle PRIVATE
    DVA_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}")

add_test(NAME bridge.lifecycle
    COMMAND dva_bridge_lifecycle
            $<TARGET_FILE:dva_echo_plugin>
            $<TARGET_FILE:dva_echo_plugin_v10>
)
set_tests_properties(bridge.lifecycle PROPERTIES LABELS "fast;bridge;memcheck" TIMEOUT 120)

# ---------------------------------------------------------------- 实例生命周期原型（P2-S2，T-PLG-023）
add_executable(dva_bridge_instances contract/bridge_instances.cpp)
target_link_libraries(dva_bridge_instances PRIVATE dva::bridge)
dva_apply_compile_options(dva_bridge_instances)
target_compile_definitions(dva_bridge_instances PRIVATE
    DVA_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}")

add_test(NAME bridge.instances
    COMMAND dva_bridge_instances
            $<TARGET_FILE:dva_echo_plugin>
            $<TARGET_FILE:dva_echo_plugin_v10>
)
set_tests_properties(bridge.instances PROPERTIES LABELS "fast;bridge;memcheck")

# ---------------------------------------------------------------- 超时与取消（P2-S3）
add_executable(dva_bridge_timeout contract/bridge_timeout.cpp)
target_link_libraries(dva_bridge_timeout PRIVATE dva::bridge Threads::Threads)
dva_apply_compile_options(dva_bridge_timeout)
target_compile_definitions(dva_bridge_timeout PRIVATE
    DVA_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}")

add_test(NAME bridge.timeout
    COMMAND dva_bridge_timeout
            $<TARGET_FILE:dva_echo_plugin>
            $<TARGET_FILE:dva_echo_plugin_v10>
)
set_tests_properties(bridge.timeout PROPERTIES LABELS "fast;bridge;memcheck" TIMEOUT 120)

# ---------------------------------------------------------------- 能力与数值可信度（P2-S5）
add_executable(dva_bridge_capability contract/bridge_capability.cpp)
target_link_libraries(dva_bridge_capability PRIVATE dva::bridge)
dva_apply_compile_options(dva_bridge_capability)
target_compile_definitions(dva_bridge_capability PRIVATE
    DVA_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}")

add_test(NAME bridge.capability
    COMMAND dva_bridge_capability
            $<TARGET_FILE:dva_echo_plugin>
            $<TARGET_FILE:dva_echo_plugin_v10>
)
set_tests_properties(bridge.capability PROPERTIES LABELS "fast;bridge;memcheck")

# ---------------------------------------------------------------- app 最小启动流程
# app 自己发现并加载插件；插件目录直接用测试构建的输出目录（里面恰好是
# 两个 echo 夹具）。第二个用例证明"目录不存在 → 明确诊断 → 干净退出"。
#
# ---- 带 UI 的 dva 有登录框：ctest 里必须显式走无界面自动化 ----
#
# `DVA_BUILD_UI=ON` + `DVA_BUILD_SHELL=ON` 时，`dva.exe` 是**完整应用**：
# 装配完会弹 `LoginDialog`（模态 `exec()`），登录成功后还有"首登强制改密"第二个
# 模态框，然后进 `app.exec()` 等窗口关闭。ctest 里没有人能点，也没人关窗：
#
#   2026-11-05 实测（build-audit-win，UI/SHELL 全开）：
#     `app.minimal_loop` 4926s 后 Timeout，`app.no_plugins` 1500s 后 Timeout；
#     子进程日志停在 "shell: offline ops=..." 之后，`dva.log` 为 0 字节
#     （异步队列从未排空），`app.diag` 因此报 "diag tail 读到 0 条事件" 级联失败。
#
# 所以这两条用例统一注入 `DVA_TEST_AUTOLOGIN=1`：走**真实的** `sign_in()`
# （种子账号 admin，不绕口令校验），跳过两个模态框，启动后立即关窗退出。
# 产品默认行为不变——**不设这个变量时登录流程与以前逐字一致**。
#
# 队列的坑：`DVA_TEST_AUTOLOGIN` 用 `;` 拼接，值里**不能**再出现 `;`（CMake
# 会当成列表分隔符），否则整段 ENVIRONMENT 会被拆坏。
set(DVA_APP_HEADLESS_ENV "DVA_TEST_AUTOLOGIN=1")

add_test(NAME app.minimal_loop
    COMMAND dva $<TARGET_FILE_DIR:dva_echo_plugin>
)
set_tests_properties(app.minimal_loop PROPERTIES
    LABELS "fast;app;memcheck"
    ENVIRONMENT "${DVA_APP_HEADLESS_ENV}")

add_test(NAME app.no_plugins
    COMMAND dva no-such-plugin-dir-xyz
)
set_tests_properties(app.no_plugins PROPERTIES
    LABELS "fast;app;memcheck"
    ENVIRONMENT "${DVA_APP_HEADLESS_ENV}")

# ---------------------------------------------------------------- ABI 契约的产品树侧回归
# ABI 头的权威快照在 p0（abi.layout.snapshot），但产品树编译的是自己的镜像副本
#（check_abi_sync 保证逐字节一致）。这里用**产品 include 根**再跑一次布局快照：
# 证明"产品树编译单元实际看到的 ABI"与冻结基线一致，而不是只证明 p0 自己一致。
# T-ENG-032。
find_package(Python3 COMPONENTS Interpreter REQUIRED)
# LOG-DESIGN §3.3 / E-3：字面量日志事件必须登记到 ops/log-events.json。
add_test(NAME log.events.catalog
    COMMAND ${Python3_EXECUTABLE} "${PROJECT_SOURCE_DIR}/tools/check_log_events.py"
            --root "${PROJECT_SOURCE_DIR}")
set_tests_properties(log.events.catalog PROPERTIES LABELS "fast;log;governance")
add_test(NAME log.events.catalog.test
    COMMAND ${Python3_EXECUTABLE} "${PROJECT_SOURCE_DIR}/tools/tests/test_check_log_events.py")
set_tests_properties(log.events.catalog.test PROPERTIES LABELS "fast;log;governance")
# 第二份历史测试入口仍由 CTest 覆盖，防止路径迁移时测试文件失联。
add_test(NAME log.events.catalog.unit
    COMMAND ${Python3_EXECUTABLE} -m unittest discover
            -s "${PROJECT_SOURCE_DIR}/tests/tools" -p test_check_log_events.py)
set_tests_properties(log.events.catalog.unit PROPERTIES LABELS "fast;log;governance;negative")

# 产品配置 ↔ 固定副本（DVA-BTL-001 G-1）。两份 `TestItems.ini` 曾经差一个行尾
# 逗号而所有门禁全绿：产品那份被打进安装包，固定副本做交叉验证，没有任何东西
# 比较过它们。这条用例就是那个"任何东西"。判据与负向自测见
# `dva/tools/check_config_sync.py` 与 `dva/tools/tests/test_check_config_sync.py`。
add_test(NAME config.sync
    COMMAND ${Python3_EXECUTABLE} "${PROJECT_SOURCE_DIR}/tools/check_config_sync.py")
set_tests_properties(config.sync PROPERTIES LABELS "fast;governance")
add_test(NAME config.sync.test
    COMMAND ${Python3_EXECUTABLE} -m unittest
            dva.tools.tests.test_check_config_sync)
set_tests_properties(config.sync.test PROPERTIES
    LABELS "fast;governance;negative"
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}/..")

# 构建目录布局（DVA-BTL-001 I）。四个门禁各自维护一份"去哪找构建目录"的名单，
# 四份名单互不一致（见 DVA-BTL-001 §4.4），于是换一棵树可能"门禁绿、没读到本轮
# 产物"。这条用例把"树只能在 build/<白名单名>"变成退出码。
add_test(NAME build.layout
    COMMAND ${Python3_EXECUTABLE} "${PROJECT_SOURCE_DIR}/tools/check_build_layout.py")
set_tests_properties(build.layout PROPERTIES LABELS "fast;governance")
add_test(NAME build.layout.test
    COMMAND ${Python3_EXECUTABLE} -m unittest
            dva.tools.tests.test_check_build_layout)
set_tests_properties(build.layout.test PROPERTIES
    LABELS "fast;governance;negative"
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}/..")

# 证据镜像 latest/（DVA-BTL-001 D）：两种失效方向各一条——重复计数把
# "某一份脏"淹没，"latest 洗白时间戳失败"让门禁看不到真实红。
add_test(NAME evidence.mirror.test
    COMMAND ${Python3_EXECUTABLE} -m unittest
            dva.tools.tests.test_evidence_mirror)
set_tests_properties(evidence.mirror.test PROPERTIES
    LABELS "fast;governance;negative"
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}/..")

add_executable(dva_abi_layout_mirror "${PROJECT_SOURCE_DIR}/p0/abi/tests/abi_layout.cpp")
target_include_directories(dva_abi_layout_mirror PRIVATE "${PROJECT_SOURCE_DIR}/include")
dva_apply_compile_options(dva_abi_layout_mirror)
add_test(NAME abi.layout.mirror
    COMMAND ${Python3_EXECUTABLE}
            "${PROJECT_SOURCE_DIR}/p0/abi/tools/check_layout.py"
            --tool $<TARGET_FILE:dva_abi_layout_mirror>
            --expected "${PROJECT_SOURCE_DIR}/p0/abi/tests/abi_layout.expected.txt"
)
set_tests_properties(abi.layout.mirror PROPERTIES LABELS "fast;bridge")

# 导出面检查：产品构建系统编出的夹具插件也必须只导出 dva_module_entry。
# p0 的 abi.echo.exports 查的是 p0 构建的产物；这里查产品构建的产物——
# 两套构建系统、两套参数，谁都不能豁免。T-ENG-030。
if(WIN32)
    # CMake 对 MSVC 不保证提供 CMAKE_DUMPBIN（实测为空），按 link.exe 同目录找。
    if(CMAKE_DUMPBIN)
        set(DVA_PRODUCT_EXPORT_TOOL "${CMAKE_DUMPBIN}")
        set(DVA_PRODUCT_EXPORT_PLATFORM windows)
    else()
        get_filename_component(_dva_msvc_bin "${CMAKE_LINKER}" DIRECTORY)
        find_program(DVA_DUMPBIN_PRG NAMES dumpbin HINTS "${_dva_msvc_bin}")
        if(NOT DVA_DUMPBIN_PRG)
            message(FATAL_ERROR "dumpbin not found next to ${CMAKE_LINKER}; export check cannot run")
        endif()
        set(DVA_PRODUCT_EXPORT_TOOL "${DVA_DUMPBIN_PRG}")
        set(DVA_PRODUCT_EXPORT_PLATFORM windows)
    endif()
else()
    set(DVA_PRODUCT_EXPORT_TOOL "${CMAKE_NM}")
    set(DVA_PRODUCT_EXPORT_PLATFORM unix)
endif()
foreach(_echo_target dva_echo_plugin dva_echo_plugin_v10)
    add_test(NAME bridge.${_echo_target}.exports
        COMMAND ${Python3_EXECUTABLE}
                "${PROJECT_SOURCE_DIR}/p0/abi/tools/check_exports.py"
                --platform ${DVA_PRODUCT_EXPORT_PLATFORM}
                --tool "${DVA_PRODUCT_EXPORT_TOOL}"
                --library $<TARGET_FILE:${_echo_target}>
    )
    set_tests_properties(bridge.${_echo_target}.exports PROPERTIES LABELS "fast;bridge")
endforeach()

# ---------------------------------------------------------------- sanitizer 回归层（T-ENG-047）
# 只在 -DDVA_SANITIZE=ON 时构建与注册（AGENTS §17.2：ASan 仅测试构建，绝不进发布）。
# CI 的 product-gates 里有一个专门的 sanitizer 构建，全量 ctest 跑在 ASan+UBSan 下。
if(DVA_SANITIZE)
    add_executable(dva_sanitize_selfcheck sanitize_selfcheck.cpp)
    dva_apply_compile_options(dva_sanitize_selfcheck)
    add_test(NAME san.selfcheck COMMAND dva_sanitize_selfcheck)
    set_tests_properties(san.selfcheck PROPERTIES LABELS "san")

    add_executable(dva_san_oob san_oob_injection.cpp)
    dva_apply_compile_options(dva_san_oob)
    add_test(NAME san.oob_injection COMMAND dva_san_oob)

    # halt_on_error / abort_on_error 是**必需**的，不是可选调优：
    # UBSan 默认"打印一条 runtime error 然后继续"，进程照样返回 0。
    # 2026-10-24 在麒麟 GCC 9.3 实测：越界写被 -fsanitize=object-size 抓到、
    # 打印了 runtime error，但退出码 0 —— ctest 判定失败（WILL_FAIL 只认退出码），
    # 而更糟的对称情况是：普通测试里的 UBSan 发现会**被静默忽略**。
    # 加上这两个变量，任何 sanitizer 发现都会变成非零退出。
    set(DVA_SAN_ENV "UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1;ASAN_OPTIONS=abort_on_error=1:detect_leaks=1")
    set_tests_properties(san.selfcheck PROPERTIES ENVIRONMENT "${DVA_SAN_ENV}")

    # WILL_FAIL：sanitizer 生效时进程非零退出 = 用例"失败" = 我们要的结果；
    # 没拦住（程序返回 0）反而会让这条测试变红——假绿灯在这里现形。
    set_tests_properties(san.oob_injection PROPERTIES WILL_FAIL TRUE LABELS "san"
        ENVIRONMENT "${DVA_SAN_ENV}")
endif()

# ---------------------------------------------------------------- 泄漏回归（T-ENG-048）
# MSVC：CRT 堆差分机制自证（AGENTS §17.2：MSVC 无 LeakSanitizer）；
# Linux：夜间 Valgrind（nightly.yml 的 ctest -T memcheck），heob 走 tools/heob_run.sh。
add_executable(dva_crt_leak_guard crt_leak_guard.cpp)
dva_apply_compile_options(dva_crt_leak_guard)
add_test(NAME platform.crt_leak COMMAND dva_crt_leak_guard)
set_tests_properties(platform.crt_leak PROPERTIES LABELS "fast;leak;memcheck")

# ---------------------------------------------------------------- watchdog 外部转储冒烟（T-ENG-050，仅 Windows）
if(WIN32 AND TARGET dva_watchdog)
    add_executable(dva_watchdog_smoke watchdog_smoke.cpp)
    dva_apply_compile_options(dva_watchdog_smoke)
    target_compile_definitions(dva_watchdog_smoke PRIVATE
        DVA_WATCHDOG_EXE="$<TARGET_FILE:dva_watchdog>"
        DVA_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}")
    add_test(NAME platform.watchdog COMMAND dva_watchdog_smoke)
    set_tests_properties(platform.watchdog PROPERTIES LABELS "leak")
endif()

# ---------------------------------------------------------------- 宿主心跳端到端判据
# 只有 Windows + 壳构建才有外部 watchdog 与 GUI 事件循环。`DVA_CRASH_DIR` 把产物
# 隔离到临时目录：不能拿现场 crash/ 做前后差集——旧命名按 pid，pid 复用会覆盖
# 同名 dump，差集会假绿。判据自己还要证明"watchdog 真的起来过"。
# 2026-11-13 实测：修复前 82/82 次启动都在 +5s 误报一次挂死转储。
if(WIN32 AND DVA_BUILD_UI AND DVA_BUILD_SHELL AND TARGET dva)
    add_test(NAME app.watchdog_heartbeat
        COMMAND ${Python3_EXECUTABLE}
                "${CMAKE_CURRENT_SOURCE_DIR}/watchdog_heartbeat_check.py"
                --dva $<TARGET_FILE:dva>
                --plugins $<TARGET_FILE_DIR:dva_echo_plugin>
                --hold-ms 9000)
    set_tests_properties(app.watchdog_heartbeat PROPERTIES
        LABELS "app;watchdog;slow" TIMEOUT 60)
endif()

# ---------------------------------------------------------------- 崩溃演练（T-ENG-050，仅 Windows）
# GATE-1E 的原文是"故意崩溃能产出可符号化的 dump"。只检查"文件存在且非空"
# 不算——被截断的文件同样非空；这里用 MiniDumpReadDumpStream 解析模块表，
# 证明调试器拿到它以后能定位到崩溃模块。
if(WIN32)
    add_executable(dva_crash_drill crash_drill.cpp)
    target_link_libraries(dva_crash_drill PRIVATE dva::platform dbghelp)
    dva_apply_compile_options(dva_crash_drill)
    target_compile_definitions(dva_crash_drill PRIVATE
        DVA_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}")
    add_test(NAME crash.drill COMMAND dva_crash_drill)
    set_tests_properties(crash.drill PROPERTIES LABELS "fast;crash")
else()
    add_executable(dva_crash_signal_drill crash_signal_drill.cpp)
    target_link_libraries(dva_crash_signal_drill PRIVATE dva::platform)
    dva_apply_compile_options(dva_crash_signal_drill)
    target_compile_definitions(dva_crash_signal_drill PRIVATE
        DVA_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}")
    add_test(NAME crash.signal.drill COMMAND dva_crash_signal_drill)
    set_tests_properties(crash.signal.drill PROPERTIES LABELS "fast;crash")
endif()

# ---------------------------------------------------------------- diag 链（T-ENG-051）
# tail → bundle → check_bundle，输入是 app.minimal_loop 的日志。
add_test(NAME app.diag COMMAND ${CMAKE_COMMAND}
    -DDVA_CLI=$<TARGET_FILE:dva-cli>
    -DCHECK_BUNDLE=${PROJECT_SOURCE_DIR}/tools/check_bundle.py
    -DPython3_EXECUTABLE=${Python3_EXECUTABLE}
    -DLOGS_ROOT=${CMAKE_CURRENT_BINARY_DIR}/logs
    -P ${CMAKE_CURRENT_SOURCE_DIR}/diag_chain.cmake)
set_tests_properties(app.diag PROPERTIES LABELS "fast;app" DEPENDS app.minimal_loop)

# ---------------------------------------------------------------- P5（S0：契约冻结）
#
# 这一批测的是**类型与唯一实现**，不是业务链：区间语义、关闭五态、资源账本、
# 入队 journal、身份三层、批次计数。业务链（SC-*/REC-*）在 S2 之后才接真实数据。
#
# 标签 `application` 是新的：S0 之前没有应用层。`fast` 保证每次 push 都跑，
# `memcheck` 让它进夜间 Valgrind（原生可执行，不需要解释器）。
add_executable(dva_p5_range p5/range_test.cpp)
target_link_libraries(dva_p5_range PRIVATE dva::application)
dva_apply_compile_options(dva_p5_range)
add_test(NAME p5.range COMMAND dva_p5_range)
set_tests_properties(p5.range PROPERTIES LABELS "fast;application;memcheck")

add_executable(dva_p5_shutdown p5/shutdown_test.cpp)
target_link_libraries(dva_p5_shutdown PRIVATE dva::application)
dva_apply_compile_options(dva_p5_shutdown)
add_test(NAME p5.shutdown COMMAND dva_p5_shutdown)
set_tests_properties(p5.shutdown PROPERTIES LABELS "fast;application;memcheck")

add_executable(dva_p5_ledger p5/ledger_test.cpp)
target_link_libraries(dva_p5_ledger PRIVATE dva::application)
dva_apply_compile_options(dva_p5_ledger)
add_test(NAME p5.ledger COMMAND dva_p5_ledger)
set_tests_properties(p5.ledger PROPERTIES LABELS "fast;application;memcheck")

# 归档（S3-02）：F-06 幂等 + F-07 路径。用例自己在临时目录里造文件，
# 不依赖仓库里的任何样本，所以标签里没有 `data`——它每次 push 都该跑。
add_executable(dva_p5_archive p5/archive_test.cpp)
target_link_libraries(dva_p5_archive PRIVATE dva::application)
dva_apply_compile_options(dva_p5_archive)
add_test(NAME p5.archive COMMAND dva_p5_archive)
set_tests_properties(p5.archive PROPERTIES LABELS "fast;contract;application;memcheck")

# 归档场景（S3-03 / S3-04）：SC-03 重启不重放 + SC-10 拷贝失败但分析成功。
add_executable(dva_p5_scenario_s3 p5/scenario_s3_test.cpp)
target_link_libraries(dva_p5_scenario_s3 PRIVATE dva::application)
dva_apply_compile_options(dva_p5_scenario_s3)
add_test(NAME p5.scenario_s3 COMMAND dva_p5_scenario_s3)
set_tests_properties(p5.scenario_s3 PROPERTIES LABELS "fast;contract;application;memcheck")

# 特征注册表（S4-02 / S4-03 / S4-04）：35 项注册表 + 旧列迁移映射 + TestItems.ini。
#
# ★ 两个 `DVA_LEGACY_*` 是**交叉验证的另外两个来源**：注册表的中文名必须同时
#   等于 `FeatureItems.ini` 与 `AnalyseResult.cs` 的常量。只跟自己对账等于把
#   同一张表抄两遍再互相点头，抓不到"注册表被手改错一行"。
#   旧系统源码在仓库里（`DWDataReaderE/`），所以这不是可选依赖。
#
#   **但 `bin/Debug/Config/` 不在仓库里**（构建输出目录，.gitignore 掉了）：
#   两个 ini 原先只存在于"跑过旧程序的那台机器"上，于是这条交叉验证在 CI 上
#   必然红 25 + 8 条（2026-10-29 实测）。所以把两份 ini 逐字节固定到
#   `tests/fixtures/legacy/config/`（`.gitattributes` 里标了 `-text`，UTF-16LE
#   不许被行尾转换动），读**固定副本**；`DVA_LEGACY_CONFIG_DIR` 保留给"本机
#   有真旧系统"时做漂移核对（见用例里的防漂移断言）。
set(DVA_LEGACY_PINNED_CONFIG_DIR "${PROJECT_SOURCE_DIR}/tests/fixtures/legacy/config")
add_executable(dva_p5_feature_registry p5/feature_registry_test.cpp)
target_link_libraries(dva_p5_feature_registry PRIVATE dva::application)
target_compile_definitions(dva_p5_feature_registry PRIVATE
    DVA_LEGACY_CONFIG_DIR="${PROJECT_SOURCE_DIR}/../DWDataReaderE/Net.ProjectPcNh/bin/Debug/Config"
    DVA_LEGACY_CONFIG_PINNED_DIR="${DVA_LEGACY_PINNED_CONFIG_DIR}"
    DVA_LEGACY_MODEL_DIR="${PROJECT_SOURCE_DIR}/../DWDataReaderE/Net.ProjectPcNh/Model")
dva_apply_compile_options(dva_p5_feature_registry)
add_test(NAME p5.feature_registry COMMAND dva_p5_feature_registry)
set_tests_properties(p5.feature_registry PROPERTIES LABELS "fast;contract;application;memcheck")

# 批次协调器（S4-01 / S4-06）：F-08 四情形终态 + F-09 空批次 + F-35 全被拒 vs 全失败
# + M_batch 暂缓展开 + F-34 反饥饿量化上界。
add_executable(dva_p5_batch_coordinator p5/batch_coordinator_test.cpp)
target_link_libraries(dva_p5_batch_coordinator PRIVATE dva::application Threads::Threads)
dva_apply_compile_options(dva_p5_batch_coordinator)
add_test(NAME p5.batch_coordinator COMMAND dva_p5_batch_coordinator)
set_tests_properties(p5.batch_coordinator PROPERTIES LABELS "fast;contract;application;memcheck")

# 批次与特征场景（S4-04 / S4-05）：SC-04b 一通道 3 项失败 + REC-02 20 项交集对账。
add_executable(dva_p5_scenario_s4 p5/scenario_s4_test.cpp)
target_link_libraries(dva_p5_scenario_s4 PRIVATE dva::application)
target_compile_definitions(dva_p5_scenario_s4 PRIVATE
    DVA_LEGACY_CONFIG_DIR="${PROJECT_SOURCE_DIR}/../DWDataReaderE/Net.ProjectPcNh/bin/Debug/Config"
    DVA_LEGACY_CONFIG_PINNED_DIR="${DVA_LEGACY_PINNED_CONFIG_DIR}")
dva_apply_compile_options(dva_p5_scenario_s4)
add_test(NAME p5.scenario_s4 COMMAND dva_p5_scenario_s4)
set_tests_properties(p5.scenario_s4 PROPERTIES LABELS "fast;contract;application;memcheck")

# 对比协调器（S5-02）：F-10 对齐策略缺失 + F-36 kind × 两侧关系 + 任务形态分岔
# + 终态聚合（含"failure_code 按提交顺序取"）+ 提交回滚 + 终态先到的暂存回放。
add_executable(dva_p5_comparison p5/comparison_test.cpp)
target_link_libraries(dva_p5_comparison PRIVATE dva::application Threads::Threads)
dva_apply_compile_options(dva_p5_comparison)
add_test(NAME p5.comparison COMMAND dva_p5_comparison)
set_tests_properties(p5.comparison PROPERTIES LABELS "fast;contract;application;memcheck")

# 对比场景（S5-03）：SC-07 文件对比（两任务 / I-1 / 两 run 两 task / 单侧失败整体失败）
# + SC-08 双通道轴心轨迹（单任务两输入 / 绑定顺序 / 输出轴非时间轴 / 1567 点拒绝）。
add_executable(dva_p5_scenario_s5 p5/scenario_s5_test.cpp)
target_link_libraries(dva_p5_scenario_s5 PRIVATE dva::application Threads::Threads)
dva_apply_compile_options(dva_p5_scenario_s5)
add_test(NAME p5.scenario_s5 COMMAND dva_p5_scenario_s5)
set_tests_properties(p5.scenario_s5 PROPERTIES LABELS "fast;contract;application;memcheck")

add_executable(dva_p5_identity p5/identity_test.cpp)
target_link_libraries(dva_p5_identity PRIVATE dva::application)
dva_apply_compile_options(dva_p5_identity)
add_test(NAME p5.identity COMMAND dva_p5_identity)
set_tests_properties(p5.identity PROPERTIES LABELS "fast;application;memcheck")

add_executable(dva_p5_batch p5/batch_test.cpp)
target_link_libraries(dva_p5_batch PRIVATE dva::application)
dva_apply_compile_options(dva_p5_batch)
add_test(NAME p5.batch COMMAND dva_p5_batch)
set_tests_properties(p5.batch PROPERTIES LABELS "fast;application;memcheck")

# journal 写临时文件：必须落在构建目录，不许写进源码树（否则干净构建检查误判有产物）。
add_executable(dva_p5_journal p5/journal_test.cpp)
target_link_libraries(dva_p5_journal PRIVATE dva::application)
dva_apply_compile_options(dva_p5_journal)
target_compile_definitions(dva_p5_journal PRIVATE
    DVA_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}")
add_test(NAME p5.journal COMMAND dva_p5_journal)
set_tests_properties(p5.journal PROPERTIES LABELS "fast;application;memcheck")

# 统一容差（S0-09，设计 §11.4）。纯头文件，不需要链接应用层；但必须被**编译并执行**——
# 容差文件"只写不测"就等于没有判据：把 1e-9 改成 1e-3 之后所有对账仍然全绿。
# 头文件用 "p5/tolerance.h" 形式包含，所以要把 tests/ 加进搜索路径。
add_executable(dva_p5_tolerance p5/tolerance_test.cpp)
target_include_directories(dva_p5_tolerance PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
dva_apply_compile_options(dva_p5_tolerance)
add_test(NAME p5.tolerance COMMAND dva_p5_tolerance)
set_tests_properties(p5.tolerance PROPERTIES LABELS "fast;application;memcheck")

# ---------------------------------------------------------------- P5-S1 编排骨架
# 任务状态机与终态仲裁（S1-02/03/04）。标签 `contract`：这是 L2 契约层——
# 它验的是"状态与可见性在同一临界区内提交"这类契约，不碰真实数据。
add_executable(dva_p5_task_manager p5/task_manager_test.cpp)
target_link_libraries(dva_p5_task_manager PRIVATE dva::application Threads::Threads)
dva_apply_compile_options(dva_p5_task_manager)
add_test(NAME p5.task_manager COMMAND dva_p5_task_manager)
set_tests_properties(p5.task_manager PROPERTIES LABELS "fast;contract;application;memcheck")

# 事件总线（S1-06）：单投递线程 + 逐订阅者确认 + 退避重投 + 追平。
# 用例里有真实线程与退避，但**不用固定 sleep 等结果**——全部走 `wait_until` 轮询条件。
# 后端容量门与引擎串行化（S3 前置）：非线程安全算子不许并发调。
# 用例里有 4 个真实线程，但判据是"最大并发 = 1"，不是时间——墙钟那条只作辅助。
# ---------------------------------------------------------------- P7-A1：SQLite 门面与 id 分配
#
# 判据（设计 §11 A1）：跨重启单调、两连接并发 200 号唯一、只读/损坏/中文路径三类边界。
# 不依赖 Qt，任何构建配置都要跑——它是 store 层的第一条用例，后面所有仓库都建在它上面。
add_executable(dva_p7_store_id p7/store_id.cpp)
target_link_libraries(dva_p7_store_id PRIVATE dva::store Threads::Threads)
dva_apply_compile_options(dva_p7_store_id)
add_test(NAME p7.store_id COMMAND dva_p7_store_id)
set_tests_properties(p7.store_id PROPERTIES LABELS "fast;contract;store")

# 迁移器（T-STORE-017）：六条规则里四条只能靠"制造异常"证明——库比程序新、
# 中途失败要回滚、迁移前必须备份、版本号必须递增。用例里有 7 组场景。
add_executable(dva_p7_store_migrate p7/store_migrate.cpp)
target_link_libraries(dva_p7_store_migrate PRIVATE dva::store Threads::Threads)
dva_apply_compile_options(dva_p7_store_migrate)
add_test(NAME p7.store_migrate COMMAND dva_p7_store_migrate)
set_tests_properties(p7.store_migrate PROPERTIES LABELS "fast;contract;store")

# 试验项目上下文适配器（设计 §7 / §11 I2）：快照幂等、来源外键二选一、
# UPDATE 打不中不假成功。适配器源码直接编进用例——`dva_app_adapters` 整库
# 带着桥与 JSON 门面，为一张表的写路径把那些全链进来不成比例。
add_executable(dva_p7_test_item_context
               p7/test_item_context.cpp
               ${CMAKE_SOURCE_DIR}/apps/dva/adapters/test_item_context_store.cpp)
target_include_directories(dva_p7_test_item_context PRIVATE ${CMAKE_SOURCE_DIR}/apps/dva)
target_link_libraries(dva_p7_test_item_context PRIVATE dva::store dva::application Threads::Threads)
dva_apply_compile_options(dva_p7_test_item_context)
add_test(NAME p7.test_item_context COMMAND dva_p7_test_item_context)
set_tests_properties(p7.test_item_context PROPERTIES LABELS "fast;contract;store")

# 启动恢复三态（T-STORE-032）：.tmp 删、孤儿移、缺载荷只标记。判据里最要紧的两条是
# "孤儿数据必须还在 _orphan 下"（不是删）与"缺载荷的行必须还在"（不删行）。
add_executable(dva_p7_store_recover p7/store_recover.cpp)
target_link_libraries(dva_p7_store_recover PRIVATE dva::store Threads::Threads)
dva_apply_compile_options(dva_p7_store_recover)
add_test(NAME p7.store_recover COMMAND dva_p7_store_recover)
set_tests_properties(p7.store_recover PROPERTIES LABELS "fast;contract;store")

# 结果写入与崩溃恢复（T-STORE-020/021/032）：往返、幂等、失败原子性、崩溃四连。
# 崩溃四连靠**子进程真 _Exit(9)**，不是 return false 模拟。
add_executable(dva_p7_store_result p7/store_result.cpp)
target_link_libraries(dva_p7_store_result PRIVATE dva::store Threads::Threads)
dva_apply_compile_options(dva_p7_store_result)
add_test(NAME p7.store_result COMMAND dva_p7_store_result)
set_tests_properties(p7.store_result PROPERTIES LABELS "fast;contract;store")

# 结果缓存（S2）：键的规范化 + 库侧的命中/冲突复用/载荷缺失。
# 纯函数与真 SQLite 各一半——键的规则只有单测能穷举，库的行为只有真库能证明。
add_executable(dva_p7_result_cache p7/result_cache.cpp)
target_link_libraries(dva_p7_result_cache PRIVATE dva::application dva::store Threads::Threads)
dva_apply_compile_options(dva_p7_result_cache)
add_test(NAME p7.result_cache COMMAND dva_p7_result_cache)
set_tests_properties(p7.result_cache PROPERTIES LABELS "fast;contract;store")

# 四类故障（设计 §8.3）：只读 / 满盘 / 占用 / 损坏。断言的是**错误码**不是"失败了"——
# 四者的处置完全不同，混成一个码现场就只能猜。
add_executable(dva_p7_store_fault p7/store_fault.cpp)
target_link_libraries(dva_p7_store_fault PRIVATE dva::store Threads::Threads)
dva_apply_compile_options(dva_p7_store_fault)
add_test(NAME p7.store_fault COMMAND dva_p7_store_fault)
set_tests_properties(p7.store_fault PROPERTIES LABELS "fast;contract;store")

# 结果库装配（T-STORE-037）：空目录不装配、新库建+迁移+装配、重开不重复迁移、
# 恢复清 .tmp、垃圾库报 corrupt 且不重建。
add_executable(dva_p7_store_bootstrap p7/store_bootstrap.cpp)
target_link_libraries(dva_p7_store_bootstrap PRIVATE dva::app_adapters dva::store Threads::Threads)
target_include_directories(dva_p7_store_bootstrap PRIVATE ${CMAKE_SOURCE_DIR}/apps/dva)
dva_apply_compile_options(dva_p7_store_bootstrap)
add_test(NAME p7.store_bootstrap COMMAND dva_p7_store_bootstrap)
set_tests_properties(p7.store_bootstrap PROPERTIES LABELS "fast;contract;store")

# 迁移前三件套备份（T-STORE-044 / 设计 §11 I2a）：注入一个未发布的 v2，验证
# "迁移前 manifest.json 存在 → 删载荷回滚 → 该行 payload_state=2、其余完好"，
# 以及"备份失败不迁移""已是最新不重复备份"。
add_executable(dva_p7_store_migration_backup p7/store_migration_backup.cpp)
target_link_libraries(dva_p7_store_migration_backup PRIVATE dva::app_adapters dva::store Threads::Threads)
target_include_directories(dva_p7_store_migration_backup PRIVATE ${CMAKE_SOURCE_DIR}/apps/dva)
target_compile_definitions(dva_p7_store_migration_backup PRIVATE
    DVA_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}")
dva_apply_compile_options(dva_p7_store_migration_backup)
add_test(NAME p7.store_migration_backup COMMAND dva_p7_store_migration_backup)
set_tests_properties(p7.store_migration_backup PROPERTIES LABELS "fast;contract;store")

# 适配器往返（T-STORE-020）：六种 axis kind 逐个、1.0/3.0 逐位相等、特征点配对。
# 它同时是 `.dvres` 那个"只写 uniform_time"缺陷的正面防线。
add_executable(dva_p7_result_adapter p7/result_store_adapter.cpp)
target_link_libraries(dva_p7_result_adapter PRIVATE dva::app_adapters dva::store Threads::Threads)
target_include_directories(dva_p7_result_adapter PRIVATE ${CMAKE_SOURCE_DIR}/apps/dva)
dva_apply_compile_options(dva_p7_result_adapter)
add_test(NAME p7.result_adapter COMMAND dva_p7_result_adapter)
set_tests_properties(p7.result_adapter PROPERTIES LABELS "fast;contract;store")

# 结果明细的特征点查询：t/value 二次筛选 + keyset 游标分页。
add_executable(dva_p7_feature_query p7/feature_query.cpp)
target_link_libraries(dva_p7_feature_query PRIVATE dva::store Threads::Threads)
dva_apply_compile_options(dva_p7_feature_query)
add_test(NAME p7.feature_query COMMAND dva_p7_feature_query)
set_tests_properties(p7.feature_query PROPERTIES LABELS "fast;contract;store")

# run 历史（T-STORE-033）：id 跨重启单调、同一文件两次打开是两个 run、find_meta 逐字段。
add_executable(dva_p7_run_history p7/run_history.cpp)
target_link_libraries(dva_p7_run_history PRIVATE dva::app_adapters dva::store Threads::Threads)
target_include_directories(dva_p7_run_history PRIVATE ${CMAKE_SOURCE_DIR}/apps/dva)
dva_apply_compile_options(dva_p7_run_history)
add_test(NAME p7.run_history COMMAND dva_p7_run_history)
set_tests_properties(p7.run_history PROPERTIES LABELS "fast;contract;store")

# 统计卡"今日"（2026-11-06 事故第 4 步）：按自然日聚合 `source_occurrences`，
# 重开库后答案不变。去重口径（文件数 vs 事件数）是这条用例的核心断言。
add_executable(dva_p7_daily_stats p7/daily_stats.cpp)
target_link_libraries(dva_p7_daily_stats PRIVATE dva::app_adapters dva::store Threads::Threads)
target_include_directories(dva_p7_daily_stats PRIVATE ${CMAKE_SOURCE_DIR}/apps/dva)
dva_apply_compile_options(dva_p7_daily_stats)
add_test(NAME p7.daily_stats COMMAND dva_p7_daily_stats)
set_tests_properties(p7.daily_stats PROPERTIES LABELS "fast;contract;store")

# 七维过滤 + 游标 + 趋势（T-STORE-022/023）：每一维都断言"行数 < 全集且行都符合"。
add_executable(dva_p7_store_query p7/store_query.cpp)
target_link_libraries(dva_p7_store_query PRIVATE dva::app_adapters dva::store Threads::Threads)
target_include_directories(dva_p7_store_query PRIVATE ${CMAKE_SOURCE_DIR}/apps/dva)
dva_apply_compile_options(dva_p7_store_query)
add_test(NAME p7.store_query COMMAND dva_p7_store_query)
set_tests_properties(p7.store_query PROPERTIES LABELS "fast;contract;store")

# 「保存后需要重启」的判据表：哪些项改了要点名提示、哪些是热切换不该惊动用户。
# 头文件在 apps/dva（与 store_query 同一套路），所以只链 app_adapters。
add_executable(dva_p7_settings_restart_items p7/settings_restart_items.cpp)
target_link_libraries(dva_p7_settings_restart_items PRIVATE dva::app_adapters)
target_include_directories(dva_p7_settings_restart_items PRIVATE ${CMAKE_SOURCE_DIR}/apps/dva)
dva_apply_compile_options(dva_p7_settings_restart_items)
add_test(NAME p7.settings_restart_items COMMAND dva_p7_settings_restart_items)
set_tests_properties(p7.settings_restart_items PROPERTIES LABELS "fast;contract;ui")

# 文件清单的持久域（T-STORE-019）：三种排序键各自的游标、五个过滤维度、非法区间。
add_executable(dva_p7_file_query p7/file_query.cpp)
target_link_libraries(dva_p7_file_query PRIVATE dva::app_adapters dva::store Threads::Threads)
target_include_directories(dva_p7_file_query PRIVATE ${CMAKE_SOURCE_DIR}/apps/dva)
dva_apply_compile_options(dva_p7_file_query)
add_test(NAME p7.file_query COMMAND dva_p7_file_query)
set_tests_properties(p7.file_query PROPERTIES LABELS "fast;contract;store")

# 最近文件表的持久域（2026-11-09 用户反馈：表里只有本次运行的文件）：
# 今日窗口（闭区间）、按身份去重、终结状态优先、失败行从身份键取回文件名/大小。
add_executable(dva_p7_recent_files p7/recent_files.cpp)
target_link_libraries(dva_p7_recent_files PRIVATE dva::app_adapters dva::store Threads::Threads)
target_include_directories(dva_p7_recent_files PRIVATE ${CMAKE_SOURCE_DIR}/apps/dva)
dva_apply_compile_options(dva_p7_recent_files)
add_test(NAME p7.recent_files COMMAND dva_p7_recent_files)
set_tests_properties(p7.recent_files PROPERTIES LABELS "fast;contract;store")

# 备份/恢复（P7-A5 / T-STORE-025）：三件套、manifest 最后写、CRC 真在比、WAL 一致快照。
add_executable(dva_p7_store_backup p7/store_backup.cpp)
target_link_libraries(dva_p7_store_backup PRIVATE dva::app_adapters dva::store Threads::Threads)
target_include_directories(dva_p7_store_backup PRIVATE ${CMAKE_SOURCE_DIR}/apps/dva)
dva_apply_compile_options(dva_p7_store_backup)
add_test(NAME p7.store_backup COMMAND dva_p7_store_backup)
set_tests_properties(p7.store_backup PROPERTIES LABELS "fast;contract;store")

# 端到端重启恢复（P7-A2.5-5 / T-STORE-038）：**两个可执行文件、同一份源码**。
#
# 为什么必须换进程：同一进程里 `query()` 读回来只能证明"连接还能用"，证明不了
# "数据落了盘"。而"一个 exe + 两个 ctest 名"会让 `DVA_TEST_ID`（编译期）与 ctest 名
# 不一致——证据目录名必须等于 ctest 名，所以拆成两个 target、用编译定义选入口。
#
# 第二段依赖第一段的产物（同一个结果目录 + 期望文件）。`DEPENDS` 只保证顺序，
# 不保证第一段成功——第一段失败时第二段也会红，两处红指向同一件事，这正是我们要的。
set(DVA_P7_RESTART_DIR "${CMAKE_BINARY_DIR}/p7_restart")
set(DVA_P7_RESTART_EXPECT "${CMAKE_BINARY_DIR}/p7_restart.expect.bin")

add_executable(dva_p7_restart_write p7/restart_recovery.cpp)
target_link_libraries(dva_p7_restart_write PRIVATE
    dva::app_adapters dva::store Threads::Threads)
target_include_directories(dva_p7_restart_write PRIVATE ${CMAKE_SOURCE_DIR}/apps/dva)
dva_test_plugin_paths(dva_p7_restart_write)
dva_apply_compile_options(dva_p7_restart_write)
add_test(NAME p7.restart_write
    COMMAND dva_p7_restart_write "${DVA_P7_RESTART_DIR}" "${DVA_P7_RESTART_EXPECT}")
set_tests_properties(p7.restart_write PROPERTIES
    LABELS "store;restart;data"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    ENVIRONMENT "${DVA_DXD_TEST_ENV}"
    SKIP_RETURN_CODE 77
    TIMEOUT 300)

add_executable(dva_p7_restart_read p7/restart_recovery.cpp)
target_compile_definitions(dva_p7_restart_read PRIVATE DVA_PHASE_READ=1)
target_link_libraries(dva_p7_restart_read PRIVATE
    dva::app_adapters dva::store Threads::Threads)
target_include_directories(dva_p7_restart_read PRIVATE ${CMAKE_SOURCE_DIR}/apps/dva)
dva_test_plugin_paths(dva_p7_restart_read)
dva_apply_compile_options(dva_p7_restart_read)
add_test(NAME p7.restart_read
    COMMAND dva_p7_restart_read "${DVA_P7_RESTART_DIR}" "${DVA_P7_RESTART_EXPECT}")
set_tests_properties(p7.restart_read PROPERTIES
    LABELS "store;restart;data"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    ENVIRONMENT "${DVA_DXD_TEST_ENV}"
    SKIP_RETURN_CODE 77
    DEPENDS p7.restart_write
    TIMEOUT 120)

add_executable(dva_p5_backend_gate p5/backend_gate_test.cpp)
target_link_libraries(dva_p5_backend_gate PRIVATE dva::application Threads::Threads)
dva_apply_compile_options(dva_p5_backend_gate)
add_test(NAME p5.backend_gate COMMAND dva_p5_backend_gate)
set_tests_properties(p5.backend_gate PROPERTIES LABELS "fast;contract;application")

add_executable(dva_p5_eventbus p5/eventbus_test.cpp)
target_link_libraries(dva_p5_eventbus PRIVATE dva::application Threads::Threads)
dva_apply_compile_options(dva_p5_eventbus)
add_test(NAME p5.eventbus COMMAND dva_p5_eventbus)
set_tests_properties(p5.eventbus PROPERTIES LABELS "fast;contract;application;memcheck")

# 调度器（S1-05）：单派发器 + 每类工作线程、六行表穷举、反饥饿、全满 CPU。
# 最后一个用例测进程 CPU 时间，故单列一个标签 `perf`——`memcheck` 下也照跑。
add_executable(dva_p5_scheduler p5/scheduler_test.cpp)
target_link_libraries(dva_p5_scheduler PRIVATE dva::application Threads::Threads)
dva_apply_compile_options(dva_p5_scheduler)
add_test(NAME p5.scheduler COMMAND dva_p5_scheduler)
set_tests_properties(p5.scheduler PROPERTIES LABELS "fast;contract;application;memcheck;perf")

# 关闭流程（S1-07）：五态转移矩阵穷举、九步排空、阻塞是稳定状态、不自旋不挂死。
# 期限/轮询/兜底都按**真实时间**，所以用 SteadyClock，并且每个用例的兜底都压到几十毫秒。
add_executable(dva_p5_shutdown_controller p5/shutdown_controller_test.cpp)
target_link_libraries(dva_p5_shutdown_controller PRIVATE dva::application Threads::Threads)
dva_apply_compile_options(dva_p5_shutdown_controller)
add_test(NAME p5.shutdown_controller COMMAND dva_p5_shutdown_controller)
set_tests_properties(p5.shutdown_controller PROPERTIES LABELS "fast;contract;application;memcheck")

# 前进性看门狗（S1，F-24 / I-10）。阈值边界、只报一次、心跳防误报、卡死任务不拖住别人。
add_executable(dva_p5_watchdog p5/watchdog_test.cpp)
target_link_libraries(dva_p5_watchdog PRIVATE dva::application Threads::Threads)
dva_apply_compile_options(dva_p5_watchdog)
add_test(NAME p5.watchdog COMMAND dva_p5_watchdog)
set_tests_properties(p5.watchdog PROPERTIES LABELS "fast;contract;application;memcheck")

# 诊断端口 → 日志适配器（S1-01/S1-08）。这一条跨层：`application` 的端口 +
# `apps/dva/adapters` 的实现 + `platform::Log`。它同时是"适配器真的被调用"的证据。
add_executable(dva_p5_diagnostics_adapter p5/diagnostics_adapter_test.cpp)
target_link_libraries(dva_p5_diagnostics_adapter PRIVATE dva::app_adapters)
dva_apply_compile_options(dva_p5_diagnostics_adapter)
add_test(NAME p5.diagnostics_adapter COMMAND dva_p5_diagnostics_adapter)
set_tests_properties(p5.diagnostics_adapter PROPERTIES LABELS "fast;contract;application;memcheck")

# 证据生成器（S1-09）。它自己也是一个 `dva_p5_*` 目标，所以下面那段注入也会
# 作用到它身上——它把真实证据写到 `docs/status/p5/p5.evidence/`，而内部用例
# 用的是临时目录与显式的 dirty 参数，两件事互不干扰。
add_executable(dva_p5_evidence p5/evidence_test.cpp)
target_include_directories(dva_p5_evidence PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/p5)
dva_apply_compile_options(dva_p5_evidence)
add_test(NAME p5.evidence COMMAND dva_p5_evidence)
set_tests_properties(p5.evidence PROPERTIES LABELS "fast;contract;application;memcheck")

# --------------------------------------------------- P5-S2 数据层（L3）
#
# reader 适配器（S2-01）：一文件一实例、RAII 关闭、F-05 计数。
# 标签 `data;dxd`：需要插件 + SDK + 真实样本三者齐备。缺任一项返回 77
# （ctest 的真 SKIP），**不是**打印 [SKIP] 再返回 0——后者在 ctest 眼里就是
# Passed，于是没有 SDK 的机器会把整个数据层报成绿（§11.8 纪律 1）。
add_executable(dva_p5_reader_adapter p5/reader_adapter_test.cpp)
target_link_libraries(dva_p5_reader_adapter PRIVATE dva::app_adapters)
dva_apply_compile_options(dva_p5_reader_adapter)
add_test(NAME p5.reader_adapter
    COMMAND dva_p5_reader_adapter
            $<TARGET_FILE:dva_io_dxd>
            ${PROJECT_SOURCE_DIR}/../data/dxd/my_data_zhongjian.dxd)
set_tests_properties(p5.reader_adapter PROPERTIES
    LABELS "data;dxd;application"
    ENVIRONMENT "${DVA_DXD_TEST_ENV}"
    SKIP_RETURN_CODE 77)

# 文件准入（S2-02，F-02 / F-51 / I-12）。纯逻辑，不需要 SDK：文件系统与时钟
# 都是注入的假实现，所以它属于 `fast` 层，进 product-gates 而不是 nightly。
add_executable(dva_p5_file_admission p5/file_admission_test.cpp)
target_link_libraries(dva_p5_file_admission PRIVATE dva::application Threads::Threads)
dva_apply_compile_options(dva_p5_file_admission)
add_test(NAME p5.file_admission COMMAND dva_p5_file_admission)
set_tests_properties(p5.file_admission PROPERTIES LABELS "fast;contract;application;memcheck")

# `NativeDirectoryProbe` 的实测（S2-02 的适配器侧）。
#
# 它必须存在的原因：`mtime` 换算曾是**非确定性**的（每次调用重采样纪元差，
# 实测 1 µs 抖动、单次命中约 5%），症状是"同一份代码有时 1 红有时 3 红"。
# 这类缺陷只能靠"连续 stat 64 次必须一致"这种断言钉住，逻辑单测用假 probe
# 永远测不到。同时也测反向：改写后 mtime 必须变——否则把 mtime 写死也能过。
# 只碰自己造的小文件，不依赖 `data/dxd`，所以是 `fast` 层。
add_executable(dva_p5_directory_probe p5/directory_probe_test.cpp)
target_link_libraries(dva_p5_directory_probe PRIVATE dva::application Threads::Threads)
dva_apply_compile_options(dva_p5_directory_probe)
add_test(NAME p5.directory_probe COMMAND dva_p5_directory_probe)
set_tests_properties(p5.directory_probe PROPERTIES LABELS "fast;contract;application;memcheck")

# 解析服务（S2-03，F-52 / F-53 / F-33 / F-31）。假 reader 才能造出 partial 与
# 中途变化，所以是纯逻辑的 `fast` 层；真实 .dxd 的端到端在 S2-08。
add_executable(dva_p5_ingestion_service p5/ingestion_service_test.cpp)
target_link_libraries(dva_p5_ingestion_service PRIVATE dva::application Threads::Threads)
dva_apply_compile_options(dva_p5_ingestion_service)
add_test(NAME p5.ingestion_service COMMAND dva_p5_ingestion_service)
set_tests_properties(p5.ingestion_service PROPERTIES LABELS "fast;contract;application;memcheck")

# 分析服务八步校验（S2-04，F-44 / F-45 / F-46 / F-30 / SC-09）。
# 依赖真实的 TaskManager + Scheduler（提交链要真的走到入队），所以比纯单测重一点。
add_executable(dva_p5_analysis_service p5/analysis_service_test.cpp)
target_link_libraries(dva_p5_analysis_service PRIVATE dva::application Threads::Threads)
dva_apply_compile_options(dva_p5_analysis_service)
add_test(NAME p5.analysis_service COMMAND dva_p5_analysis_service)
set_tests_properties(p5.analysis_service PROPERTIES LABELS "fast;contract;application;memcheck")

# M10 执行后端（S2-05，F-16 / N-01）。
# 不依赖真实插件：假租约在 `invoke` 回调内部**主动尝试卸载**，
# 用行为而不是写法来证明"租约期间插件不被卸载"。
add_executable(dva_p5_execution_backend p5/execution_backend_test.cpp)
target_link_libraries(dva_p5_execution_backend PRIVATE dva::application)
dva_apply_compile_options(dva_p5_execution_backend)
add_test(NAME p5.execution_backend COMMAND dva_p5_execution_backend)
set_tests_properties(p5.execution_backend PROPERTIES LABELS "fast;contract;application;memcheck")

# M11 结果组装（S2-06，F-18/F-19/F-20/F-55）。
# 依赖真实的 TaskManager + ResultStore：四段链路的后两段（stage / commit）
# 必须真的走到，否则 F-55 ⑦ 的"published 为空"没有断言对象。
add_executable(dva_p5_result_assembler p5/result_assembler_test.cpp)
target_link_libraries(dva_p5_result_assembler PRIVATE dva::application)
dva_apply_compile_options(dva_p5_result_assembler)
add_test(NAME p5.result_assembler COMMAND dva_p5_result_assembler)
set_tests_properties(p5.result_assembler PROPERTIES LABELS "fast;contract;application;memcheck")

# `.dvres` 落盘（S2-07，E2 ①②③④）。
# 链接 `dva::app_adapters`：适配器在 apps 层（要写文件），application 层不许。
# 用例自己会**再起一个进程**读回（`--verify`），所以它不是纯内存测试。
add_executable(dva_p5_dvres_store p5/dvres_store_test.cpp)
target_link_libraries(dva_p5_dvres_store PRIVATE dva::app_adapters)
dva_apply_compile_options(dva_p5_dvres_store)
add_test(NAME p5.dvres_store COMMAND dva_p5_dvres_store)
set_tests_properties(p5.dvres_store PROPERTIES LABELS "fast;contract;persistence;memcheck")

# 单任务端到端（S2-08，E1/E2 + REC-03/04/05 + F-05）。
# 需要真实 `.dxd` + SDK，所以是 `data` 层（nightly，且必须先 `git lfs pull`）。
# 缺任一项返回 77（真 SKIP），不是"打印 [SKIP] 然后返回 0"。
add_executable(dva_p5_e2e_single_task p5/e2e_single_task_test.cpp)
target_link_libraries(dva_p5_e2e_single_task PRIVATE dva::app_adapters)
dva_apply_compile_options(dva_p5_e2e_single_task)
add_test(NAME p5.e2e_single_task
    COMMAND dva_p5_e2e_single_task
            $<TARGET_FILE:dva_io_dxd>
            ${PROJECT_SOURCE_DIR}/../data/dxd/my_data_zhongjian.dxd
            ${CMAKE_CURRENT_BINARY_DIR}/e2e_out)
set_tests_properties(p5.e2e_single_task PROPERTIES
    LABELS "data;dxd;application;e2e"
    ENVIRONMENT "${DVA_DXD_TEST_ENV}"
    SKIP_RETURN_CODE 77)

# S2 场景用例（S2-08 后半：SC-02 / SC-04a / SC-05 / SC-06）。
#
# 同样是 `data` 层：这四个场景的靶子只在**真实文件**上才出现（正在变长的
# 文件、损坏文件、异步通道），假数据写出来会全绿而一个缺陷都不碰。
# 工作目录放在构建树里，每次运行自己清子目录，避免上一轮的半写入文件
# 让"首次观察"变成"已观察过"。
add_executable(dva_p5_scenario_s2 p5/scenario_s2_test.cpp)
target_link_libraries(dva_p5_scenario_s2 PRIVATE dva::app_adapters)
dva_apply_compile_options(dva_p5_scenario_s2)
add_test(NAME p5.scenario_s2
    COMMAND dva_p5_scenario_s2
            $<TARGET_FILE:dva_io_dxd>
            ${PROJECT_SOURCE_DIR}/../data/dxd/my_data_zhongjian.dxd
            ${CMAKE_CURRENT_BINARY_DIR}/scenario_out)
set_tests_properties(p5.scenario_s2 PROPERTIES
    LABELS "data;dxd;application;e2e"
    ENVIRONMENT "${DVA_DXD_TEST_ENV}"
    SKIP_RETURN_CODE 77)

# 链接了 app_adapters 的目标都要能把 `dva_dxd_rehearsal` 当"同目录兄弟"找到
# （见上面的 dva_deploy_rehearsal_for）。
foreach(_t dva_p5_diagnostics_adapter dva_p5_reader_adapter
          dva_p5_dvres_store dva_p5_e2e_single_task dva_p5_scenario_s2)
    dva_deploy_rehearsal_for(${_t})
endforeach()

# ---------------------------------------------------------------- P5-S6：监控会话（M1）
# F-40/F-41/F-51/F-39/F-01 是注入层；SC-01/SC-03/SC-09/SC-11/SC-12 在 scenario_s6。
#
# **必须定义在下面的证据注入循环之前**：那个循环用
# `get_property(... BUILDSYSTEM_TARGETS)` 取"已经声明过的目标"，晚于循环声明的
# 目标拿不到 `DVA_TEST_ID`，表现为用例跑绿但 `run.json` 写不出来
# （`[evidence] 未写：invalid test_id:` 空串）。这不是"证据可有可无"，
# 而是 GATE-P5-12/15 会因此找不到目录。
add_executable(dva_p5_monitor_session p5/monitor_session_test.cpp)
target_link_libraries(dva_p5_monitor_session PRIVATE dva::application Threads::Threads)
target_compile_definitions(dva_p5_monitor_session PRIVATE
    DVA_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}")
dva_apply_compile_options(dva_p5_monitor_session)
add_test(NAME p5.monitor_session COMMAND dva_p5_monitor_session)
set_tests_properties(p5.monitor_session PROPERTIES LABELS "fast;inject;application;memcheck")

# 基线可观测 / 准入口径（2026-11-06 现场事故 ①② 的回归靶子）：
# 启动前已存在的文件被跳过时必须有计数与事件；`admitted` 必须是文件数而不是
# 入队尝试次数。两者都不改变 M1 的策略语义，只是把"发生了什么"变成可查事实。
add_executable(dva_p5_baseline_report p5/baseline_report_test.cpp)
target_link_libraries(dva_p5_baseline_report PRIVATE dva::application Threads::Threads)
dva_apply_compile_options(dva_p5_baseline_report)
add_test(NAME p5.baseline_report COMMAND dva_p5_baseline_report)
set_tests_properties(p5.baseline_report PROPERTIES LABELS "fast;contract;application")

# ---------------------------------------------------------------- P5-S6：场景层
# SC-01 / SC-03 / SC-12（跨会话）与 SC-11 + F-37 + F-38（关闭）。同样必须在
# 证据注入循环之前声明，否则拿不到 `DVA_TEST_ID`。
add_executable(dva_p5_scenario_s6 p5/scenario_s6_test.cpp)
target_link_libraries(dva_p5_scenario_s6 PRIVATE dva::application Threads::Threads)
target_compile_definitions(dva_p5_scenario_s6 PRIVATE
    DVA_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}")
dva_apply_compile_options(dva_p5_scenario_s6)
add_test(NAME p5.scenario_s6 COMMAND dva_p5_scenario_s6)
set_tests_properties(p5.scenario_s6 PROPERTIES LABELS "fast;contract;application;memcheck")

# ---------------------------------------------------------------- P5-S6：浸泡（L5）
# 默认 30 分钟（设计 §11.8 L5），`DVA_SOAK_MINUTES` 可缩短用于本地冒烟。
# **缩短的运行不得作为门禁证据**：`run.json` 的 `duration_ms` 会如实记录，
# 用例自身也会把"没跑满"判红。
#
# 跑在哪：**只在 nightly**。product-gates 的两处 ctest 都带 `-LE soak` 明确排除
# ——每次 push 付 30 分钟会把反馈时间从几分钟拖成 40 分钟，而浸泡要证的是
# "长时间运行不退化"，一天一次的统计意义就够了。
# 这条口径由 `tools/check_workflows.py` 的 R5（product-gates 必须排除 soak）与
# R6（nightly 必须跑 soak）守着：只写注释是守不住的——2026-10-29 之前这里就写着
# "只在 nightly 里跑"，而 product-gates 用的是裸 `ctest`，于是它一直在 push 里跑。
add_executable(dva_p5_soak p5/soak_test.cpp)
target_link_libraries(dva_p5_soak PRIVATE dva::application Threads::Threads)
target_compile_definitions(dva_p5_soak PRIVATE
    DVA_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}")
dva_apply_compile_options(dva_p5_soak)
add_test(NAME p5.soak COMMAND dva_p5_soak)
set_tests_properties(p5.soak PROPERTIES LABELS "soak;application" TIMEOUT 2400)

# --------------------------------------------------- P5 证据注入（§11.7，S1-09）
#
# 每个 `dva_p5_*` 目标自动拿到三样东西：
#   * `DVA_TEST_ID`：由 target 名反推（`dva_p5_task_manager` → `p5.task_manager`），
#     与 ctest 里的用例名一致——**目录名、ctest 名、证据名是同一个字符串**，
#     这样门禁按 `p5_gates` 的用例名就能找到证据，不需要第三张映射表。
#   * `DVA_GIT_COMMIT` / `DVA_GIT_DIRTY`：**配置期**取值。
#     配置期干净、构建后改文件时宏仍说"干净"——这是假阳性方向，所以
#     `p5_gates.py` 收集证据时必须再核一次 `git status` 与 HEAD（S1-10）。
#     这里不假装它是实时值。
#   * `DVA_EVIDENCE_ROOT`：绝对路径。用例的工作目录是构建树，
#     相对路径会把证据写进 `build/`——那正好是"看起来有证据、门禁找不到"的形态。
execute_process(
    COMMAND git rev-parse HEAD
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    OUTPUT_VARIABLE _dva_git_commit
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)
execute_process(
    COMMAND git status --porcelain
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    OUTPUT_VARIABLE _dva_git_status
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)
# **证据目录本身不算脏**：跑用例、跑门禁都会写新的 `<test_id>/<ts>/run.json`，
# 把它们当成"代码改动"会让下一轮永远写不出证据（实测踩过两次：门禁跑完 → 树脏 →
# 下次 configure 看到脏 → 拒绝写证据 → 门禁 not_run）。
#
# **P5 的证据目录也算**（2026-11-02，A2.5-4 踩到）：P7 的轮次要重跑
# `p5.ingestion_service` / `p5.result_assembler`（构造签名变了就得重跑，设计 §10.4），
# 而那些 run 目录是**未跟踪**的 → configure 看到 `?? dva/docs/status/p5/…` → 判脏 →
# 整轮证据全被拒。只放行 `docs/status/p5|p7/` 两处；`docs/` 下其他任何改动仍然算脏。
string(REPLACE "\n" ";" _dva_status_lines "${_dva_git_status}")
set(_dva_status_rest "")
foreach(_dva_line IN LISTS _dva_status_lines)
    if(_dva_line STREQUAL "")
        continue()
    endif()
    if(_dva_line MATCHES "docs/status/p5/" OR _dva_line MATCHES "docs/status/p7/")
        continue()
    endif()
    string(APPEND _dva_status_rest "${_dva_line}\n")
endforeach()
set(_dva_git_status "${_dva_status_rest}")

if(_dva_git_status STREQUAL "" AND NOT _dva_git_commit STREQUAL "")
    set(_dva_git_dirty 0)
else()
    # 取不到 git（不是仓库、没装 git）也按脏处理：举证责任在"证明干净"这一侧。
    set(_dva_git_dirty 1)
endif()
if(_dva_git_commit STREQUAL "")
    set(_dva_git_commit "unknown")
endif()

function(dva_p5_evidence target)
    string(REGEX REPLACE "^dva_p5_" "p5." _test_id "${target}")
    # `tests/p5/` 进 include 路径，用例里统一写 `#include "evidence.h"`——
    # 不写 `p5/evidence.h`，否则"能不能编译"就取决于本目录是否恰好也是 include 路径。
    target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/p5)
    target_compile_definitions(${target} PRIVATE
        DVA_TEST_ID="${_test_id}"
        DVA_GIT_COMMIT="${_dva_git_commit}"
        DVA_GIT_DIRTY=${_dva_git_dirty}
        DVA_EVIDENCE_ROOT="${CMAKE_SOURCE_DIR}/docs/status/p5")
endfunction()

get_property(_dva_all_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(_t IN LISTS _dva_all_targets)
    if(_t MATCHES "^dva_p5_")
        dva_p5_evidence(${_t})
    endif()
endforeach()

# --------------------------------------------------- P7 证据注入（同 P5 的纪律）
#
# 与 P5 的差别只有两处：证据根是 `docs/status/p7`，以及 test_id 前缀是 `p7.`。
# 其余（脏工作区不写、target 必须在注入循环之前声明、目录名=ctest 名=证据名）
# 完全沿用——两套规则会让门禁与用例各自演化，最后谁都不认谁。
function(dva_p7_evidence target)
    string(REGEX REPLACE "^dva_p7_" "p7." _test_id "${target}")
    target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/p5)
    target_compile_definitions(${target} PRIVATE
        DVA_TEST_ID="${_test_id}"
        DVA_GIT_COMMIT="${_dva_git_commit}"
        DVA_GIT_DIRTY=${_dva_git_dirty}
        DVA_EVIDENCE_ROOT="${CMAKE_SOURCE_DIR}/docs/status/p7")
endfunction()

get_property(_dva_all_targets_p7 DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(_t IN LISTS _dva_all_targets_p7)
    if(_t MATCHES "^dva_p7_")
        dva_p7_evidence(${_t})
    endif()
endforeach()

# ---------------------------------------------------------------- P6（S1 起）
#
# 与 P5 同一套证据机制（`evidence.h`），只是根目录不同：
# `docs/status/p6/<test_id>/<ts>/run.json`。**复用 p5 目录的头**而不是复制一份——
# 复制就会有两份 evidence.h，改一处忘另一处（R3 知识重复）。
function(dva_p6_evidence target)
    string(REGEX REPLACE "^dva_p6_" "p6." _test_id "${target}")
    target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/p5)
    target_compile_definitions(${target} PRIVATE
        DVA_TEST_ID="${_test_id}"
        DVA_GIT_COMMIT="${_dva_git_commit}"
        DVA_GIT_DIRTY=${_dva_git_dirty}
        DVA_EVIDENCE_ROOT="${CMAKE_SOURCE_DIR}/docs/status/p6")
endfunction()

# P6-S1 契约测试：`PlotSpec` 的不变量 I-1…I-7、I-9…I-11（设计 §3.7）。
# 只链接 dva::domain —— 这个目标能编能跑，就证明 PlotSpec 不依赖 application。
add_executable(dva_p6_plot_spec p6/plot_spec_test.cpp)
target_link_libraries(dva_p6_plot_spec PRIVATE dva::domain)
dva_apply_compile_options(dva_p6_plot_spec)
dva_p6_evidence(dva_p6_plot_spec)
add_test(NAME p6.plot_spec COMMAND dva_p6_plot_spec)
set_tests_properties(p6.plot_spec PROPERTIES LABELS "fast;contract;domain")

# P6-S3 显示采样：A-1…A-4 与 B-1…B-4（设计 §6.5）。
#
# **直接编 `src/ui/display/DisplaySampler.cpp`，不链 `dva::ui`**：采样器本身
# 只依赖 std（这是刻意的设计——纯函数才测得动逐桶断言）。链 `dva::ui` 会把
# Qt/Qwt 拖进来，于是这个测试在没有 Qt 的机器上就跑不了，而它根本不需要 Qt。
add_executable(dva_p6_display_sampler
    p6/display_sampler_test.cpp
    ${PROJECT_SOURCE_DIR}/src/ui/display/DisplaySampler.cpp
    ${PROJECT_SOURCE_DIR}/src/ui/display/ReadoutHit.cpp
)
target_include_directories(dva_p6_display_sampler PRIVATE ${PROJECT_SOURCE_DIR}/src/ui)
target_link_libraries(dva_p6_display_sampler PRIVATE dva::domain)
dva_apply_compile_options(dva_p6_display_sampler)
dva_p6_evidence(dva_p6_display_sampler)
# P6-S5 诊断矩阵（§4.3 码表 × §12 情形，GATE-P6-08）。纯 domain，不链 Qt。
add_executable(dva_p6_diagnostics p6/diagnostics_test.cpp)
target_link_libraries(dva_p6_diagnostics PRIVATE dva::domain)
dva_apply_compile_options(dva_p6_diagnostics)
dva_p6_evidence(dva_p6_diagnostics)
add_test(NAME p6.diagnostics COMMAND dva_p6_diagnostics)
set_tests_properties(p6.diagnostics PROPERTIES LABELS "fast;contract;domain")

add_test(NAME p6.display_sampler COMMAND dva_p6_display_sampler)
set_tests_properties(p6.display_sampler PROPERTIES LABELS "fast;contract;ui")

# P6-S4 生命周期（设计 §9.3.3 的 7 条）。**需要 Qt/Qwt**，所以只在 DVA_BUILD_UI=ON 时注册：
# 没有 UI 构建的机器上这条测试不存在，`p6_gates --only interaction` 会是 not_run（不是 fail）。
if(DVA_BUILD_UI)
    add_executable(dva_p6_interaction p6/interaction_test.cpp)
    # 只链 dva::ui：它已经把 Qt5::Widgets 作为 PUBLIC 依赖带出来了。
    # 这里**不能**直接写 Qt5::Widgets——`dva_require_qt()` 在 DVA_BUILD_UI 块里调用，
    # 而那个块在 add_subdirectory(tests) **之后**，此刻 Qt5::Widgets 还不存在。
    # 需要具体宿主类型（render_to / set_render_budget_ms 是 S5 才加的测试钩子）
    # 私有头 `QwtPlotHost.h` 还依赖 `display/DisplaySeries.h`（同层私有头），
    # 所以两个目录都要在 include 路径上。
    target_include_directories(dva_p6_interaction PRIVATE
        ${PROJECT_SOURCE_DIR}/src/ui/qwt
        ${PROJECT_SOURCE_DIR}/src/ui)
    target_link_libraries(dva_p6_interaction PRIVATE dva::ui)
    dva_apply_compile_options(dva_p6_interaction)
    # 落到 `bin/<config>/`，与 Qt / qwt / Ela 的运行时 DLL 同目录。
    #
    # 只把 qwt.dll 拷到 `tests/Release/` **不够**：qwt.dll 自己依赖 Qt5*.dll，
    # 而 Windows 解析依赖时先看 exe 目录。实测（2026-10-31）：qwt.dll 拷过去之后
    # 仍然报「找不到 qwt.dll」——那其实是它依赖的 Qt5Widgets.dll 找不到。
    # 真正的判据是"整个运行时集合在同一目录"，所以用统一的输出目录。
    dva_set_runtime_output(dva_p6_interaction)
add_dependencies(dva_p6_interaction dva_bin)
    dva_p6_evidence(dva_p6_interaction)
    add_test(NAME p6.interaction COMMAND dva_p6_interaction)
    set_tests_properties(p6.interaction PROPERTIES LABELS "fast;ui;interaction")

    # G4 跨线程桥（T-VIEW-019）：槽必须落在 GUI 线程；页面先销毁不许崩。
    add_executable(dva_p6_async_bridge p6/async_bridge_test.cpp)
    target_link_libraries(dva_p6_async_bridge PRIVATE dva::plot_bridge Qt5::Core)
    dva_apply_compile_options(dva_p6_async_bridge)
    dva_p6_evidence(dva_p6_async_bridge)
    add_test(NAME p6.async_bridge COMMAND dva_p6_async_bridge)
    set_tests_properties(p6.async_bridge PROPERTIES LABELS "fast;ui;async")

    # P7-A2.5-5 的最后一格：**重启后能重绘**。库 → 产品绑定表 → spec → 离屏渲染。
    #
    # 放这里而不是 tests/p7 的 headless 段：`PlotSpecBuilder` 与渲染器要 Qt + Qwt，
    # 而无 Qt 的构建（CI 默认 job）编不了它。这是能力边界，不是遗漏——
    # "数据还在"那一段由 `p7.restart_write` / `p7.restart_read` 在 headless 里覆盖。
    #
    # 证据仍走 `dva_p7_evidence`（test_id = `p7.restart_redraw`），所以它在
    # `docs/status/p7/` 下有自己的 run.json——台账勾 T-STORE-038 时要的就是它。
    add_executable(dva_p7_restart_redraw p7/restart_redraw.cpp)
    target_include_directories(dva_p7_restart_redraw PRIVATE ${CMAKE_SOURCE_DIR}/apps/dva)
    target_link_libraries(dva_p7_restart_redraw PRIVATE dva::app_adapters dva::ui dva::qwt)
    dva_apply_compile_options(dva_p7_restart_redraw)
    dva_set_runtime_output(dva_p7_restart_redraw)
add_dependencies(dva_p7_restart_redraw dva_bin)
    dva_p7_evidence(dva_p7_restart_redraw)
    add_test(NAME p7.restart_redraw
        COMMAND dva_p7_restart_redraw "${CMAKE_BINARY_DIR}/p7_restart_redraw")
    set_tests_properties(p7.restart_redraw PROPERTIES
        LABELS "p7;ui;acceptance"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
        TIMEOUT 120)
endif()

# P9-S0：GUI 探针（T-UI-015）。只在壳层接入打开时存在——没接 Ela 的机器上
# `p9_gates --only ela-build` 必须是 not_run（不是 fail），与 P6 的 interaction 同理。
if(DVA_BUILD_UI AND DVA_BUILD_SHELL)
    add_subdirectory(p9)
endif()

# ---------------------------------------------------------------- 引擎路由（T-UI-020）
# 不需要 Qt、不需要插件：纯逻辑，任何构建都能跑。
add_executable(dva_engine_router_test engine_router_test.cpp)
target_link_libraries(dva_engine_router_test PRIVATE dva::app_adapters)
dva_apply_compile_options(dva_engine_router_test)
add_test(NAME engine.router COMMAND dva_engine_router_test)
set_tests_properties(engine.router PROPERTIES LABELS "fast;engine")

# ---------------------------------------------------------------- MCR 端到端（T-MAT-015/016）
#
# 只在壳层构建里存在：它走 `OfflineWorkflow`（`ui::shell::IOfflineWorkflow` 的实现），
# 而那个接口的头文件在 `src/ui/shell`。没有 MCR 的机器上返回 77（Skipped），
# **不伪装成通过**——`mcr.e2e` 在 CI 的 Linux job 上必然是 Skipped，那是正确结论。
if(DVA_BUILD_UI AND DVA_BUILD_SHELL)
    add_executable(dva_mcr_e2e mcr_e2e.cpp)
    target_link_libraries(dva_mcr_e2e PRIVATE
        dva::app_adapters dva::offline_workflow dva::ui_shell dva::pipeline_view)
    dva_apply_compile_options(dva_mcr_e2e)
    add_test(NAME mcr.e2e COMMAND dva_mcr_e2e)
    set_tests_properties(mcr.e2e PROPERTIES
        LABELS "slow;engine;mcr"
        SKIP_RETURN_CODE 77
        # 路径由环境变量给：CTest 的工作目录是构建树，而目录/插件在源码树与
        # `plugins/<name>/<config>/` 下。用 $<TARGET_FILE:> 才不会随构建目录名漂移。
        # `DVA_MCR_WORKER` 必须给**绝对路径**：CTest 的工作目录是构建树，
        # 而 `mcr_worker.exe` 在 `bin/<config>/`。靠 PATH 找会落到另一个副本上
        # （那个副本旁边没有 plotAnalysisNative.dll → CLR 报"找不到程序集"）。
        ENVIRONMENT "DVA_E2E_CATALOG=${PROJECT_SOURCE_DIR}/ops/catalog.json;DVA_E2E_PLUGIN=$<TARGET_FILE:dva_engine_matlab>;DVA_MCR_WORKER=$<TARGET_FILE:mcr_worker>;DVA_E2E_M2C_PLUGIN=$<TARGET_FILE:dva_engine_m2c>")
endif()
