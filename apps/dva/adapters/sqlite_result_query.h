// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `IResultQuery` 的 SQLite 实现（P7-A4 / T-STORE-022）
//
// ## 两处换算必须显式
//
// 1. **ns ↔ ms**：端口两端是纳秒闭区间，库里是毫秒。下界**向上取整**、上界**向下取整**
//    ——直接 `ns/1e6` 会把相邻毫秒的行也算进来（`1000001ns` 会被当成 `1ms`）。
// 2. **状态枚举**：`ResultComputeState`（5 态）是 UI 口径，`TaskState`（8 态）是库里口径。
//    映射用 `ports/ResultQuery.h` 里的 `to_compute_state` 的**逆**，且逆映射是多对一
//    （`kRunning` 对应 4 个未终态），所以过滤时要把那 4 个值都放进 IN。

#pragma once

#include "dva/application/ports/ResultQuery.h"
#include "dva/store/Database.h"

namespace dva {
namespace app {

class SqliteResultQuery final : public application::IResultQuery
{
public:
    explicit SqliteResultQuery(store::Database &db);

    application::ResultQueryPage list(const application::ResultFilter &filter,
                                      const std::string &cursor,
                                      std::size_t limit) override;

private:
    store::Database &db_;
};

} // namespace app
} // namespace dva
