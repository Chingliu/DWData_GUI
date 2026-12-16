// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 文件清单查询端口（T-UI-014，对应 P9 详细设计 §8.5.1、§6.1 的"已知缺口"）
//
// ## 为什么必须有它
//
// `IRunRepository` 只按 `TestRunId` 单查，`Journal` 只有 `DiscoveryKey`（约 100 B/条、
// 无状态）。三张表（源数据"最近文件"、离线"历史文件"、结果"记录"）都需要"按条件
// 列出一批"，所以必须新增端口。P9 **只提契约**，实现归 application/P7。
//
// ## S2 的实现是 **session 域**
//
// P7 的 SQLite 是 0%，没有索引可查。设计 §6.1 已登记降级：
// "在此之前，源数据页表格只能显示本次运行内发现并登记的文件"。
// 所以 `FileQueryPage::scope` 如实标 `kSession`，UI **必须**让用户看见"仅本次运行"——
// 让用户以为在看历史，比空表危险得多。
//
// ## 错误不是空列表
//
// 目录不可达 / 索引未建必须填 `error`。把"查不到"渲染成"没有文件"是本仓记过的
// 第一类假绿（判据要的症状机器看不见）。

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace dva {
namespace application {

/// 文件标识。S2 用"稳定路径 + 大小 + mtime"拼出的串（`DiscoveryKey::str()` 的口径），
/// 因为它同时是游标与去重键；P7 落地后可换成单调序号，**调用方不许解析它**。
using FileId = std::string;

enum class FileParseState {
    kUnknown = 0,
    kPending, ///< 已发现，尚未解析
    kParsed,
    kFailed,
    kSkipped, ///< 幂等命中（不是错误）
};

enum class FileArchiveState {
    kUnknown = 0,
    kNotArchived,
    kArchived,
    kArchiveFailed,
};

enum class FileSortKey {
    kDiscoveredAtDesc = 0,
    kDiscoveredAtAsc,
    kNameAsc,
};

/// 查询结果的域。UI 必须据此显示"仅本次运行"（§8.5.2 的同口径）。
enum class QueryScope {
    kSession = 0,
    kPersistent,
};

struct FileFilter
{
    std::vector<int> test_item_index; ///< 空 = 不过滤
    std::vector<FileParseState> parse_state;
    std::vector<FileArchiveState> archive_state;
    std::int64_t discovered_from_unix_ns = 0; ///< 0 = 不限
    std::int64_t discovered_to_unix_ns = 0;
    std::string name_substring; ///< 空 = 不过滤
};

struct FileRow
{
    FileId id;
    std::string display_name;
    std::string path;
    int test_item_index = -1;
    /// 项目**显示名快照**（设计 D-7）：行登记时的 `TestItemContext::name_snapshot()`。
    /// 空 = 无项目上下文——UI 显示 `—`，**不拿 `test_item_index` 反推项目名**
    /// （旧索引只是配置数组下标，改配置后数字会指向别的项目）。
    std::string test_item_name;
    FileParseState parse_state = FileParseState::kUnknown;
    FileArchiveState archive_state = FileArchiveState::kUnknown;
    std::int64_t discovered_at_unix_ns = 0;
    std::uint64_t bytes = 0;
    /// 解析失败时的**稳定错误码**（UI 只翻译，不解释文本）。
    std::string error_code;
};

struct FileQueryError
{
    enum class Kind {
        kNone = 0,
        kUnavailable, ///< 端口未装配（D-14 的第一态）
        kIndexMissing, ///< 索引没建（S2 的 session 索引未初始化）
        kDirUnreachable,
        /// 过滤条件本身非法（`from > to`、limit 为 0 之类）。
        ///
        /// 与"空结果"必须分开：空结果是**查了、没有**，非法条件是**没查**。
        /// 混成一个空列表会让 UI 显示"无数据"，而用户其实填错了范围
        /// （P7 §6.1 的 `from > to` 就是这一档）。
        kInvalidRange,
        kInternal,
    };
    Kind kind = Kind::kNone;
    std::string code; ///< 稳定码，UI 按码查文案
    std::string detail; ///< 只进日志，不上屏
};

struct FileQueryPage
{
    std::vector<FileRow> rows;
    /// 空 = 没有更多。**不透明**：UI 不许解析它（换排序键时游标语义要能变）。
    std::string next_cursor;
    bool total_exact = false; ///< false 时 `total` 只是下界，UI 显示"约 N 条"
    std::uint64_t total = 0;
    bool truncated = false; ///< 大目录：本次只扫了前 N 条
    QueryScope scope = QueryScope::kSession;
    FileQueryError error;
};

struct IFileQuery
{
    virtual ~IFileQuery() = default;

    /// 游标式分页：`cursor` 为空表示第一页。
    /// 排序键必须是**原始类型**（时间戳/名字），不是显示字符串。
    virtual FileQueryPage list(const FileFilter &filter, FileSortKey sort,
                               const std::string &cursor, std::size_t limit) = 0;
};

} // namespace application
} // namespace dva
