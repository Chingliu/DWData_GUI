# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# json 层（C-25 / ADR-0008 / T-ENG-052）：全仓唯一的 JSON 解析与发射实现。
#
# 依赖纪律：本层 may_include = json / std / third_party（dependency-rules.json）。
# 它是**唯一**允许直接 include <nlohmann/json.hpp> 的地方，且只在 Json.cpp 一个 TU 里
# （C-25 的 path 级白名单）。对外头文件不暴露任何第三方类型。

add_library(dva_json STATIC Json.cpp)
add_library(dva::json ALIAS dva_json)

target_include_directories(dva_json PUBLIC "${PROJECT_SOURCE_DIR}/include")

# PRIVATE：nlohmann 只在本层的 .cpp 里用；PUBLIC 会把 include 路径传给所有消费者，
# 那样任何一个消费者都能顺手 include 第三方头，C-25 就只剩"靠自觉"。
target_link_libraries(dva_json PRIVATE dva::nlohmann_json)

dva_apply_compile_options(dva_json)
