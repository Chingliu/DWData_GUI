# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# SQLite 3.45.0 的 CMake 目标（P7-A1 / T-STORE-015）。
# 版本与路径只有本文件一个事实源，别处不要再写 include 路径或编译宏。
#
#   include(${CMAKE_SOURCE_DIR}/dva/third_party/sqlite.cmake)
#   target_link_libraries(dva_store PRIVATE dva::sqlite)
#
# ## 为什么是 STATIC 而不是 INTERFACE
#
# SQLite 是 amalgamation：一个 9 MB 的 .c，必须编译。头文件模式在这里不成立。
#
# ## 为什么单独一个 target，而不是把 sqlite3.c 塞进 dva_store
#
# 三条理由，都是踩过的：
#   1. **告警**：本项目 GCC 侧开 -Werror、MSVC 侧开 /W4。第三方源码不归我们修，
#      一次上游升级不该让产品构建红。独立 target 才能给它 -w / /W0。
#   2. **编译时间**：9 MB 单 TU 编一次要几十秒。独立 target 只在它自己变了时重编，
#      改我们自己的代码不会连带重编它。
#   3. **分层**：`arch_check` 只看 `src/store` 与 `include/dva/store`。把 sqlite3.c
#      放进 src/store 会让它被当成我们的代码扫（而且它 include 了 stdio 之外的一堆东西）。
#
# ## 编译宏：关掉不需要的能力 = 关掉攻击面
#
# 每个宏后面写清"为什么"，因为下一个想加宏的人需要知道边界在哪。

if(TARGET dva::sqlite)
    return()
endif()

set(DVA_SQLITE_ROOT "${CMAKE_CURRENT_LIST_DIR}/sqlite-3.45.0")

if(NOT EXISTS "${DVA_SQLITE_ROOT}/sqlite3.c")
    message(FATAL_ERROR
        "找不到 vendored SQLite：${DVA_SQLITE_ROOT}/sqlite3.c\n"
        "检查 dva/third_party/sqlite-3.45.0 是否完整（见同目录 README.dva.md）。")
endif()

add_library(dva_sqlite STATIC "${DVA_SQLITE_ROOT}/sqlite3.c")
add_library(dva::sqlite ALIAS dva_sqlite)

target_include_directories(dva_sqlite SYSTEM PUBLIC "${DVA_SQLITE_ROOT}")

target_compile_definitions(dva_sqlite PRIVATE
    # 多线程安全（serialized 模式）。P7 §5.7 用 SQLITE_OPEN_FULLMUTEX 打开连接，
    # 这个宏是它的前提；关掉会让"绕过 mutex 也不会炸"这条承诺失效。
    SQLITE_THREADSAFE=1

    # 禁止 `"字符串"` 被当成标识符（SQLite 的历史坑）。开着它，
    # 一个拼错的列名会报错而不是变成一个字符串常量——静默错值的典型来源。
    SQLITE_DQS=0

    # 不加载外部扩展。我们不提供扩展接口，开着只是多一条任意代码执行的路。
    SQLITE_OMIT_LOAD_EXTENSION=1

    # 外键默认打开。P7 的复合外键（results → channels）是数据完整性的一半，
    # 依赖每个连接自己 `PRAGMA foreign_keys=ON` 会漏（忘了就是静默不校验）。
    SQLITE_DEFAULT_FOREIGN_KEYS=1

    # 库内默认 5 秒忙等，与 §5.1 的 busy_timeout 一致。连接打开时仍会显式设置一次，
    # 这里是"忘设也不会立刻 busy"的兜底。
    SQLITE_DEFAULT_BUSY_TIMEOUT=5000
)

# 第三方源码的告警一律关掉（见文件头第 1 条理由）。
if(MSVC)
    target_compile_options(dva_sqlite PRIVATE /W0)
else()
    target_compile_options(dva_sqlite PRIVATE -w)
endif()

# 不继承全局的 -Werror / /WX：万一将来有人把全局选项改成 INTERFACE 传播，
# 这一行保证 SQLite 仍然不参与。
set_target_properties(dva_sqlite PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON
)

# **运行时库必须与其余 target 一致（动态 /MD）**。
#
# 不加这一行的实测症状：C 源码默认按 `/MT` 编，而 C++ 侧是 `/MD`，链接时 LNK4098
# 警告，进程启动即 `0xC0000409`（两个 CRT 副本，异常/线程的运行时状态不共享）。
# 告警是 warning 不是 error，所以它不会拦住构建——只会在跑用例时炸，
# 且炸的位置看起来与 SQLite 毫无关系。
if(MSVC)
    set_property(TARGET dva_sqlite PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
endif()
