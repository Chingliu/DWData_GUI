// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `IRunHistoryQuery` 的 SQLite 实现（P7-A3 / T-STORE-033）
//
// ## 写入方法为什么不在端口上
//
// `IRunHistoryQuery` 是**只读**端口（见其头注释）：端口一旦能写，就会有人绕开
// `IngestionService` 直接造 run 行，`run_id` 的单调性与 `id_sequences` 的唯一性
// 立刻失效。所以登记入口是本类的 `record()`，只有装配层拿得到它。
//
// ## 为什么不实现 `IRunRepository`
//
// 那个端口的 `find_parsed()` 要返回**含样本**的 `ParsedRun`（`RunRepository.h:48`），
// 而样本永不入库。本类只回答"元数据"，所以它实现的是 `IRunHistoryQuery`
// （`find_meta` / `find_channel`），名字里带 History 就是为了不再混淆。

#pragma once

#include "dva/application/Ingestion.h"
#include "dva/application/ports/RunHistoryQuery.h"
#include "dva/store/Database.h"

namespace dva {
namespace app {

class SqliteRunHistory final : public application::IRunHistoryQuery
{
public:
    explicit SqliteRunHistory(store::Database &db);

    /// 登记一次打开（runs + channels + 源文件台账）。幂等：同一 `run_id` 不覆盖。
    ///
    /// 返回 `false` 时 `err` 是 `"<code>: <detail>"`，与 `IResultStore` 的口径一致。
    bool record(const application::ParsedRun &parsed, std::string *err);

    std::optional<application::RunMeta> find_meta(application::TestRunId id) const override;
    std::optional<application::ChannelMeta> find_channel(application::TestRunId run_id,
                                                        application::ChannelId channel) const override;
    std::size_t size() const override;

private:
    store::Database &db_;
};

} // namespace app
} // namespace dva
