// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// id 分配的实现（P7-A1 / T-STORE-030）
//
// 本文件**不** include sqlite3.h：分配逻辑只用 `Database`/`Statement`。
// 需要 SQL 能力时走门面，是这个层唯一的规矩。

#include "dva/store/IdSequence.h"

#include <string>

namespace dva {
namespace store {

StoreError ensure_sequences(Database &db)
{
    StoreError err = db.exec("CREATE TABLE IF NOT EXISTS id_sequences ("
                             "  name    TEXT    PRIMARY KEY,"
                             "  next_id INTEGER NOT NULL"
                             ") STRICT");
    if (!err.ok()) {
        return err;
    }

    // 两条初始行：存在则不动（`DO NOTHING`），所以这个函数可以每次启动都跑。
    return db.exec("INSERT INTO id_sequences(name, next_id) VALUES('run', 1) "
                   "ON CONFLICT(name) DO NOTHING;"
                   "INSERT INTO id_sequences(name, next_id) VALUES('result', 1) "
                   "ON CONFLICT(name) DO NOTHING");
}

std::uint64_t allocate_id(Database &db, const char *name, StoreError *err)
{
    if (err != nullptr) {
        err->clear();
    }

    // 一条语句完成"读 + 占"：没有读后写的窗口。
    auto stmt = db.prepare("UPDATE id_sequences SET next_id = next_id + 1 "
                           "WHERE name = ? RETURNING next_id - 1",
                           err);
    if (!stmt) {
        return 0;
    }
    if (StoreError bind = stmt->bind_text(1, name); !bind.ok()) {
        if (err != nullptr) {
            *err = bind;
        }
        return 0;
    }

    StoreError step_err;
    if (!stmt->step(&step_err)) {
        if (!step_err.ok()) {
            if (err != nullptr) {
                *err = step_err;
            }
            return 0;
        }
        // 没有行返回 = 序列名不存在。**不能**返回 0 当"成功"：
        // 0 在 `result_id` 里的含义是"没有结果"，在 `run_id` 里是非法值。
        if (err != nullptr) {
            err->code = code::kNotFound;
            err->detail = std::string("id sequence not found: ") + name;
        }
        return 0;
    }

    const auto value = static_cast<std::uint64_t>(stmt->column_int64(0));
    return value;
}

StoreError set_next_id(Database &db, const char *name, std::uint64_t next)
{
    StoreError err;
    auto stmt = db.prepare("UPDATE id_sequences SET next_id = ? WHERE name = ?", &err);
    if (!stmt) {
        return err;
    }
    if (StoreError bind = stmt->bind_int64(1, static_cast<std::int64_t>(next)); !bind.ok()) {
        return bind;
    }
    if (StoreError bind = stmt->bind_text(2, name); !bind.ok()) {
        return bind;
    }
    StoreError step_err;
    stmt->step(&step_err); // UPDATE 无行返回，`step` 返回 false 是正常的
    return step_err;
}

} // namespace store
} // namespace dva
