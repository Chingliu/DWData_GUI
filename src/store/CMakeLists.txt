# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# store 层：SQLite 门面 + 迁移 + 仓库实现（P7-A1 起）。
#
# 依赖纪律（dependency-rules.json 的 store 白名单）：
#   domain / store / third_party / std
# **没有 application** —— 所以端口（`IRunHistoryQuery` 等）的实现不在这里，
# 而在 `apps/dva/adapters/`（DEV-039）。store 只做"SQL + domain 类型"的仓库。

# ---------------------------------------------------------------- DDL 内嵌
#
# v1 的 DDL 事实源是 `docs/specs/schema-v1-*.sql`（冻结物 F-4）。这里在 configure 期
# 把它读成 raw string 生成一个头文件，编译进二进制。
#
# 为什么不手抄进 .cpp：抄一份就有两份事实源，而它们一定会漂移——漂移那天不报错，
# 只在某个用户的库上少一列。门禁比对 .sql，编进去的也是 .sql，同源。
function(dva_embed_sql sql_path var_name file_name)
    if(NOT EXISTS "${sql_path}")
        message(FATAL_ERROR
            "找不到 schema 事实源：${sql_path}\n"
            "它是 P7 的冻结物 F-4（docs/specs/schema-v1-*.sql），不能缺。")
    endif()
    file(READ "${sql_path}" _sql_text)
    set(_out "${CMAKE_CURRENT_BINARY_DIR}/${file_name}")
    file(WRITE "${_out}"
        "// 由 CMake 从 ${sql_path} 生成，勿手改。\n"
        "// 改 DDL 请改那份 .sql，然后重新 configure。\n"
        "#pragma once\n"
        "namespace dva {\nnamespace store {\n"
        "inline constexpr const char *${var_name} = R\"DVA_SQL(\n${_sql_text}\n)DVA_SQL\";\n"
        "} // namespace store\n} // namespace dva\n")
    # 把 .sql 登记成 configure 依赖（2026-11-09）。
    #
    # 上面是 configure 期的 `file(READ)` + `file(WRITE)`，**不是**构建期规则：不登记
    # 依赖的话，改完 .sql 直接 `cmake --build` 只会重编用到这个头的 .cpp，而头文件
    # 还是上一次 configure 的内容——新 SQL 根本没编进二进制，构建却是全绿的。
    # 2026-11-09 实测：v4 的谓词从 `< 1e15` 收紧成区间，重建后 `SchemaV4ResultsSql.h`
    # 里仍是旧谓词，直到手动 configure。这类"改了没生效且不报错"只能靠 CMake 自己
    # 比对时间戳来防。
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${sql_path}")
    set(${var_name}_FILE "${_out}" PARENT_SCOPE)
endfunction()

dva_embed_sql("${PROJECT_SOURCE_DIR}/docs/specs/schema-v1-results.sql"
              kSchemaV1ResultsSql SchemaV1ResultsSql.h)
dva_embed_sql("${PROJECT_SOURCE_DIR}/docs/specs/schema-v1-system.sql"
              kSchemaV1SystemSql SchemaV1SystemSql.h)
# v2 不是"新建库"的 DDL，而是 v1 之上的增量迁移（设计 §7.1）：
# 只加表/加列，不回填历史行（G-2）。
dva_embed_sql("${PROJECT_SOURCE_DIR}/docs/specs/schema-v2-results.sql"
              kSchemaV2ResultsSql SchemaV2ResultsSql.h)
# v3 也不是新建库：只加两个索引，给源数据页统计卡按时间窗聚合用（见 .sql 头注释）。
dva_embed_sql("${PROJECT_SOURCE_DIR}/docs/specs/schema-v3-results.sql"
              kSchemaV3ResultsSql SchemaV3ResultsSql.h)
# v4 同样不是新建库：只做数据修正（离线导入漏写的终结状态 + files 时间单位），
# 不加表/列/索引。见 .sql 头注释。
dva_embed_sql("${PROJECT_SOURCE_DIR}/docs/specs/schema-v4-results.sql"
              kSchemaV4ResultsSql SchemaV4ResultsSql.h)
# v5 也不是新建库：加一列缓存键 + 一个部分唯一索引（结果缓存，见 .sql 头注释）。
dva_embed_sql("${PROJECT_SOURCE_DIR}/docs/specs/schema-v5-results.sql"
              kSchemaV5ResultsSql SchemaV5ResultsSql.h)

add_library(dva_store STATIC
    Database.cpp
    FeatureQuery.cpp
    FileQuery.cpp
    IdSequence.cpp
    Migration.cpp
    Payload.cpp
    Recovery.cpp
    ResultQuery.cpp
    ResultRepository.cpp
    RunRepository.cpp
    UserRepository.cpp
    Schema.cpp
    ${kSchemaV1ResultsSql_FILE}
    ${kSchemaV1SystemSql_FILE}
    ${kSchemaV2ResultsSql_FILE}
    ${kSchemaV3ResultsSql_FILE}
    ${kSchemaV4ResultsSql_FILE}
    ${kSchemaV5ResultsSql_FILE}
)
add_library(dva::store ALIAS dva_store)

target_include_directories(dva_store
    PUBLIC "${PROJECT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_BINARY_DIR}"   # 生成头所在目录
)

# `dva::sqlite` 是 PRIVATE：`sqlite3.h` 不许出现在 store 的公开头里（T-STORE-014），
# 所以链接关系也不必传染给使用方。静态库的最终链接由 CMake 的 $<LINK_ONLY> 补齐。
target_link_libraries(dva_store PRIVATE dva::sqlite)

dva_apply_compile_options(dva_store)
