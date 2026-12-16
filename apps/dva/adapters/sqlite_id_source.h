// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 持久化 id 的 SQLite 实现（P7-A3 / T-STORE-030）
//
// 一个类同时实现 `IRunIdSource` 与 `IResultIdSource`：它们共用同一张
// `id_sequences`（`name='run'` / `'result'`），拆成两个类只会多一份连接引用。
//
// 注入点仍然分开（`IngestionService` 只要 run 号、`ResultAssembler` 只要 result 号），
// 那是端口层面的划分，与实现是不是同一个类无关。

#pragma once

#include "dva/application/ports/IdSource.h"
#include "dva/store/Database.h"

namespace dva {
namespace app {

class SqliteIdSource final : public application::IRunIdSource,
                             public application::IResultIdSource
{
public:
    explicit SqliteIdSource(store::Database &db);

    /// 分配失败返回 0（`0` 在 `run_id`/`result_id` 里都是非法值，调用方据此拒绝）。
    application::TestRunId next_run() override;
    application::ResultId next_result() override;

private:
    store::Database &db_;
};

} // namespace app
} // namespace dva
