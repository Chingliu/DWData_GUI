// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 「最近文件」的**持久域**来源（跨重启可见的"今日"）。
//
// ## 为什么不是直接换掉 `IFileQuery`
//
// `FileQueryAdapter`（session 域）是**流水线在写**的那张表：状态最新、但进程一退
// 就空。而用户问的是"今天发现和分析过哪些文件"——重启一次就看不见，等于没有
// 历史。持久域的 `files` + `source_occurrences` 本来就在写，只是从来没人按时间窗
// 读它（`SqliteDailyStats` 读它是为了四张统计卡，这里是明细）。
//
// ## 为什么不是 `SqliteFileQuery`（P7-A4 的实现）
//
// 那个实现查的是 `files` 表，而 `files` 行**只在 run 落库时**才写（`ensure_file`）：
//   * 解析失败的文件**不在** `files` 里，只在 `source_occurrences` 里；
//   * `files.parse_state` / `archive_state` 两列在生产写入路径上**从不更新**
//     （`ensure_file` 只写身份、大小、时间），照直读会整列显示"未知"。
// 所以这里按 `identity_key` 把两边合起来，状态从 occurrence 的状态推：
// 归档发生在解析之前（`PipelineHost::handle()` 的顺序），所以"解析过/解析失败"
// 都意味着**已经归档**。这条推导写在实现里，不散落在界面。
//
// ## 为什么是 app 层接口而不是 `application` 端口
//
// 与 `IDailyStatsSource` 同一条理由：端口清单冻结（ADR-0018 v2 的 10 个），
// 这条查询只有源数据页在用、没有跨层契约客户；放 app 层还能让用例注入假实现，
// 不必把 store 拖进 UI 用例。

#pragma once

#include "dva/application/ports/FileQuery.h"

#include <cstdint>
#include <string>
#include <vector>

namespace dva {
namespace app {

class IRecentFilesSource
{
public:
    virtual ~IRecentFilesSource() = default;

    /// 查询**从 `since_unix_ns` 起**（含）发现/解析过的文件，按发现时间倒序，
    /// 最多 `limit` 行。同一 `identity_key` 只返回一行，两个字段来自不同的尝试：
    ///   * `discovered_at_unix_ns` = **最近一次**发现（重放也算一次发现）；
    ///   * `parse_state` / `archive_state` = 最近一次**已终结**的那次尝试
    ///     （重放造成的 `pending` 不该把"已解析"盖回去）。
    /// 两个字段的口径不同是**有意**的：时间列问的是"这个文件什么时候出现的"，
    /// 状态列问的是"它到底处理成了没有"。
    ///
    /// 边界由调用方算（`local_midnight_unix_ns`），实现方**不自己调 `time()`**：
    /// 否则用例无法固定"现在"，而跨零点正是这类查询最容易错的时刻。
    ///
    /// `error_code` 非空 = 查不了（库没升级/表缺失）。**错误不是空列表**：
    /// 空列表是"今天确实没有文件"，两者对用户的下一步动作完全不同（D-14）。
    virtual std::vector<application::FileRow> recent(std::int64_t since_unix_ns,
                                                     std::size_t limit,
                                                     std::string *error_code) const = 0;
};

} // namespace app
} // namespace dva
