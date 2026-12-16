# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# domain 层：领域模型与不变量（P3-S1）。
#
# 依赖纪律（dependency-rules.json）：只允许 std。Qt、文件 IO、dlopen、数据库
# 一律禁止（C-07 / C-12）。所以这里不 link 任何 dva::* 目标——它是叶子。

add_library(dva_domain STATIC
    AnalysisTask.cpp
    Diagnostic.cpp
    PlotSpec.cpp
    PlotSpecCanonical.cpp
    Validate.cpp
)
add_library(dva::domain ALIAS dva_domain)

target_include_directories(dva_domain PUBLIC "${PROJECT_SOURCE_DIR}/include")

dva_apply_compile_options(dva_domain)
