# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# Qwt 7.5.2 的 CMake 目标 —— **三 target** 形态（qwtcore / qwtplot / qwtplot3d）。
#
#   include(${CMAKE_SOURCE_DIR}/dva/third_party/qwt7.cmake)
#   target_link_libraries(<target> PRIVATE dva::qwt)      # 与 6.3.0 时写法完全一致
#
# ## 这是 `qwt.cmake` 的替换件，不是并存件
#
# 两个文件都定义 `dva::qwt`，所以**只能 include 一个**（各自都有 `if(TARGET dva::qwt) return()`
# 兜底，先 include 的赢）。切换步骤见文件末尾「切换步骤」。
#
# ## 为什么要拆成三个 target（而不是像 6.3.0 那样一个 qwt.dll）
#
# qwt7 上游自己就是这么切的（`src/core` / `src/plot` / `src/plot3d` → 三个 DLL）：
#
#   qwtcore.dll     颜色映射 / 序列容器 / 栅格数据 / 刻度引擎 —— 不依赖 Widgets 以外的 Qwt
#   qwtplot.dll     2D 绘图（QwtPlot 系、极坐标、SVG/OpenGL 画布）  → 依赖 qwtcore
#   qwtplot3d.dll   3D 曲面（QOpenGLWidget）                      → 依赖 qwtcore，**不依赖 qwtplot**
#
# plot3d 不依赖 qwtplot 这一点很关键：它让「只要 2D」的构建不必付 OpenGL::GLU / gl2ps 的
# 代价，也让麒麟这类缺 GLU 的环境能只编前两个。所以 3D 默认 **OFF**（`DVA_QWT_WITH_3D`）。
#
# ## 导出宏：三个，不是两个
#
# 6.3.0 只有 `QWT_DLL` / `QWT_MAKEDLL` 一对。qwt7 拆成三对（`src/qwt_global.h:44`、
# `src/core/qwtcore_global.h:15`、`src/plot3d/qwt3d_global.h`）：
#
#   QWTCORE_DLL / QWTCORE_MAKEDLL   → QWTCORE_EXPORT
#   QWT_DLL     / QWT_MAKEDLL       → QWT_EXPORT        （仍是 plot 的）
#   QWT3D_DLL   / QWT3D_MAKEDLL     → QWT3D_EXPORT
#
# `*_DLL` 必须 **PUBLIC**（使用方也要，否则 `QWTCORE_EXPORT` 被定义成空宏 → Windows 下
# 全是「无法解析的外部符号」）；`*_MAKEDLL` 必须 **PRIVATE**（否则编自己的源文件时也走
# import 分支，moc 生成的 `staticMetaObject` 报 C2491）。
#
# ## 与 6.3.0 版 qwt.cmake 的逐条对应
#
#   | 6.3.0                          | 本文件                                        |
#   |--------------------------------|-----------------------------------------------|
#   | 1 个 target `dva_qwt`          | 3 个 + `dva::qwt` 别名指向 `dva_qwtplot`        |
#   | `src/*.cpp` 一个 glob          | 每模块一个 glob（core 23 / plot 131 / plot3d 29）|
#   | `QWT_DLL` + `QWT_MAKEDLL`      | 三对宏，见上                                   |
#   | `OUTPUT_NAME qwt`              | `qwtcore` / `qwtplot` / `qwtplot3d`            |
#   | `VERSION 6.3.0 SOVERSION 6`    | `7.5.2` / `7`                                  |
#   | —                              | **AVX2 单文件特例**（见下）                     |
#   | —                              | **gl2ps 内嵌 C 源**（plot3d）                   |
#
# ## 两个必须照抄、漏了会静默变慢/编不过的细节
#
# 1. **`qwt_simd_argminmax_avx2.cpp` 必须单独带 AVX2 编译**。上游 `src/core/CMakeLists.txt:71-78`
#    显式给这一个文件加 `/arch:AVX2`（MSVC）或 `-mavx2`（GCC/Clang）。它内部只做 CPUID 运行期
#    分发，`qwt_simd_argminmax.cpp` 在调用前已确认 CPU 支持。漏掉不会报错，只是内核按 x86-64
#    基线编译，上游实测每次调用多约 330 ns（`docs/zh/tech-report/simd-argminmax.md`）。
#    glob 会把它一起捞进来，所以**必须**在 glob 之后单独 `set_source_files_properties`。
#
# 2. **plot3d 的 gl2ps**：系统找不到 `gl2ps` 时用上游内嵌的 `3rdparty/gl2ps/gl2ps.c`，
#    那是 **C 源**。dva 顶层是 `project(dva LANGUAGES C CXX)`，C 已启用；但本文件仍用
#    `enable_language(C)` 兜底，免得将来有人把顶层改成 `LANGUAGES CXX` 时这里莫名编不过。
#
# 3. **使用方必须带 `/utf-8`（MSVC）**。qwt7 有 117 个头文件含非 ASCII 字节，使用方不加
#    `/utf-8` 会刷 C4819；更糟的是源码里若有 UTF-8 中文注释，MSVC 按 GBK 解析会把**后一行**
#    吃掉，症状是莫名其妙的 `C2065: 未声明的标识符`。实测踩过一次。
#    dva 的 `cmake/DvaOptions.cmake` 已经全局加了 `/utf-8`，所以树内使用无需额外处理；
#    但**独立的探针/示例工程**要自己加。
#
# ## 本地补丁（**唯一一处**，改动 2 个文件 6 行）
#
# `src/plot3d/qwt3d_plot.cpp` 的 `paintGL()` 里加了两处 `d->bindSharedVao()`，
# `src/plot3d/qwt3d_plot_p.h` 里加了 `QOpenGLVertexArrayObject m_sharedVao` 与
# `bindSharedVao()`。上游同步时要**重新打**，否则 3D 会退化成「只有曲面、没有轴」。
#
# 为什么必须打：qwt7 的轴 / 网格线 / 刻度文字 / 颜色图例这四条绘制路径只通过
# `QOpenGLShaderProgram` 配顶点属性，**自己不绑 VAO**；只有 item（waterfall /
# surface / bar / line3d）建了自己的 VAO。core profile 下没有默认 VAO，绑 0 调
# `glDrawArrays()` 是 `GL_INVALID_OPERATION` —— 画了等于没画。
#
# 症状极难定位：曲面、色标、网格线全都正常出图，**只有轴盒/刻度/数字/轴标题/图例
# 整块消失**，而颜色数、墨迹量、亮度分布都正常。2026-11-25 的定位办法：
#   ① 同一份装配在 `QSurfaceFormat` 4.6 兼容 profile 下有轴、3.3 core 下没轴；
#   ② 给 paintGL 加共享 VAO 后，core 下的出图与兼容 profile **逐字节一致**。
# 回归判据在 `apps/plot3d_probe`：它把 `setStyle(NOCOORD)` 前后两帧做差分，
# `axes_diff` 必须 ≥ 200（实测 8286；撤掉补丁是 0，判 FAIL）。
#
# 注意 `d->bindSharedVao()` 必须放在 **item 绘制之后**：item 内部
# `QOpenGLVertexArrayObject::release()` 会把绑定清回 0。
#
# ## 头文件布局与 include 顺序
#
# 上游 `src/plot/` 里有 22 个**转发垫片**（4 行，如 `qwt_series_data.h` →
# `#include "../core/qwt_series_data.h"`），与 `src/core/` 同名。所以：
#
#   * `src/core` 与 `src/plot` 的先后顺序**不影响正确性**（走垫片还是走本体，结果同一份）；
#   * 但 `src/` 必须在路径上，因为 `qwt_global.h` / `qwt_version_info.h` 在那一层。
#
# ## 版本守卫
#
# 本文件读 `src/qwt_version_info.h` 的 `QWT_VERSION_MAJ` 并要求为 7。指到 `qwt-6.3.0/` 时
# 直接 FATAL_ERROR 并说明该用 `qwt.cmake` —— 否则症状是一堆 `qwt_plot_zoomer.h` 找不到。

