# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# 统一编译选项（T-ENG-010 / T-ENG-015）。
#
# 为什么集中在这里：P0 的两个 CMakeLists 各写了一套 if(MSVC)/else()，
# 已经开始漂移（一个带 -ffp-contract=off，另一个没有）。选项只有一份事实源，
# target 通过 dva_apply_compile_options() 接入，新增 target 不可能"忘了加"。
#
# 三条硬规则：
#   1. GCC 专属参数不许外溢到 MSVC（反之亦然）——用 COMPILER_ID 生成表达式隔离；
#   2. 数值可复现优先：禁 fast-math、禁 FP 收缩，否则算法层两次运行结果不同；
#   3. MSVC 必须 /utf-8：源码是无 BOM 的 UTF-8 且含中文，按代码页 936 解析时
#      中文字节里的 0x5C 会被当成续行符，把下一行吞掉（P0 实测踩过）。
#      **/wd4819 与 /utf-8 是绑定的**：见下，删 /utf-8 前先看 tools/check_msvc_utf8.py。

if(TARGET dva_compile_options)
    return()
endif()

add_library(dva_compile_options INTERFACE)
add_library(dva::compile_options ALIAS dva_compile_options)

target_compile_features(dva_compile_options INTERFACE cxx_std_17)

target_compile_definitions(dva_compile_options INTERFACE
    # 平台宏只在这里出现一次；业务代码用这些宏，不许自己 #ifdef _WIN32。
    $<$<PLATFORM_ID:Windows>:DVA_OS_WINDOWS=1>
    $<$<PLATFORM_ID:Linux>:DVA_OS_LINUX=1>
)

target_compile_options(dva_compile_options INTERFACE
    # ---- 共同 ----
    $<$<CXX_COMPILER_ID:MSVC>:/utf-8>
    # /wd4819 只压「执行字符集为 UTF-8」那一类噪声，不动 /utf-8 本身。
    #
    # /utf-8 = /source-charset:utf-8 + /execution-charset:utf-8。后者会把窄字符串
    # 字面量编成 UTF-8 字节，MSVC 19.29 因此对**每个含中文的窄字面量**发一次
    # C4819，报「代码页(0)」；2026-11-06 全量构建实测 635 条，全部是这一类
    # （中文注释不报、源文件已按 UTF-8 正确解码）。它与「没开 /utf-8、按 936
    # 读 UTF-8 文件」的 C4819（代码页 936、文件级一次）是两种来源、共用一个号。
    #
    # 代价：一旦有人删掉 /utf-8，编译器再无症状——中文按 ACP 读、0x5C 吞行、
    # 字符串字节全错，构建照样绿。所以「/utf-8 真的在编译命令行里」由
    # `tools/check_msvc_utf8.py` 独立守（检查生成树 vcxproj + CL.command.*.tlog），
    # 它的负向自测在 tools/tests/test_check_msvc_utf8.py，CI 每次 PR 都跑。
    # 删这一行或删 /utf-8 之前，先想清楚门禁会不会红。
    $<$<CXX_COMPILER_ID:MSVC>:/wd4819>
    $<$<CXX_COMPILER_ID:MSVC>:/permissive->
    # ---- GCC / Clang ----
    $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall>
    $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wextra>
    $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wpedantic>
    $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-fno-fast-math>
    $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-ffp-contract=off>
)

# 警告当错误只在 CI 打开：本地开发时第三方头的告警会淹掉真正的信号，
# 而 CI 必须是干净的（否则告警会越积越多，直到没人看）。
option(DVA_WERROR "把警告当错误（CI 默认开）" OFF)
if(DVA_WERROR)
    target_compile_options(dva_compile_options INTERFACE
        $<$<CXX_COMPILER_ID:MSVC>:/WX>
        $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Werror>)
endif()

# ---------------------------------------------------------------- sanitizer（T-ENG-047）
# AGENTS §17.2：ASan 只用于测试构建，绝不进发布。默认 OFF，显式 -DDVA_SANITIZE=ON 打开。
# MSVC ASan 没有 LeakSanitizer 且仅 Win10+（win7pro 里跑不了）；Linux 用 ASan+UBSan。
option(DVA_SANITIZE "启用 ASan+UBSan（仅测试构建，绝不进发布）" OFF)
if(DVA_SANITIZE)
    target_compile_options(dva_compile_options INTERFACE
        # MSVC：ASan 需要关闭增量链接；忽略 CRT混合告警由项目层处理。
        $<$<CXX_COMPILER_ID:MSVC>:/fsanitize=address>
        $<$<CXX_COMPILER_ID:MSVC>:/INCREMENTAL:NO>
        $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-fsanitize=address,undefined>
        $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-fno-omit-frame-pointer>
    )
    target_link_options(dva_compile_options INTERFACE
        $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-fsanitize=address,undefined>
    )
    # CMake 侧的"真的开了"信号：编译期可断言，防止"以为开了其实没开"的假绿灯。
    # GCC/Clang 侧还有编译器自带的 __SANITIZE_ADDRESS__，两层互相印证。
    target_compile_definitions(dva_compile_options INTERFACE DVA_SANITIZE_ACTIVE=1)
