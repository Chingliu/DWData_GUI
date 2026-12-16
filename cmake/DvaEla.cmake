# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# ElaWidgetTools 接入包装（T-UI-001，P9 详细设计 §2.4 / §3.6）。
#
# **为什么不 add_subdirectory 上游根工程**：上游根 `CMakeLists.txt` 用
#
#   SET(QT_SDK_DIR D:/Qt/5.15.2/msvc2019_64 CACHE PATH "QT SDK DIR" FORCE)
#   SET(CMAKE_INSTALL_PREFIX ${CMAKE_SOURCE_DIR}/Install/${QT_VERSION} CACHE PATH ... FORCE)
#
# 两条 `FORCE` 会在**每次 configure** 覆盖调用方传入的值：开发机的 Qt 路径被改掉、
# 安装前缀被指到 submodule 里。CI 上表现为"找不到 Qt"，开发机上表现为"装进了仓库"。
#
# 所以这里只 add_subdirectory **库目录**，并把上游根工程替我们做的四件事补齐：
#
#   1. `QT_VERSION_MAJOR`（库 CMakeLists 用它拼 `Qt${QT_VERSION_MAJOR}::Widgets`）；
#   2. MSVC 的 `/utf-8`（上游写在根工程；丢了就 C2001「常量中有换行符」）；
#   3. **`AUTOMOC` / `AUTORCC`**（上游写在根工程；丢了会在**链接期**炸
#      `undefined reference to vtable for ElaXxx` / `staticMetaObject`——
#      P9 详细设计 §2.4 的代码块**漏了这一条**，见 docs/status/P9-S0-NOTES.md 的 N-1）；
#   4. 产物落点（DLL 与 dva.exe 同目录，见 §3.6.1 的运行时查找策略）。
#
# 纪律（与 `dva_require_qt()` 同理）：
#   * **必须是 `macro`**：`QT_VERSION_MAJOR` 要落在调用者作用域里，且 add_subdirectory
#     的目录属性（AUTOMOC 等）需要在调用方目录生效；
#   * 不设全局 `CMAKE_CXX_STANDARD`（§3.6.2）——库目录自己设 17，DVA 侧由
#     `dva_apply_compile_options()` 按 target 施加；
#   * 不改 submodule 里的任何文件（硬规则 13.11）。

# 离线/内网逃生口：把 ElaWidgetTools 拷到本机后传 -DDVA_ELA_DIR=<该路径>。
set(DVA_ELA_DIR "" CACHE PATH
    "ElaWidgetTools 源码根目录（留空 = 用 third_party/ElaWidgetTools 子模块）")

# 子模块锁定的提交（与 .gitmodules / licenses.json 的 `2.0.0+aae58f5` 同源）。
set(DVA_ELA_EXPECTED_COMMIT "b05c142a71ab28db1f5abe8a299437c1f556413c")

