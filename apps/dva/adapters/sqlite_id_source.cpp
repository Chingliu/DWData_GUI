// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 持久化 id 的实现（P7-A3）。原子性由 `store::allocate_id` 的一条
// `UPDATE … RETURNING` 保证，这里只做错误收敛。

#include "sqlite_id_source.h"

#include "dva/store/IdSequence.h"

namespace dva {
namespace app {

SqliteIdSource::SqliteIdSource(store::Database &db) : db_(db)
{
    // 序列表由迁移建，但**两行初始值不由 DDL 写**（`docs/specs/schema-v1-*.sql` 只建表）。
    // 不补的话每次分配都返回 0 + `not_found`——而调用方看到的是"id 是 0"，
    // 离真正的原因（序列没登记）隔着一层。
    // `ensure_sequences` 是幂等的（`ON CONFLICT DO NOTHING`），每次构造跑一次没有代价。
    store::StoreError err;
    store::ensure_sequences(db_);
}

application::TestRunId SqliteIdSource::next_run()
{
    store::StoreError err;
    return static_cast<application::TestRunId>(store::allocate_id(db_, store::kSeqRun, &err));
}

application::ResultId SqliteIdSource::next_result()
{
    store::StoreError err;
    return static_cast<application::ResultId>(store::allocate_id(db_, store::kSeqResult, &err));
}

} // namespace app
} // namespace dva
