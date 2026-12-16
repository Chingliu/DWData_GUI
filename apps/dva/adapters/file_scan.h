// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 一次性目录扫描：把"目录里有什么"变成 `IFileQuery` 的行（S2-I2）
//
// ## 为什么不是 `MonitorSession`
//
// `MonitorSession::run()` 是**阻塞循环**，设计 §9.1 明确"P9 不新建任何线程"——
// 连续监控要跑在 P5 的会话线程上，那是 S2 之后的事（计划里已登记）。
// S2 的表格需要"有一批真实文件可看"，一次性扫描（`kManual` 语义）就够，
// 而且它可以在 UI 线程上按需触发，不引入并发。
//
// ## 只登记，不解析
//
// 扫描把行标成 `kPending`，**不**调 `ingest`。理由：扫一个目录就顺手读 109 MB，
// 会让"打开页面"变成"等半分钟"。解析是显式动作（行内"重试解析"），归 S2-I4。

#pragma once

#include "adapters/file_query.h"

#include <string>

namespace dva {
namespace app {

struct ScanSummary
{
    bool ok = false;
    /// 稳定码：`directory_unreadable` / `enumerate_failed`（空 = 成功）
    std::string error_code;
    std::size_t discovered = 0; ///< 本次登记的行数（.dxd / .dxz）
};

/// 扫描 `dir` 下的一层文件，把 `.dxd` / `.dxz` 登记进 `out`（同 id 覆盖）。
///
/// 失败时**同时**给 `out` 注入错误：表格据此显示"目录不可达"而不是空表。
/// `project_index` 由调用方给（S2 是项目下拉的当前选择），**不在这里猜**。
ScanSummary scan_directory(const std::string &dir, int project_index, FileQueryAdapter &out);

} // namespace app
} // namespace dva
