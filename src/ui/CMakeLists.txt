# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# UI 层（P6-S2）。只由 DVA_BUILD_UI 引入——默认 OFF，CI 与没有 Qt/Qwt 的机器
# 不构建它（`p6_gates` 的 visual/theme 在那种机器上是 not_run，不是 fail）。
#
# 分层纪律（dependency-rules.json 的 ui 层）：may_include = domain / application /
# abi / platform / ui / qt / std。**没有 json**——所以绑定表的解析在 `apps/`，
# 本层只吃解析好的 `PlotBindingTable`。

# Q_OBJECT 用**显式 qt5_wrap_cpp**，不靠 AUTOMOC——与 `src/ui/shell` 同一条纪律：
# 麒麟的 CMake 3.16 AUTOGEN 认不出 Qt 版本时会静默不生成 moc，链接期才炸
# `undefined reference to staticMetaObject`。此前 dva_ui 没有 QObject 类
#（QwtPlotHost/Adapter 都不是），所以这行从 T-UI-021 起才有。
qt5_wrap_cpp(DVA_UI_MOC
    ${PROJECT_SOURCE_DIR}/include/dva/ui/ChannelCurvesView.h
    ${PROJECT_SOURCE_DIR}/include/dva/ui/CurvePanelGrid.h
    # 私有头也走显式 moc：它没有 Q_OBJECT 就无法 `findChild<PlotHoverReadout*>()`，
    # 而"某张图到底装没装读数"只能这么查（见 p6.interaction）。
    ${PROJECT_SOURCE_DIR}/src/ui/display/PlotHoverReadout.h
)

add_library(dva_ui STATIC
    PlotSpecBuilder.cpp
    PlotSpecDigest.cpp
    PlotThemeTokens.cpp
    ChannelCurvesView.cpp   # T-UI-021：源数据页通道曲线（shell 禁 qwt，控件落这层）
    CurvePanelGrid.cpp      # T-UI-022：rows×cols 面板网格 + 轴控行（在线分析窗口用）
    ${DVA_UI_MOC}
    display/DisplaySampler.cpp
    display/PlotHoverReadout.cpp  # 悬浮读数：三处图谱共用（源数据/在线/离线）
    display/ReadoutHit.cpp
    PlotTheme.cpp
    registry/PlotRendererRegistry.cpp
    qwt/QwtLineRenderer.cpp
    qwt/QwtPlotHost.cpp
    qwt/QwtThemeAdapter.cpp
    qwt/QwtPolarRenderer.cpp
)

# 分支 `feat/qwt7-3d-waterfall`：3D 瀑布替换 `kHeatmap` 的二维热力图。
#
# **有 `dva::qwt3d` 才编进来**（`DVA_QWT_WITH_3D=ON` 且 qwt7 在位）。没有时
# `make_builtin_renderers()` 继续注册二维 `QwtHeatmapRenderer`——所以这条分支在
# 缺 GLU 的机器上照样能构建，只是热力图仍是二维。这个"有就用、没有就退"的写法
# 让回退不需要改代码，只要把 `DVA_QWT_WITH_3D` 关掉。
if(TARGET dva::qwt3d)
    target_sources(dva_ui PRIVATE qwt/Qwt3DWaterfallRenderer.cpp)
    # **PUBLIC**：`apps/dva/main.cpp` 也要知道（它必须在 QApplication 之前设置
    # 3.3 Core 默认格式，否则麒麟默认只给 GL 3.1 → shader 编译失败 → 静默白屏）。
    # 这是能力开关，不是 Qwt 类型，不违反 GATE-P6-06。
    target_compile_definitions(dva_ui PUBLIC DVA_HAVE_QWT3D)
endif()
add_library(dva::ui ALIAS dva_ui)

target_include_directories(dva_ui
    PUBLIC "${PROJECT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}"       # 同层私有头：display/…、registry/…
            "${CMAKE_CURRENT_SOURCE_DIR}/qwt"   # 私有头：QwtPlotHost.h
)

target_link_libraries(dva_ui PUBLIC dva::domain dva::application Qt5::Widgets Qt5::Gui dva::qwt)

# qwt3d 只被 `Qwt3DWaterfallRenderer.cpp` 用到，但它会带进 `QWT3D_DLL` 导入宏，
# 所以走 PRIVATE 就够（公开头里没有 Qwt3D 类型，GATE-P6-06 照旧）。
if(TARGET dva::qwt3d)
    target_link_libraries(dva_ui PRIVATE dva::qwt3d)
endif()

if(WIN32)
    target_compile_definitions(dva_ui PUBLIC QWT_DLL)
endif()

dva_apply_compile_options(dva_ui)
