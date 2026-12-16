// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `IFileQuery` 的 **session 域**生产实现（T-UI-014 / S2-I2，规格 §8.5.1）
//
// ## 它是什么、不是什么
//
// 是：一张内存索引 `FileId → FileRow`，由"发现/解析/失败"三处回填；
//    查询按过滤 + 排序 + 游标分页返回。
// 不是：历史库。P7 的 SQLite 是 0%，所以每页 `scope` 恒为 `kSession`，
//    UI 必须显示"仅本次运行"（设计 §6.1 的已知缺口 + §8.5.2 的同口径）。
//
// ## 为什么游标是"排序键 + id"而不是下标
//
// 下标游标在"翻页期间新增文件"时会重复或漏行（设计 §8.5.1 明令游标式而非 offset）。
// 这里用"上一页最后一行的（排序键, id）"，下一页取**严格在其之后**的行：
// 新增文件要么落在已翻过的位置（不影响后续），要么出现在后续页——两种都不会重复。

#pragma once

#include "dva/application/ports/FileQuery.h"

#include <map>
#include <string>
#include <vector>

namespace dva {
namespace app {

class FileQueryAdapter final : public application::IFileQuery
{
public:
    /// 回填/更新一行（同 id 覆盖）。扫描与解析结果都走这里。
    void upsert(application::FileRow row);

    /// 只改状态（解析完成后回填），行不存在则忽略。
    void set_parse_state(const application::FileId &id,
                         application::FileParseState state,
                         const std::string &error_code = std::string());

    /// 清空（换目录/重启会话）。
    void clear();

    /// 注入错误：`kUnavailable` / `kIndexMissing` / `kDirUnreachable`。
    /// 三种"查不到"的原因对用户的下一步动作完全不同（D-14），不能压成空列表。
    void set_error(application::FileQueryError error);
    void clear_error();

    std::size_t size() const;

    application::FileQueryPage list(const application::FileFilter &filter,
                                   application::FileSortKey sort,
                                   const std::string &cursor, std::size_t limit) override;

private:
    std::map<application::FileId, application::FileRow> rows_;
    application::FileQueryError error_;
};

} // namespace app
} // namespace dva
