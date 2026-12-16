// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 持久化 id 分配（P7-A1 / T-STORE-030，设计 §5.6）
//
// ## 为什么不是 `MAX(id)+1`
//
// 两条计数器（`IngestionService.h:119`、`ResultAssembler.h:216`）都是每进程从 1 开始，
// 而 `runs.run_id` / `results.result_id` 都是主键——第二天启动必撞。
// 换成 `SELECT MAX(id)+1` 只解决单进程重启：两个实例同时启动会读到同一个 MAX。
//
// 真正的机制是**一条语句同时完成"读"和"占"**：
//
//     UPDATE id_sequences SET next_id = next_id + 1 WHERE name = ? RETURNING next_id - 1
//
// 没有"读后写"的窗口，所以多实例、多线程都只有一条路可走。
//
// ## 分配即消耗
//
// 崩在事务中间会永久消耗一个号。这是**有意**的：回收号会让"昨天删掉的 run 5"
// 与"今天的 run 5"指向不同数据，历史追溯直接失效。号段有空隙不是问题，
// 号段被复用才是。
//
// ## 必须与插入同事务
//
// 本函数只保证"号唯一"，**不保证**"号被用上了"。调用方应当：
//
//     BEGIN IMMEDIATE;
//     id = allocate_id(db, "run", &err);
//     INSERT INTO runs(run_id, ...) VALUES(id, ...);
//     COMMIT;
//
// 分开两个事务时唯一的后果是"号被浪费"，不会出现两个 run 同号——
// 但反过来（先 INSERT 后取号）会写出 `run_id = 0` 的行，那是数据损坏。

#pragma once

#include "dva/store/Database.h"

#include <cstdint>

namespace dva {
namespace store {

/// 序列表的名字。**只允许这两个**（将来加新 id 类型时在这里加，不要散落字符串）。
inline constexpr const char *kSeqRun = "run";
inline constexpr const char *kSeqResult = "result";

/// 建立 `id_sequences` 并补齐两条初始行（幂等）。
///
/// 为什么由代码建而不是只靠 schema 文件：迁移 v1 与"库已存在但序列表空"是两件事。
/// 后者会发生在"手工删过行"或"从旧库升级"的场景，此时 `allocate_id` 会返回
/// `kNotFound`——启动时补一次，比让用户看到"序列不存在"要好。
StoreError ensure_sequences(Database &db);

/// 分配一个 id。失败返回 0 并填 `err`（`kNotFound` = 序列名没登记）。
std::uint64_t allocate_id(Database &db, const char *name, StoreError *err);

/// 把某个序列的下一个号设成 `next`（**只用于测试与迁移**）。
///
/// 生产路径不该调用它：一旦有人用它"修正"号段，就回到了"号段可被外部决定"的老路。
StoreError set_next_id(Database &db, const char *name, std::uint64_t next);

} // namespace store
} // namespace dva
