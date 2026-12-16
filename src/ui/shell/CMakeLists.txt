# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# P9 壳层（设计 §2.6：`dva_ui_shell`，STATIC，别名 `dva::ui_shell`）。
#
# **只依赖 `dva::ela` + `dva::application` + `dva::ui` + Qt5::Widgets**：
# 不链 `dva::bridge`、不链 `dva::store`、不链 `dva::qwt`（GATE-P9-06 的判据：
# 壳层不得直接碰插件/数据库/渲染器）。

set(DVA_SHELL_SOURCES
    DvaStatusPalette.cpp
    AnalysisCompareDialog.cpp
    DvaWidgets.cpp
    DvaPageBase.cpp
    Pages.cpp
    OfflinePage.cpp
    ResultsPage.cpp
    ResultDetailDialog.cpp
    LoginDialog.cpp
    ChangePasswordDialog.cpp
    UserAvatar.cpp
    MethodCardWidget.cpp
    ParamForm.cpp
    AnalysisWindowLayout.cpp
    OrbitPair.cpp
    DvaPreviewDialog.cpp
    RouteRegistry.cpp
    SettingsPage.cpp
    LogViewerPage.cpp
    DvaDateTimeField.cpp
    LogFilterPanel.cpp
    LogTableModel.cpp
    LogEventCatalog.cpp
    DvaMainWindow.cpp
)

# Q_OBJECT 用**显式 qt5_wrap_cpp**，不靠 AUTOMOC：
# 上游根工程把 `CMAKE_AUTOMOC` 打开了（`DvaEla.cmake` 补的），而 CMake 3.16
# （麒麟）的 AUTOGEN 认不出 Qt 版本 → 只打一行警告然后静默不生成 moc，链接期才炸
# `undefined reference to staticMetaObject`。显式 wrap 两个平台走同一条路。
qt5_wrap_cpp(DVA_SHELL_MOC
    AnalysisCompareDialog.h
    DvaWidgets.h
    DvaPageBase.h
    Pages.h
    OfflinePage.h
    ResultsPage.h
    LoginDialog.h
    ChangePasswordDialog.h
    UserAvatar.h
    MethodCardWidget.h
    ParamForm.h
    DvaPreviewDialog.h
    SettingsPage.h
    LogViewerPage.h
    DvaDateTimeField.h
    LogFilterPanel.h
    LogTableModel.h
    DvaMainWindow.h
)

add_library(dva_ui_shell STATIC ${DVA_SHELL_SOURCES} ${DVA_SHELL_MOC})
add_library(dva::ui_shell ALIAS dva_ui_shell)

# 关掉继承来的 AUTOMOC/AUTORCC：本 target 已经显式 wrap，两套同时跑会重复生成 moc。
set_target_properties(dva_ui_shell PROPERTIES
    AUTOMOC OFF
    AUTORCC OFF
    AUTOUIC OFF
)

target_include_directories(dva_ui_shell PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(dva_ui_shell PUBLIC
    dva::ela
    dva::application
    dva::ui
    # T-UI-021：源数据页的主题令牌要写一条 `dva::log`（ui 层 may_include platform）。
    dva::platform
    Qt5::Widgets
)
dva_apply_compile_options(dva_ui_shell)