if(TARGET dva::qwt)
    return()
endif()

# ---------------------------------------------------------------- 根目录与版本守卫

set(DVA_QWT7_ROOT "${CMAKE_CURRENT_LIST_DIR}/qwt-7.5.2" CACHE PATH
    "Qwt 7.x 源码根目录（含 src/core、src/plot）")

if(NOT EXISTS "${DVA_QWT7_ROOT}/src/plot/qwt_plot.h"
   OR NOT EXISTS "${DVA_QWT7_ROOT}/src/core/qwt_series_data.h")
    message(FATAL_ERROR
        "找不到 Qwt 7 源码：${DVA_QWT7_ROOT}\n"
        "期望存在 src/plot/qwt_plot.h 与 src/core/qwt_series_data.h。\n"
        "注意 6.3.0 是扁平布局（src/qwt_plot.h），**不适用本文件**——那个用 qwt.cmake。")
endif()

file(STRINGS "${DVA_QWT7_ROOT}/src/qwt_version_info.h" _dva_qwt7_maj_line
     REGEX "^#define[ \t]+QWT_VERSION_MAJ[ \t]+[0-9]+")
if(_dva_qwt7_maj_line MATCHES "QWT_VERSION_MAJ[ \t]+([0-9]+)")
    set(_dva_qwt7_major "${CMAKE_MATCH_1}")