endif()

# ---------------------------------------------------------------- 调试符号（T-ENG-050）
# 崩溃转储本身不含符号：没有同一构建的 PDB / .debug，dump 拿到手也只剩一串地址。
# 所以"符号按 build id 归档"的前提是**构建里真的产出了符号**——2026-10-24 实测
# Release 默认构建 0 个 .pdb，归档工具再对也没东西可归档。
# 默认 ON：这是产品能力，不是调试便利；要关掉得显式 -DDVA_SYMBOLS=OFF。
option(DVA_SYMBOLS "生成调试符号（崩溃 dump 符号化的前提）" ON)
if(DVA_SYMBOLS)
    target_compile_options(dva_compile_options INTERFACE
        $<$<CXX_COMPILER_ID:MSVC>:/Zi>
        $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-g>)
    target_link_options(dva_compile_options INTERFACE
        $<$<CXX_COMPILER_ID:MSVC>:/DEBUG>
        $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-g>)
endif()

# 给 target 用的便捷函数：链接 dva::compile_options 即获得上述全部选项。
function(dva_apply_compile_options target)
    target_link_libraries(${target} PRIVATE dva::compile_options)
endfunction()

# ---------------------------------------------------------------- 插件导出面（设计 §5.2）
#
# 每个插件只允许导出 `dva_module_entry`。MSVC 靠 `__declspec(dllexport)` 天然满足，
# ELF 上必须显式收口，而且要**两道**：
#
#   1. `CXX_VISIBILITY_PRESET hidden` 必须设在**真正编译代码的 target** 上。用 OBJECT
#      库组织源码时，设在 SHARED target 上完全不起作用——麒麟 2026-10-27 实测：
#      dva_engine_m2c.so 因此导出了 961 个符号（pocketfft、libsvm、dva::json 全在里面）。
#   2. 光靠 hidden 不够：`std::vector<...>::_M_realloc_insert` 这类模板实例化仍会漏成
#      weak 全局符号（libdva_io_dxd.so 漏了 5 个）。所以 ELF 上再加 version script 把
#      导出面钉成白名单，`local: *` 兜底，不依赖"编译器这次没漏"。
#
# 函数对 OBJECT 库只设属性（OBJECT 库没有链接步骤，加 link option 会直接报错），
# 对 SHARED 库额外加版本脚本——所以两类 target 都可以直接调它。
function(dva_apply_plugin_visibility target)
    set_target_properties(${target} PROPERTIES
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN YES)
    get_target_property(_dva_kind ${target} TYPE)
    if(_dva_kind STREQUAL "SHARED_LIBRARY" AND UNIX AND NOT APPLE)
        target_link_options(${target} PRIVATE
            "-Wl,--version-script=${PROJECT_SOURCE_DIR}/cmake/plugin_exports.map")
    endif()
endfunction()

# 把 Qwt 的运行时 DLL 复制到可执行文件旁边。
#
# 为什么必须有这条规则：`dva::qwt` 是 UNKNOWN IMPORTED 目标，只带 `.lib`，
# **没有任何规则在部署 `qwt.dll`**。2026-10-31 实测：`bin/Release/qwt.dll` 是
# 手工拷的（和插件那次同一个形态），而 `tests/Release/` 从来没有过它 ——
# 于是 `dva_p6_interaction.exe` 双击就报「找不到 qwt.dll」。
# "在开发机上一直能用"只说明那台机器上有人拷过一次，换台机器/重配就没了。
function(dva_copy_qwt_runtime target)
    if(NOT WIN32)
        return()
    endif()
    # qwt7（三 target）：`DVA_QWT_RUNTIME_TARGETS` 由 `third_party/qwt7.cmake` 给出。
    # 6.3.0 只有一个 `dva_qwt`，走下面那支。
    #
    # **必须遍历**：qwt7 拆成 qwtcore/qwtplot/qwtplot3d 三个 DLL，只拷 qwtplot.dll 时
    # 症状是"进程直接消失"（Windows 找不到依赖 DLL 不弹框，自动化里看不到）。
    if(TARGET dva_qwtplot)
        # qwt7 的三个 target 已经把产物**直接输出到** `${CMAKE_BINARY_DIR}/bin`
        # （见 `third_party/qwt7.cmake` 的 `_dva_qwt7_apply_common`），与
        # `dva_set_runtime_output()` 给可执行文件选的目录是同一个。
        #
        # 所以这里**什么都不用做**。曾经写成 POST_BUILD 逐个拷贝，实测在
        # 3 个 DLL × N 个目标并行时撞文件锁：`copy_if_different` 报
        # "Error copying file"，MSB3073 把整棵树判红。
        return()
    endif()
    # 树内编译时没有 `QWT_LIBRARY`（那是 `find_library` 的产物），直接从 target 拿 dll。
    if(TARGET dva_qwt)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:dva_qwt>" "$<TARGET_FILE_DIR:${target}>"
            COMMENT "qwt.dll -> $<TARGET_FILE_DIR:${target}>")
        return()
    endif()
    if(NOT DEFINED QWT_LIBRARY)
        return()
    endif()
    get_filename_component(_dva_qwt_dir "${QWT_LIBRARY}" DIRECTORY)
    set(_dva_qwt_dll "")
    foreach(_cand "${_dva_qwt_dir}/qwt.dll" "${_dva_qwt_dir}/qwt-qt5.dll")
        if(EXISTS "${_cand}")
            set(_dva_qwt_dll "${_cand}")
        endif()
    endforeach()
    if(_dva_qwt_dll STREQUAL "")
        message(WARNING
            "dva_copy_qwt_runtime(${target}): 在 ${_dva_qwt_dir} 找不到 qwt.dll；"
            "运行时会报「找不到 qwt.dll」")
        return()
    endif()
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${_dva_qwt_dll}" "$<TARGET_FILE_DIR:${target}>"
        COMMENT "qwt.dll -> $<TARGET_FILE_DIR:${target}>")
