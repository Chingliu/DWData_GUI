# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# app.diag 测试的执行链（cmake -P，跨平台）：tail → bundle → check_bundle。
# 输入优先用 app.minimal_loop 真实跑出来的会话日志（ctest DEPENDS 保证顺序）。
#
# 为什么还要自造会话：`DEPENDS` 只保证"同时跑时排在后面"，不保证"它真的跑过"。
# 干净目录里单跑 `ctest -R app.diag` 时没有会话日志，测试会以一个难懂的错误
# 失败（2026-10-24 审核记录）。这里在找不到会话时合成一个最小会话，
# 让本测试自带输入——真实日志能拿到就用真实的。

if(NOT DVA_CLI OR NOT CHECK_BUNDLE OR NOT LOGS_ROOT)
    message(FATAL_ERROR "缺参数：需要 -DDVA_CLI= -DCHECK_BUNDLE= -DLOGS_ROOT=")
endif()

set(BUNDLE_DIR "${LOGS_ROOT}/diag-bundle")
file(REMOVE_RECURSE "${BUNDLE_DIR}")

file(GLOB _entries LIST_DIRECTORIES true "${LOGS_ROOT}/*")
set(_have_session FALSE)
foreach(_entry IN LISTS _entries)
    if(IS_DIRECTORY "${_entry}")
        set(_have_session TRUE)
    endif()
endforeach()

if(NOT _have_session)
    set(_synthetic "${LOGS_ROOT}/19700101-000000-1")
    file(MAKE_DIRECTORY "${_synthetic}")
    file(WRITE "${_synthetic}/dva.log"
        "{\"ts\":\"1970-01-01T00:00:00.000Z\",\"lvl\":\"info\",\"cat\":\"app\",\"event\":\"app.start\",\"msg\":\"synthetic session for diag chain\"}\n"
        "{\"ts\":\"1970-01-01T00:00:00.001Z\",\"lvl\":\"info\",\"cat\":\"app\",\"event\":\"app.plugins_none\",\"msg\":\"synthetic\"}\n"
        "{\"ts\":\"1970-01-01T00:00:00.002Z\",\"lvl\":\"info\",\"cat\":\"app\",\"event\":\"app.stop\",\"msg\":\"synthetic\"}\n")
    message(STATUS "diag chain: 没有真实会话日志，使用合成会话 ${_synthetic}")
endif()

execute_process(
    COMMAND "${DVA_CLI}" diag tail --logs-root "${LOGS_ROOT}" --last 3
    RESULT_VARIABLE rc
    OUTPUT_VARIABLE out
    ERROR_VARIABLE err)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "diag tail 失败 rc=${rc}: ${err}")
endif()
# "0 events" 说明会话目录存在但日志是空的——tail 读到了空气，链条再往下走也没意义。
if(out MATCHES " 0 events")
    message(FATAL_ERROR "diag tail 读到 0 条事件：会话日志为空（${LOGS_ROOT}）")
endif()

execute_process(
    COMMAND "${DVA_CLI}" diag bundle --logs-root "${LOGS_ROOT}" --out "${BUNDLE_DIR}"
    RESULT_VARIABLE rc
    OUTPUT_VARIABLE out
    ERROR_VARIABLE err)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "diag bundle 失败 rc=${rc}: ${err}")
endif()

execute_process(
    COMMAND "${Python3_EXECUTABLE}" "${CHECK_BUNDLE}" --bundle "${BUNDLE_DIR}"
    RESULT_VARIABLE rc
    OUTPUT_VARIABLE out
    ERROR_VARIABLE err)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "check_bundle 失败 rc=${rc}: ${out} ${err}")
endif()

message(STATUS "diag chain OK")
