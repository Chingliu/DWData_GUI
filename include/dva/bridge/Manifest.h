// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
#pragma once

// dva::bridge —— 插件 Manifest v0（加载前的静态声明）。
// REQ-BRG-002（覆盖链见 dva/docs/specs/REQ-BRG-002.md）。
//
// 为什么要 Manifest：`dva_module_entry` 只有把动态库**加载进进程**之后才能调用。
// 而"这个 .dll 是不是 x86_64 的、ABI 够不够、ID 重复不重复"这些判断，必须在
// 执行插件代码**之前**做完——否则"筛选"就变成了"先执行再判断"，供应链风险直接
// 变成运行时风险。
//
// 设计口径（P2-DETAILED-DESIGN §19.7）：v0 **只固化宿主真正会用来做决策的字段**。
// 每一个非 reserved 字段，都必须能指出宿主代码里读取它的位置；找不到读取点的
// 字段一律降级为 reserved。这条判据由 `tools/check_contract_sources.py` 强制。
//
// 三个版本必须分开（§3.2）：manifest schema 版本（本文件的结构）、插件版本
// （`version`）、ABI 版本（`abi_major` / `abi_minor_min`）。用插件版本冒充 ABI
// 版本，会让"插件升了个补丁号"看起来像"ABI 变了"。
//
// 边界：本层只做**静态**判定，不加载动态库、不执行插件代码。运行时事实与声明的
// 交叉核对发生在 plugin_host::load()（阶段 B），本文件不碰。

#include "dva/abi/dva_abi.h"

#include <cstdint>
#include <string>
#include <vector>

namespace dva {
namespace bridge {

// Manifest schema 版本。v0 的编号是 1——"v0" 是设计阶段的名字，不是文件里的值。
// 文件里写别的值一律拒绝：未知格式的解析结果不可信，不能"尽力而为"。
constexpr std::int32_t kManifestSchemaVersion = 1;

// 一条 Manifest 的强类型视图（解析 + 校验通过后的结果）。
struct manifest
{
    std::int32_t schema_version = 0;
    std::string id; // 反向域名，如 org.dva.io.dxd
    std::string version; // 插件实现版本，只用于诊断/证据
    std::uint32_t abi_major = 0;
    std::uint32_t abi_minor_min = 0; // 插件要求宿主至少达到的 minor
    std::string platform; // windows / linux / any
    std::string arch; // x86_64 / arm64 / any
    std::string entry_symbol = DVA_ABI_ENTRY_SYMBOL;
    std::vector<std::string> depends; // 仅用于"缺依赖时给可读诊断"

    // 路径（全部是规范化后的绝对路径；诊断与冲突检测都用它，不用原始输入）。
    std::string manifest_path;
    std::string library_path;

    // reserved 字段的语法占位是否出现。**不做语义校验**——它们对应的运行时
    // 事实源（list_ops）在 P2 已被明确否决（ADR-0004），先定格式再定语义正是
    // "第二事实源"的成因。
    bool has_reserved_capabilities = false;
    bool has_reserved_validation = false;
    bool has_reserved_requirements = false;
};

// Manifest 相关的稳定错误码。程序逻辑按码分支，**不得**解析 message 文本
// （设计 §7.2：自由文本只给人看）。
enum class manifest_error : std::uint32_t {
    none = 0,
    file_missing, // 文件不存在 / 不可读
    parse_error, // JSON 语法错
    missing_field, // 必需字段缺失
    wrong_type, // 字段类型不对
    unsupported_schema, // schema_version 不认识
    invalid_id, // ID 不是反向域名形式
    invalid_version, // 版本号格式非法
    invalid_platform, // platform / arch 取值不在枚举内
    platform_mismatch, // 与当前环境不匹配（可解释的拒绝，不是错误）
    arch_mismatch,
    abi_incompatible, // abi_major 不等，或要求的 minor 超过宿主
    path_rejected, // 路径越界 / 非法
    duplicate_id, // 同一注册范围内 ID 重复（歧义默认拒绝）
};

const char *manifest_error_name(manifest_error code) noexcept;

// 解析/校验结果。失败时 `field` 指出**哪一个字段**不合法——只报"manifest 非法"
// 等于把定位工作丢回给现场。
struct manifest_result
{
    bool ok = false;
    manifest value;
    manifest_error code = manifest_error::none;
    std::string field;
    std::string message;
};

// 宿主环境：静态校验要对比的"我们这边是什么"。
struct host_env
{
    std::uint32_t abi_major = DVA_ABI_MAJOR;
    // 宿主能支持的最高 minor。插件的 abi_minor_min 超过它就装不上。
    std::uint32_t abi_minor = DVA_ABI_MINOR;
    std::string platform; // 由 current_platform() 填
    std::string arch; // 由 current_arch() 填
};

std::string current_platform(); // "windows" / "linux" / "other"
std::string current_arch(); // "x86_64" / "arm64" / "other"
host_env default_host_env();

// 解析 JSON 文本（不做环境校验）。source_path 只用于填 manifest_path 与诊断。
manifest_result parse_manifest(const std::string &text, const std::string &source_path);

// 读文件 + 解析（阶段 A 的前半：语法与 schema）。
manifest_result load_manifest(const std::string &path);

// 阶段 A 的后半：语义、平台/架构匹配、ABI 兼容性。
// 与 parse 分开，是为了让"文件读不出来"和"文件读出来了但这台机器装不了"
// 产生不同的诊断——现场处置方式完全不同。
manifest_result validate_manifest(const manifest &decl, const host_env &env);

// 路径工具（供 catalog 与测试共用）。
// 词法规范化：折叠分隔符、消解 "." 与 ".."；不做符号链接解析。
std::string normalize_path(const std::string &path);
bool path_is_absolute(const std::string &path);
// path 是否位于 root 之内（含 root 自身）。两边都必须是规范化后的绝对路径。
bool path_within(const std::string &root, const std::string &path);
// 尽力把已存在的路径解析成"真实路径"（POSIX: realpath；Windows: GetFullPathNameW）。
// 失败时返回规范化后的输入。**Windows 侧不解析 symlink/junction**——该限制
// 登记在 docs/architecture/PLUGIN-TRUST-BOUNDARY.md，不假装做到了。
std::string resolve_real_path(const std::string &path);

// 由库文件名推导同目录的 manifest 路径：`foo.dll` → `foo.manifest.json`。
std::string manifest_path_for_library(const std::string &library_path);
// 反向推导：`foo.manifest.json` → `foo.dll` / `foo.so`。
// 这是**部署约定**，不是 ABI 契约：manifest 与库必须同名同目录，否则一个
// manifest 可以被指向任意库，ID 与产物之间的对应关系就断了。
std::string library_path_for_manifest(const std::string &manifest_path);

} // namespace bridge
} // namespace dva