else()
    set(_dva_qwt7_major "unknown")
endif()

if(NOT _dva_qwt7_major STREQUAL "7")
    message(FATAL_ERROR
        "DVA_QWT7_ROOT 指向的不是 Qwt 7（QWT_VERSION_MAJ=${_dva_qwt7_major}）：\n"
        "  ${DVA_QWT7_ROOT}\n"
        "qwt7.cmake 只处理 7.x 的三模块布局。若要用 6.3.0，请 include(qwt.cmake) 并把 "
        "DVA_QWT7_ROOT 指回 third_party/qwt-6.3.0。")
endif()

# ---------------------------------------------------------------- 开关

# 分支 `feat/qwt7-3d-waterfall` 把它**默认打开**：这条分支的目的就是用 3D 瀑布替换
# 二维热力图（`src/ui/CMakeLists.txt` 在 `TARGET dva::qwt3d` 时编入 3D 渲染器）。
# 设回 OFF 就退回二维热力图，不必改任何源码——回退路径是开关，不是 patch。
option(DVA_QWT_WITH_3D "构建 qwtplot3d（需要 OpenGL::GLU + gl2ps；麒麟等环境常缺 GLU）" ON)

set(_dva_qwt7_ver "7.5.2")

# ---------------------------------------------------------------- 公共属性
#
# 三处重复的设置收进一个函数：少写两遍，也避免「改了一个忘了另一个」。

function(_dva_qwt7_apply_common tgt out_name)
    set_target_properties(${tgt} PROPERTIES
        AUTOMOC ON
        OUTPUT_NAME "${out_name}"
        VERSION "${_dva_qwt7_ver}"
        SOVERSION 7
        # **直接产出到 `bin/<cfg>`**，与 `dva_set_runtime_output()` 给可执行文件选的目录一致。
        #
        # 这样根本不需要 POST_BUILD 拷贝。2026-11-24 实测：3 个 DLL × N 个目标并行
        # 拷贝会撞文件锁 —— `cmake -E copy_if_different` 报 "Error copying file"
        # 然后 MSB3073 把整棵树的构建判红。少一次拷贝 = 少一类竞态。
        #
        # 代价：`<build>/lib` 放 import lib（`.lib`/`.so` 的链接期产物），`bin` 放运行时。
        # 这是 dva 自己的布局约定，不是新发明的。
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
        ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
        # 与 dva 其余目标统一运行库；混用 CRT 在 Windows 上是运行期堆损坏。
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL"
    )
    # 第三方源码不参与本项目的 /W4 + /WX 纪律（与 sqlite/fftw 同理）。
    if(MSVC)
        target_compile_options(${tgt} PRIVATE /W0 /utf-8)
    else()
        target_compile_options(${tgt} PRIVATE -w)
    endif()
