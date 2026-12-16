// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
#pragma once

// dva::bridge —— 确定性插件发现（catalog）。
// REQ-BRG-002（覆盖链见 dva/docs/specs/REQ-BRG-002.md）。
//
// 为什么需要"确定性"：目录枚举顺序是操作系统给的，不是契约给的。若"谁覆盖谁"
// 取决于枚举顺序，同一个目录在两台机器上会得到不同的插件集合，而现场没有任何
// 办法解释"为什么这台机器用的是旧版本"。所以本模块做三件事：
//
//   1. 枚举后**排序**再处理（名字排序 → 解析 → 按 id/version/path 排序）；
//   2. 重复 ID **默认拒绝歧义**：两条候选都标记为冲突，不选任何一条；
//   3. 单个候选损坏**不影响**其他候选（失败也是 catalog 里的一条记录）。
//
// 边界：catalog **不加载动态库**、不执行插件代码。它只读 manifest、验路径、
// 判平台/ABI。真正的 dlopen 在 plugin_host::load()。

#include "dva/bridge/Manifest.h"

#include <cstddef>
#include <string>
#include <vector>

namespace dva {
namespace bridge {

// 一条候选。拒绝也是一条记录——"没被列出来"和"被拒绝"是两种完全不同的现场，
// 后者必须能说出原因。
struct catalog_entry
{
    std::string library_path; // 规范化后的绝对路径
    std::string manifest_path;
    manifest decl; // 解析成功时有效；失败时只有 manifest_path 有意义
    manifest_error code = manifest_error::none;
    std::string field;
    std::string message;
    bool duplicate = false; // 同一 ID 出现多次（歧义，默认两条都不用）

    bool accepted() const noexcept { return code == manifest_error::none && !duplicate; }
    const char *code_name() const noexcept { return manifest_error_name(code); }
};

struct catalog_options
{
    // 允许的插件目录。默认插件目录与显式配置目录都放这里——它们地位相同，
    // 区别只在"谁配的"，不在"可不可信"。
    std::vector<std::string> roots;
    // 显式指定的 manifest（开发/测试用）。默认也必须位于某个 root 之内。
    std::vector<std::string> extra_manifests;
    host_env env = default_host_env();
    // 显式路径是否允许越出 roots。默认 false：越界即拒绝。
    bool allow_outside_roots = false;
};

struct catalog
{
    std::vector<catalog_entry> entries; // 稳定排序：id → version → library_path
    std::size_t accepted_count = 0;
    std::size_t rejected_count = 0;

    // 按 ID 查找**唯一**被接受的候选；没有或存在歧义时返回 nullptr。
    const catalog_entry *find(const std::string &id) const;
};

catalog build_catalog(const catalog_options &options);

} // namespace bridge
} // namespace dva
