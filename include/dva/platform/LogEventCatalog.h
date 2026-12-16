// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `ops/log-events.json`（已登记事件目录）的只读加载（LOG-VIEWER-REDESIGN §6）。
//
// ## 为什么在 platform
//
// 这个文件的活儿是三件：**找文件**（沿可执行文件目录往上探 `ops/`）、**读**、
// **解析 JSON**。三件都不属于展示层：
//   * `ui.may_include` 不含 `json`（`arch_check` C-05 会判红），而 `platform` 含；
//   * 找文件是策略（产品以目录形式分发，`ops/` 与 `dva.exe` 的相对位置是部署事实），
//     UI 自己猜"往上几层"必然与 CLI、插件各猜一套；
//   * 路径用 `std::filesystem` / 自带 exe 探测，**不引 Qt**——platform 是叶子，
//     头文件只暴露 POD 与自由函数（`platform/AGENTS.md` 规则 2）。
//
// ## 失败语义
//
// 读不到 / 解析失败**不抛异常、不影响调用方继续跑**：`entries` 为空、`error` 有值。
// 调用方（日志页）据此退化为"只有扫描发现的未登记事件"，并把原因显示在
// 事件下拉顶部——静默降级会让用户以为"事件就是只有这么几个"。

#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace dva {
namespace log {

/// 目录里的一条登记项（`ops/log-events.json` 的 `events[]` 元素）。
struct EventEntry
{
    std::string event; ///< 稳定标识，如 `io.dxd.slots`
    std::string category; ///< 冻结分类（LOG-DESIGN §3.2），如 `io`
    std::string channel; ///< `log` / `diag`；目录里可能缺这项
};

struct EventCatalog
{
    std::vector<EventEntry> entries; ///< 按 `event` 字典序
    std::string error; ///< 空 = 正常

    bool ok() const noexcept { return error.empty(); }
};

/// 加载事件目录。
///
/// `explicit_path` 非空时**只**试它（用例与 `dva-cli` 用它钉死路径）；
/// 为空时按下列顺序找第一个存在的候选：
///   1. 当前工作目录下的 `ops/log-events.json`（源码树里跑的场景）；
///   2. 可执行文件所在目录及其上 4 级任意一级的 `ops/log-events.json`
///      （`build/<tree>/bin/Release/dva.exe` → 仓库根的 `ops/`）。
///
/// 解析走 `dva::json`（全仓唯一实现，C-25）；缺 `events` 数组、条目缺 `event`
/// 名、目录为空都算失败，原因写进 `error`。
EventCatalog load_event_catalog(const std::string &explicit_path = std::string());

} // namespace log
} // namespace dva