endfunction()

# ---------------------------------------------------------------- qwtcore

file(GLOB DVA_QWT7_CORE_SOURCES CONFIGURE_DEPENDS "${DVA_QWT7_ROOT}/src/core/*.cpp")

add_library(dva_qwtcore SHARED ${DVA_QWT7_CORE_SOURCES})
add_library(dva::qwtcore ALIAS dva_qwtcore)

_dva_qwt7_apply_common(dva_qwtcore qwtcore)

target_compile_definitions(dva_qwtcore
    PUBLIC  QWTCORE_DLL
    PRIVATE QWTCORE_MAKEDLL)

target_include_directories(dva_qwtcore
    PUBLIC
        "${DVA_QWT7_ROOT}/src"        # qwt_global.h / qwt_version_info.h
        "${DVA_QWT7_ROOT}/src/core")

target_link_libraries(dva_qwtcore PUBLIC Qt5::Core Qt5::Gui)

# **AVX2 特例**：必须在这一个文件上单独开，glob 不会替你判断（见文件头 §2.1）。
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|X86|x86_64|i.86)$")
    if(MSVC)
        set_source_files_properties(
            "${DVA_QWT7_ROOT}/src/core/qwt_simd_argminmax_avx2.cpp"
            PROPERTIES COMPILE_OPTIONS "/arch:AVX2")
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        set_source_files_properties(
            "${DVA_QWT7_ROOT}/src/core/qwt_simd_argminmax_avx2.cpp"
            PROPERTIES COMPILE_OPTIONS "-mavx2")
    endif()
endif()

# ---------------------------------------------------------------- qwtplot（= dva::qwt）

file(GLOB DVA_QWT7_PLOT_SOURCES CONFIGURE_DEPENDS "${DVA_QWT7_ROOT}/src/plot/*.cpp")

add_library(dva_qwtplot SHARED ${DVA_QWT7_PLOT_SOURCES})
add_library(dva::qwtplot ALIAS dva_qwtplot)

# **对外接口名保持不变**：现有 dva_ui / plot_probe / 各 p6·p9 测试全部写的是
# `target_link_libraries(... PRIVATE dva::qwt)`，换成 qwt7 时这些一行都不用改。
add_library(dva::qwt ALIAS dva_qwtplot)

_dva_qwt7_apply_common(dva_qwtplot qwtplot)

target_compile_definitions(dva_qwtplot
    PUBLIC  QWT_DLL
    PRIVATE QWT_MAKEDLL)

target_include_directories(dva_qwtplot
    PUBLIC
        "${DVA_QWT7_ROOT}/src"
        "${DVA_QWT7_ROOT}/src/plot")

# qwtcore 走 PUBLIC：使用方的 `qwt_series_data.h` 等需要 `QWTCORE_DLL` 与 core 的 include 路径。
target_link_libraries(dva_qwtplot
    PUBLIC  dva_qwtcore Qt5::Core Qt5::Gui Qt5::Widgets
    PRIVATE Qt5::PrintSupport Qt5::Svg Qt5::OpenGL Qt5::Concurrent)

# ---------------------------------------------------------------- qwtplot3d（可选）