endfunction()

# 可执行文件落到 <build>/bin/<config>。
# 为什么需要：app 用"同目录找 dva_watchdog.exe"来拉起外部兜底，而构建树默认把
# 每个可执行文件放在各自的子目录里（apps/dva/Release vs apps/dva-watchdog/Release），
# 于是"同目录"在开发机上永远不成立——这类布局差异只能靠构建系统抹平，
# 不能让产品代码去猜构建树结构。安装布局本来就是同目录。
function(dva_set_runtime_output target)
    set_target_properties(${target} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    # 顺带把 qwt.dll 放到 exe 旁边：不这么做，"开发机上能用"就只意味着
    # 那台机器上有人手工拷过一次（见 `dva_copy_qwt_runtime` 的注释）。
    dva_copy_qwt_runtime(${target})
endfunction()

# 插件产物额外复制一份到 `<build>/bin/<config>/plugins/`（产品布局）。
#
# 为什么需要：`dva.exe` 默认在 `./plugins` 找插件（双击运行时 CWD 是 exe 所在目录），
# 而构建树把每个库放在 `plugins/<name>/<config>/` 下。2026-10-31 实测：
# `bin/Release/plugins/` 里那两个 dll 是**手工拷的**（mtime 比构建产物早一天），
# 没有任何构建规则在产出它们——换台机器/重配一次就少插件，而"少插件"在现场表现为
# "某个分析入口是灰的"，没人会想到是构建布局问题。
#
# 只做**复制**，不改 `*_OUTPUT_DIRECTORY`：`tests/p9/*.cpp` 里按
# `plugins/<name>/<config>/` 硬编码了加载路径（12 处），改输出目录会一起打断。
function(dva_copy_plugin_to_bin target)
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/plugins"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:${target}>"
            "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/plugins/$<TARGET_FILE_NAME:${target}>"
        COMMENT "plugin -> bin/$<CONFIG>/plugins")
    # 每个插件都登记进 `dva_bin` 的运行时清单：只要构建过插件，`dva_bin`
    # 就会随之重建，`bin/<cfg>/plugins/` 不会停留在"少一个插件"的旧状态。
    if(TARGET dva_bin)
        add_dependencies(dva_bin ${target})
    endif()
endfunction()

# ---------------------------------------------------------------- 运行时清单
#
# `bin/<cfg>/` 里除可执行文件外还有三类东西：`ops/*.json`、`config/*.ini`
# 与 `plugins/*.dll`。前两类原先挂在 `dva` 的 POST_BUILD 上——**只构建
# `dva_p9_*` 或只构建某个插件时它们不会就位**，于是"配置缺失/插件缺失"
# 在只跑测试的构建里必然出现，而且看起来像产品缺陷。
#
# 这里把它们收成一个真正的目标：`dva_bin` 不产出文件，只负责把三类东西
# 摆好。谁依赖 `dva_bin`（可执行文件、插件、ctest 的夹具），谁就能拿到完整
# 的运行时目录。用法：
#
#   add_dependencies(<target> dva_bin)     # 构建 <target> 前先把 bin/ 摆好
#
# 必须在 `ops/`、`config/` 的源文件存在时调用；两者都是仓库里的源文件。
function(dva_add_runtime_manifest)
    if(TARGET dva_bin)
        return()
    endif()
    add_custom_target(dva_bin ALL
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/ops"
            "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/config"
            "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/plugins"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${PROJECT_SOURCE_DIR}/ops/catalog.json"
            "${PROJECT_SOURCE_DIR}/ops/plot-bindings.json"
            "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/ops"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${PROJECT_SOURCE_DIR}/config/TestItems.ini"
            "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/config"
        COMMENT "运行时清单 -> bin/$<CONFIG>/{ops,config,plugins}"
        VERBATIM)
endfunction()
