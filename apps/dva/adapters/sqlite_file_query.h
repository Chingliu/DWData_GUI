// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `IFileQuery` 的持久域实现（P7-A4 / T-STORE-019）
//
// 与 `FileQueryAdapter`（session 域，扫目录）的区别只在数据来源：本类查 `files` 表。
// 端口不变、页面不变——这正是 `QueryScope` 存在的意义。

#pragma once

#include "dva/application/ports/FileQuery.h"
#include "dva/store/Database.h"

namespace dva {
namespace app {

class SqliteFileQuery final : public application::IFileQuery
{
public:
    explicit SqliteFileQuery(store::Database &db);

    application::FileQueryPage list(const application::FileFilter &filter,
                                    application::FileSortKey sort,
                                    const std::string &cursor,
                                    std::size_t limit) override;

private:
    store::Database &db_;
};

} // namespace app
} // namespace dva