if(DVA_QWT_WITH_3D)
    if(NOT CMAKE_C_COMPILER_LOADED)
        enable_language(C)
    endif()

    file(GLOB DVA_QWT7_3D_SOURCES CONFIGURE_DEPENDS "${DVA_QWT7_ROOT}/src/plot3d/*.cpp")

    # **shader 必须编进 qwtplot3d**（`:/shaders/*.vert|frag` 走 Qt 资源）。
    #
    # 2026-11-24 实测踩到的坑：只 glob `.cpp`、只开 `AUTOMOC` 时能编过、能链接、
    # 能构造 Qwt3DPlot，但运行期报
    #   QOpenGLShader: Unable to open file ":/shaders/text.vert"
    #   Failed to compile vertex shader
    # 然后 **3D 整块空白，进程照常退出 0**。这就是"静默白屏"最典型的一种。
    # 上游 `src/plot3d/CMakeLists.txt:90` 把 qrc 放进了源列表，并在 :162 开了
    # AUTORCC；这里必须照抄这两条。
    list(APPEND DVA_QWT7_3D_SOURCES
        "${DVA_QWT7_ROOT}/src/plot3d/shaders/shaders.qrc")

    # gl2ps：系统有就用系统的，没有就用上游内嵌的 C 源（上游同款策略）。
    find_library(DVA_GL2PS_LIBRARY NAMES gl2ps)
    find_path(DVA_GL2PS_INCLUDE_DIR NAMES gl2ps.h)

    add_library(dva_qwt3d SHARED ${DVA_QWT7_3D_SOURCES})
    add_library(dva::qwt3d ALIAS dva_qwt3d)

    _dva_qwt7_apply_common(dva_qwt3d qwtplot3d)

    # qrc 要 AUTORCC 才会被 rcc 处理（见上面 shader 那段）。只对 3D 开，
    # core/plot 没有资源文件，开了只是多一次空扫描。
    set_target_properties(dva_qwt3d PROPERTIES AUTORCC ON)

    target_compile_definitions(dva_qwt3d
        PUBLIC  QWT3D_DLL
        PRIVATE QWT3D_MAKEDLL)

    target_include_directories(dva_qwt3d
        PUBLIC
            "${DVA_QWT7_ROOT}/src"
            "${DVA_QWT7_ROOT}/src/plot3d")

    if(DVA_GL2PS_LIBRARY AND DVA_GL2PS_INCLUDE_DIR)
        target_link_libraries(dva_qwt3d PRIVATE "${DVA_GL2PS_LIBRARY}")
        target_include_directories(dva_qwt3d PRIVATE "${DVA_GL2PS_INCLUDE_DIR}")
    else()
        target_sources(dva_qwt3d PRIVATE
            "${DVA_QWT7_ROOT}/src/plot3d/3rdparty/gl2ps/gl2ps.c")
        target_include_directories(dva_qwt3d PRIVATE
            "${DVA_QWT7_ROOT}/src/plot3d/3rdparty/gl2ps")
    endif()

    find_package(OpenGL COMPONENTS OpenGL REQUIRED)
    # GLU 只在 3D 里用到；麒麟上 libglu1-mesa-dev 常缺席，所以这一段被 DVA_QWT_WITH_3D 挡住。
    if(TARGET OpenGL::GLU)
        target_link_libraries(dva_qwt3d PUBLIC OpenGL::GLU)
    else()
        message(FATAL_ERROR
            "DVA_QWT_WITH_3D=ON 但找不到 OpenGL::GLU。\n"
            "麒麟/Debian：apt install libglu1-mesa-dev\n"
            "不需要 3D 时把 DVA_QWT_WITH_3D 设回 OFF。")
    endif()
    target_link_libraries(dva_qwt3d PUBLIC dva_qwtcore Qt5::Core Qt5::Gui Qt5::Widgets Qt5::OpenGL)
endif()

# ---------------------------------------------------------------- 运行时部署清单
#
# 6.3.0 时代 `dva_copy_qwt_runtime()` 只拷一个 `$<TARGET_FILE:dva_qwt>`。现在要拷 N 个。
# 这里导出清单，`cmake/DvaOptions.cmake` 的对应改法见文件末尾「切换步骤」第 3 条。
set(DVA_QWT_RUNTIME_TARGETS dva_qwtcore dva_qwtplot)
if(DVA_QWT_WITH_3D)
    list(APPEND DVA_QWT_RUNTIME_TARGETS dva_qwt3d)
endif()

# **必须再写一份到全局属性**：本文件通常由 `dva_require_qwt()`（一个 function）include，
# 函数作用域里的普通变量出了函数就没了。2026-11-24 实测症状：三个 DLL 落在
# `<build>/Release/` 而 `bin/Release/` 里一个都没有，`dva.exe` 双击直接消失。
set_property(GLOBAL PROPERTY DVA_QWT_RUNTIME_TARGETS "${DVA_QWT_RUNTIME_TARGETS}")