macro(dva_require_ela)
    if(DVA_ELA_DIR)
        set(_dva_ela_root "${DVA_ELA_DIR}")
    else()
        set(_dva_ela_root "${CMAKE_SOURCE_DIR}/third_party/ElaWidgetTools")
    endif()

    # 把**实际生效**的源码根写进构建树：门禁不能再固定检查 submodule 目录，
    # 否则 `DVA_ELA_DIR` 场景下"检查 A、运行 B"，证据会说谎。
    file(WRITE "${CMAKE_BINARY_DIR}/dva_ela_source.txt" "${_dva_ela_root}")

    # 前置检查落在 **configure 期**，不是编译期：子模块没 init 时，编译期只会报
    # "ElaWindow.h: No such file or directory"，排错的人要先去猜这是哪个依赖。
    if(NOT EXISTS "${_dva_ela_root}/ElaWidgetTools/ElaWindow.h")
        message(FATAL_ERROR
            "ElaWidgetTools 子模块未初始化：找不到\n"
            "  ${_dva_ela_root}/ElaWidgetTools/ElaWindow.h\n"
            "  在仓库根执行：git submodule update --init --recursive\n"
            "  无外网的机器：把 ElaWidgetTools 拷到本机后传 -DDVA_ELA_DIR=<该路径>\n"
            "  锁定的提交是 ${DVA_ELA_EXPECTED_COMMIT}（见 .gitmodules）")
    endif()

    # 库 CMakeLists 用 `Qt${QT_VERSION_MAJOR}::Widgets`，而这个变量是上游**根工程**
    # 里 find_package(QT NAMES Qt6 Qt5) 之后才有的。绕过根工程就必须自己给。
    # **不硬编码 5**：DVA 的 Qt 主版本由 dva_require_qt() 的结果决定，将来升 Qt6 时
    # 写死 5 会让库去找一个不存在的 Qt5::Widgets，而错误信息指向 Qt 版本而不是这里。
    if(NOT DEFINED Qt5_VERSION_MAJOR)
        message(FATAL_ERROR
            "dva_require_ela() 必须在 dva_require_qt() 之后调用（拿不到 Qt5_VERSION_MAJOR）。")
    endif()
    if(NOT Qt5_VERSION_MAJOR EQUAL 5)
        message(FATAL_ERROR
            "ElaWidgetTools 接入目前只按 Qt5 验证过（当前 Qt${Qt5_VERSION_MAJOR}）。\n"
            "  升 Qt6 需要重跑 P9 详细设计附录 A 的 API 清单与 GATE-P9-08。")
    endif()
    set(QT_VERSION_MAJOR ${Qt5_VERSION_MAJOR})

    # RainbowCandyX fork 的库 CMakeLists 把 `ELAWIDGETTOOLS_BUILD_STATIC_LIB` 用
    # `set(... ON CACHE BOOL ... FORCE)` 钉成静态，README 也说命令行 -D 无效。
    # 但 CMake 的 **normal 变量会遮蔽同名 cache 变量**：在 add_subdirectory 之前
    # 设一个 normal OFF，子目录里的 `set(... CACHE ... FORCE)` 只改 cache，
    # 不会覆盖这个 normal 变量，于是 `if(ELAWIDGETTOOLS_BUILD_STATIC_LIB)` 读到
    # OFF → 生成 SHARED 目标。这样不必改 fork 源码、也不必为动态库单独 pin
    # 提交；导出宏 ELA_EXPORT=Q_DECL_IMPORT 与动态链接天然匹配。
    set(ELAWIDGETTOOLS_BUILD_STATIC_LIB OFF)

    # 兼容基线要断言"跟随系统主题"仍关闭。旧版 Ela 没有这个属性，新版有；
    # 用头文件探测生成编译宏，避免测试源码为两个版本写两份。
    file(READ "${_dva_ela_root}/ElaWidgetTools/ElaTheme.h" _dva_ela_theme_header)
    if(_dva_ela_theme_header MATCHES "setIsFollowSystemTheme")
        set(DVA_ELA_HAS_FOLLOW_SYSTEM 1)
    else()
        set(DVA_ELA_HAS_FOLLOW_SYSTEM 0)
    endif()

    # 上游根工程设的目录级属性。**AUTOMOC/AUTORCC 是必需项**：库里有 Q_OBJECT
    # 类与 ElaWidgetTools.qrc，缺了它们 CMake 不会生成 moc_*.cpp / qrc_*.cpp，
    # 编译能过、链接报 `undefined reference to vtable`——错误信息离真正原因很远。
    set(CMAKE_AUTOMOC ON)
    set(CMAKE_AUTORCC ON)
    set(CMAKE_AUTOUIC ON)

    add_subdirectory("${_dva_ela_root}/ElaWidgetTools"
                     "${CMAKE_BINARY_DIR}/third_party/ela")

    if(NOT TARGET ElaWidgetTools)
        message(FATAL_ERROR
            "add_subdirectory 之后没有 ElaWidgetTools 目标——上游库目录结构变了，"
            "先核对 P9 详细设计附录 A.1。")
    endif()

    # 头文件改名：旧版是 ElaWidgetToolsDef.h，fork 是 ElaDef.h。给所有消费者
    # 一个 INTERFACE 宏，宿主侧用条件 include 同时兼容两棵构建树。
    if(EXISTS "${_dva_ela_root}/ElaWidgetTools/ElaDef.h")
        set(_dva_ela_has_eladef 1)
    else()
        set(_dva_ela_has_eladef 0)
    endif()
    target_compile_definitions(ElaWidgetTools INTERFACE
        DVA_ELA_HAS_ELADEF=${_dva_ela_has_eladef})

    # 上游把 /utf-8 写在根工程。丢掉它的后果实测过（P9 详细设计 §3.2）：
    # 首个错误是 C2001「常量中有换行符」，随后级联 C2146/C2143/C3872/C3688，
    # 命中 7 个含中文字面量的文件——错误信息把人引向语法方向，实际是编码。
    if(MSVC)
        target_compile_options(ElaWidgetTools PRIVATE /utf-8)
    endif()

    # 产物与 dva.exe 同目录（§3.6.1）：Windows 靠 DLL 搜索路径的"exe 所在目录"，
    # 麒麟靠下面的 $ORIGIN RPATH。**不依赖 LD_LIBRARY_PATH / ldconfig**。
    set_target_properties(ElaWidgetTools PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
        ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

    if(NOT TARGET dva::ela)
        add_library(dva::ela ALIAS ElaWidgetTools)
    endif()

    # 让**使用方**把 Ela 的头当系统头（与 fftw / nlohmann / spdlog / sqlite 同一条处置）。
    #
    # 为什么必须有：Ela 的 `ELA_PIMPL_Q(Class)` 末尾多带一个 `;`（`ElaPropertyMacro.h:89`
    # 里 `Q_DECLARE_PRIVATE(CLASS);` 后面又一个分号），这种写法在
    # `-Wpedantic -Werror` 下是硬错误。2026-11-07 麒麟首次 `DVA_BUILD_UI=ON` 构建实测：
    # `tests/p9/ela_probe/main.cpp` 一 include `ElaApplication.h` 就炸 20+ 条
    # `extra ';' [-Werror=pedantic]`。上游代码不归我们修（DvaEla.cmake 的纪律：
    # 不改 submodule 里的任何文件），而"把上游告警当自己的错误"没有意义。
    #
    # 只动**接口**的 SYSTEM 标记：Ela 自己的 .cpp 仍按它自己的选项编译，
    # 属主是 submodule；这里改不到它的编译命令行，也不需要。
    get_target_property(_dva_ela_incs ElaWidgetTools INTERFACE_INCLUDE_DIRECTORIES)
    if(_dva_ela_incs)
        set_target_properties(ElaWidgetTools PROPERTIES
            INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_dva_ela_incs}")
    endif()

    # 上游库目录自带 `install(TARGETS ...)` 规则，CMake 3.16 没有"删除已注册 install
    # 规则"的接口，所以这里**不能**用 `EXCLUDE_FROM_ALL` 糊过去（那会让 `ALL` 不再
    # 构建 Ela，链接期才发现缺 .lib）。处置方式改为实测 + 门禁：
    #   * S0 用 `cmake --install <build> --prefix <临时目录>` 验证一次，
    #     结论记在 docs/status/P9-S0-NOTES.md（P9 详细设计 §17 R-4 的关闭证据）；
    #   * DVA 自身不得出现 `install(`——由 `tools/p9_gates.py --only layers` 判。

    message(STATUS "ElaWidgetTools 2.0.0 @ ${DVA_ELA_EXPECTED_COMMIT}（${_dva_ela_root}）")
endmacro()

# 让可执行文件在**同目录**找到 ElaWidgetTools.so（§3.6.1 的唯一策略）。
# Windows 不需要：exe 所在目录本来就在默认搜索路径里。
function(dva_apply_origin_rpath target)
    if(UNIX AND NOT APPLE)
        set_target_properties(${target} PROPERTIES
            INSTALL_RPATH "$ORIGIN"
            BUILD_WITH_INSTALL_RPATH FALSE)
        target_link_options(${target} PRIVATE "-Wl,-rpath,'$ORIGIN'")
    endif()
endfunction()
