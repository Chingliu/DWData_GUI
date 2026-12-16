// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// Dewesoft SDK 的运行时绑定（P3-S3，ADR-0007）
//
// **这是整个 plugins 层唯一允许 dlopen / LoadLibrary 的文件**
// （dependency-rules.json 的 C-09 allow_paths 只放行它）。
//
// 为什么必须运行时加载而不是静态链接：
//   SDK 只提供 .dll / .so，**没有 .lib 导入库**；官方示例 DWLoadLib.h 本身就是
//   函数指针模式。自己 dumpbin 造 .lib 是供应商未承诺的用法，而且失败模式是
//   "进程启动时找不到符号"——用户看到"程序打不开"而不是"dxd 格式不可用"，
//   直接违反"降级是模块级"（QA2）。
//
// 降级契约（ADR-0007 五条约束之 2）：加载失败必须让插件仍能加载、只是能力缺失，
// 不得崩溃、不得中止宿主启动。

#pragma once

#include "sdk_types.h"

#include <cstdint>
#include <string>

namespace dva {
namespace io_dxd {
namespace sdk {

/// SDK 函数表。全部为 nullptr 表示未加载。
struct api
{
    void *module = nullptr;

    std::int32_t (*get_version_ex)(std::int32_t *, std::int32_t *, std::int32_t *) = nullptr;
    std::int32_t (*init)() = nullptr;
    std::int32_t (*deinit)() = nullptr;
    std::int32_t (*add_reader)() = nullptr;
    std::int32_t (*get_num_readers)(std::int32_t *) = nullptr;
    std::int32_t (*set_active_reader)(std::int32_t) = nullptr;
    std::int32_t (*open_data_file)(const char *, DWFileInfo *) = nullptr;
    std::int32_t (*close_data_file)() = nullptr;
    std::int32_t (*get_channel_list_count)() = nullptr;
    std::int32_t (*get_channel_list)(DWChannel *) = nullptr;
    std::int32_t (*get_channel_props)(std::int32_t, std::int32_t, void *, std::int32_t *) = nullptr;
    std::int64_t (*get_scaled_samples_count)(std::int32_t) = nullptr;
    std::int32_t (*get_scaled_samples)(std::int32_t, std::int64_t, std::int32_t, double *,
                                       double *) = nullptr;

    bool loaded() const noexcept { return module != nullptr && init != nullptr; }
};

/// 加载结果。失败时 reason 是面向用户的中文（可直接上屏）。
struct load_result
{
    bool ok = false;
    std::string version; // "5.0.8"；未知时为空
    std::string reason;
    std::string path; // 实际加载的路径（诊断用）
};

/// 全局唯一的 SDK 句柄。
///
/// 为什么是全局而不是每实例一份：SDK 的 reader 槽位是**进程级**的
/// （DWAddReader / DWSetActiveReader 都是全局状态），每实例一份函数表毫无意义。
/// 槽位分配由 session.cpp 的槽位池负责。
api &instance();

/// 加载并自检（幂等）。第一次调用做实际工作，之后返回缓存结果。
///
/// 查找顺序（T-REL-016：不从当前工作目录找，避免加载不可信目录里的库）：
///   1. 环境变量 DVA_DXD_SDK_PATH（完整路径）
///   2. 可执行文件同目录
///   3. 插件同目录
///   4. 系统搜索路径（交给 LoadLibrary / dlopen 自己找）
load_result load();

/// 版本是否满足最低要求（>= 5.0.8）。解析失败视为不满足。
bool version_at_least(const std::string &have, int major, int minor, int patch);

} // namespace sdk
} // namespace io_dxd
} // namespace dva