# STATUS 用纯 ASCII：Windows 控制台按 GBK 解码，中文会变成乱码（实测过一次）。
if(DVA_QWT_WITH_3D)
    message(STATUS "Qwt ${_dva_qwt7_ver}: qwtcore + qwtplot + qwtplot3d  <- ${DVA_QWT7_ROOT}")
else()
    message(STATUS "Qwt ${_dva_qwt7_ver}: qwtcore + qwtplot (3D off)      <- ${DVA_QWT7_ROOT}")
endif()

# ============================================================================
# 切换步骤（把 dva 从 6.3.0 换到 7.5.2 时按顺序做）
# ============================================================================
#
# 1. 源码入库
#      git submodule add <fork URL> dva/third_party/qwt-7.5.2
#      git -C dva/third_party/qwt-7.5.2 checkout <固定 commit>
#    **必须固定 commit**：这是非官方 fork，无 tag 无 release（见 LICENSE-AUDIT 待登记项）。
#
# 2. 换 include
#      dva/CMakeLists.txt 里
#        include(${CMAKE_SOURCE_DIR}/dva/third_party/qwt.cmake)
#      改成
#        include(${CMAKE_SOURCE_DIR}/dva/third_party/qwt7.cmake)
#
# 3. 改运行时部署（cmake/DvaOptions.cmake:139 `dva_copy_qwt_runtime`）
#      树内分支原来是：
#        if(TARGET dva_qwt)
#            add_custom_command(TARGET ${target} POST_BUILD
#                COMMAND ${CMAKE_COMMAND} -E copy_if_different
#                    "$<TARGET_FILE:dva_qwt>" "$<TARGET_FILE_DIR:${target}>")
#            return()
#        endif()
#      改成遍历清单：
#        if(TARGET dva_qwtplot)
#            foreach(_t IN LISTS DVA_QWT_RUNTIME_TARGETS)
#                add_custom_command(TARGET ${target} POST_BUILD
#                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
#                        "$<TARGET_FILE:${_t}>" "$<TARGET_FILE_DIR:${target}>")
#            endforeach()
#            return()
#        endif()
#    （`if(TARGET dva_qwt)` 那段保留也行，但要放在新分支之后——两套都能编时先命中新的。）
#
# 4. 版本常量
#      cmake/DvaDependencies.cmake:15
#        set(DVA_QWT_VERSION 6.3.0)  →  set(DVA_QWT_VERSION 7.5.2)
#      注意这个文件是给「外部安装树 + QWT_ROOT」旧路径用的；树内编译走不到，但不改会误导。
#
# 5. 源码迁移（实测只有 3 处，见 docs/manual 或本轮评估记录）
#      a) `#include <qwt_plot_zoomer.h>` → `<qwt_plot_axis_zoomer.h>`，`QwtPlotZoomer` →
#         `QwtPlotAxisZoomer`（`QwtPlotHost.cpp` 7 处 + `QwtPlotHost.h` 成员声明；
#         `apps/plot_probe/main.cpp` 2 处）
#      b) `QwtColumnSymbol::setPalette(QPalette(c))` → `setBrush(QBrush(c))`
#      c) `QwtArraySeriesData<T>` 变抽象类：`QwtSeriesData::boundingRect()` 在 7.5.2 是纯虚，
#         而数组容器不 override → 在 `QwtPolarRenderer.cpp` 里补一个 ~20 行子类
#
# 6. 许可登记（third_party/LICENSE-AUDIT.md:14）
#      Qwt 6.3.0 那一行换成 7.5.2，并把分发形态改成 **3 个 DLL**；新增登记：
#        * `COPYING-qwtplot3D`（zlib-like，源自 SciDAVis/qwtplot3d）
#        * `gl2ps`（LGPL-2.1+ / GL2PS 双许可）
#        * fork URL + 固定 commit
#      `COPYING` 正文与 6.3.0 **逐字节相同**（Qwt License 1.0 = LGPL-2.1 + 例外），
#      GPL-3.0-or-later 仍然兼容；动态链接义务不变。
#
# 7. 证据重跑（**这条最贵，别低估**）
#      * `tests/p6/real/win32-qt5.14.2` 与 `linux-qt5.15.2` 共 22 张基线必须重生成。
#        `gate_visual` 是逐像素 L1 ≤ 2.0，7.5.2 渲染必然不同。
#        **重生成 = 自证**：必须人工复核这 22 张，不能只让新图变成新基线。
#      * 157 个 ctest + p5/p6/p9 门禁全跑；P5/P6 已结项的渲染证据作废。
#
# 8. 麒麟
#      `DVA_QWT_WITH_3D=OFF` 先过 2D。3D 要 `libglu1-mesa-dev`；即使编过，offscreen QPA
#      也建不出 GL 上下文，3D 判据在麒麟只能写 NOT_RUN。
#
# ============================================================================
# 本文件的实测记录（2026-11-24，两份都是真跑出来的，不是推断）
# ============================================================================
#
# Windows  Qt 5.14.2 msvc2017_64 / MSVC 19.29 / VS2019 / CMake VS16 生成器
#   * 3 target 全绿；2D 与 3D 两种开关都试过：
#       DVA_QWT_WITH_3D=OFF → qwtcore.dll (226 KB) + qwtplot.dll (1465 KB)
#       DVA_QWT_WITH_3D=ON  → 追加 qwtplot3d.dll
#   * 离屏渲染 640x480，非白像素 21.7%（判据能红：阈值 2%）。
#   * AVX2 落地核对：`dva_qwtcore.vcxproj` 27 个 ClCompile 里只有
#     `qwt_simd_argminmax_avx2.cpp` 带 `EnableEnhancedInstructionSet=AdvancedVectorExtensions2`
#     （4 个配置各一条 = 4 次命中），其余 26 个不带。
#   * 版本守卫负向验证：指到 `qwt-6.3.0` → FATAL_ERROR（布局检查先命中）；
#     另造「7.x 布局但 QWT_VERSION_MAJ=6」的假树 → 版本检查命中，两条都真能红。
#
# 麒麟   Kylin V10 SP1 / Qt 5.15.2 gcc_64 / GCC 9.3.0 / CMake 3.16.3
#   * 2D：configure + build **0 error 0 warning**，产出
#       libqwtcore.so.7.5.2 (344.5 KB) + libqwtplot.so.7.5.2 (2815.9 KB)，
#     离屏渲染非白 22.8%，exit 0。（比 Windows 高 1.1 个百分点 = 字体/DPI 不同，
#     这正是 `tests/p6/real/` 要按平台分目录的原因。）
#   * 3D：**首次在麒麟上编通 qwtplot3d**（11-15 手册当时记为「未验证」）。
#     前置条件是 `libglu1-mesa-dev`——本机原本只有运行时的 `libglu1-mesa`，
#     缺 `.so` 符号链接与 `GL/glu.h`，`OpenGL::GLU` 因此找不到。
#     `apt install libglu1-mesa-dev`（9.0.1-1build1，Kylin 源里有）之后
#     configure + build 全绿，产出 libqwtplot3d.so.7.5.2 (652.5 KB)。
#   * 3D **构造**在 offscreen 下成功（`Qwt3DPlot` 能 new 出来），但 offscreen QPA
#     建不出 GL 上下文 —— 与 11-15 手册一致。要真出图仍需 `xvfb-run + xcb + 显式
#     3.3 CoreProfile`，本机有 xvfb，但本轮只做编译验证，没重跑 GL 矩阵。
#     所以：**编译已验证，渲染能力仍是 NOT_RUN**，两件事别混。
#
# 未验证（不要当成已过）：
#   * 真 `dva.exe` 进程内跑这套库（本轮用的是独立验证工程 + dva 的 UI 源文件）。
#   * 麒麟上 xvfb+xcb 的 3D 端到端渲染。
#   * 视觉基线重生成（22 张，必须人工复核）。

