# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# 内存检查接线（T-ENG-048 的夜间门禁）。
#
# 为什么单独一个模块、而不是在 workflow 里写 `ctest -T memcheck -D...`：
# ctest 的 `-D` 只接受 dashboard 变量（NightlyStartTime 之类），
# MEMORYCHECK_COMMAND 这类配置项它根本不看。真正的取值链路是
#
#   configure 期 CMake 缓存 → 生成期写入 DartConfiguration.tcl → ctest 读取
#
# 而 DartConfiguration.tcl 又只由 include(CTest) 生成。三者缺一，`ctest -T memcheck`
# 就报 "Memory checker (MemoryCheckCommand) not set" 或 "Cannot find
# DartConfiguration.tcl"——**2026-10-24 实测，之前 nightly.yml 就是这么红的**。
#
# 所以：本模块在 configure 期把命令/参数/suppression 一次性钉进缓存，
# 顶层再 include(CTest)。nightly 只需要 -DDVA_MEMCHECK=ON。

option(DVA_MEMCHECK "把测试套件接到 Valgrind memcheck（夜间门禁，仅 Linux）" OFF)

if(DVA_MEMCHECK)
    if(WIN32)
        # Windows 的泄漏检查走 heob（tools/heob_run.sh）+ CRT 差分（Debug），
        # 没有 Valgrind。这里显式拒绝，避免"开了个假的"。
        message(FATAL_ERROR
            "DVA_MEMCHECK 只支持 Linux/Valgrind。Windows 请用 tools/heob_run.sh"
            "（ADR-0002：Windows 不建 CI job）。")
    endif()

    find_program(DVA_VALGRIND_EXECUTABLE NAMES valgrind)
    if(NOT DVA_VALGRIND_EXECUTABLE)
        message(FATAL_ERROR
            "找不到 valgrind。麒麟/CI 容器里先 `apt-get install -y valgrind`，"
            "或用 -DDVA_VALGRIND_EXECUTABLE=/path/to/valgrind 指定。")
    endif()

    # 这三个变量是 CTest 模块生成 DartConfiguration.tcl 的输入，必须进缓存。
    set(MEMORYCHECK_COMMAND "${DVA_VALGRIND_EXECUTABLE}" CACHE FILEPATH
        "Valgrind 可执行文件（DVA_MEMCHECK=ON 时由本模块钉住）" FORCE)
    # 只把 definite/indirect 当缺陷：still-reachable 是 glibc/pthread 的常态，
    # 把它算缺陷会让门禁永远红，最后所有人都学会忽略它。
    set(MEMORYCHECK_COMMAND_OPTIONS
        "--leak-check=full --show-leak-kinds=definite,indirect --errors-for-leak-kinds=definite,indirect --track-origins=yes --error-exitcode=42"
        CACHE STRING "Valgrind 参数（suppression 见 MEMORYCHECK_SUPPRESSIONS_FILE）" FORCE)
    get_filename_component(DVA_MEMCHECK_SUPP
        "${CMAKE_CURRENT_LIST_DIR}/../tests/valgrind.supp" ABSOLUTE)
    set(MEMORYCHECK_SUPPRESSIONS_FILE "${DVA_MEMCHECK_SUPP}"
        CACHE FILEPATH "Valgrind suppression 台账（每条必须带到期阶段）" FORCE)

    message(STATUS "dva memcheck: ${MEMORYCHECK_COMMAND}")
    message(STATUS "dva memcheck suppressions: ${MEMORYCHECK_SUPPRESSIONS_FILE}")
endif()
