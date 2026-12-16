// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 持久化 id 分配端口（P7-S0 冻结物 F-2，对应 P7 详细设计 §5.6 / §15.2 的 Q-14）
//
// ## 它解决的问题：两个"每进程从 1 开始"的计数器
//
// 现状有两处 id 来源，都是**实例状态、进程重启就归零**：
//   * `IngestionService::next_run_id_ = 1`（`IngestionService.h:119`）；
//   * `ResultAssembler::next_result_id_ = 0`，`next_result_id()` 返回 `++` 后的值
//     （`ResultAssembler.h:216`，注释里已经预告"P7 要把 id 持久化…改法会变"）。
//
// 而 `runs.run_id` 与 `results.result_id` 都是**主键**。第二天启动后重新从 1 编号，
// 就会与昨天的行撞主键——症状是"今天一条结果都存不进去"，且报错码是 `constraint`，
// 与"数据损坏"看起来一样。
//
// ## 为什么是端口，而不是"启动时注入一个起始整数"
//
// v1.0 的方案是启动时 `SELECT MAX(run_id)+1` 再注入。它只解决**单进程重启**：
// 两个实例同时启动会读到同一个 MAX，第二个 `INSERT` 撞主键。而本仓库明确允许多实例
// （P7 §5.1 / Q-8 已定），所以"起点相同"根本不是正确的抽象——**起点相同不代表后续不撞**。
//
// 真正的机制是 `id_sequences` 表 + 事务内 `UPDATE … RETURNING`（§5.6）：
// 读与占压成一条语句，多实例、多线程都只有一条路可走。端口存在的意义是让
// `application` 层（不认识 SQLite）能拿到号，而 `store` 层（认识 SQLite）负责原子性。
//
// ## 两个 id 一个机制
//
// `run_id` 与 `result_id` 共用同一张序列表（`name='run'` / `name='result'`），
// 拆成两个端口是因为**注入点不同**：`IngestionService` 只需要 run 号，
// `ResultAssembler` 只需要 result 号。给一个只需要 run 号的类塞一个能发 result 号的
// 接口，只会让它有机会"顺手"发一个不该发的号。
//
// ## 2026-11-02 补记（P7-A2.5-1 已落地，上面那段"现状"是历史）
//
// 两个计数器都已删除：`IngestionService` 与 `ResultAssembler` 的构造函数各多一个
// **无默认值**的 id 源引用，漏注入就是编译错误。上面第 8–11 行写的"现状有两处
// id 来源"保留下来是为了留证据（那段是这条端口为什么长成这样的理由），
// **不要再当成现状引用**。当前 id 来源只有两种：`store::SqliteIdSource`（结果库，
// 跨重启单调）与 `application::InMemoryIdSource`（结果不跨重启时，D-3）。

#pragma once

#include "dva/application/Types.h"

namespace dva {
namespace application {

/// 数据集 id 的来源。
///
/// **契约**：
/// 1. 返回的号在全库范围内唯一，跨进程、跨重启单调（不保证连续——崩在事务中间会消耗号）；
/// 2. 分配即消耗：调用方拿到号之后如果没写库，这个号就永久空缺。**不回收、不复用**
///    （复用会让"昨天删掉的 run 5"与"今天的 run 5"指向不同数据，历史追溯直接失效）；
/// 3. 实现必须是**事务内原子分配**，不是"读一个值再加一"。
struct IRunIdSource
{
    virtual ~IRunIdSource() = default;
    virtual TestRunId next_run() = 0;
};

/// 结果 id 的来源（Q-14 选 A：由应用层取号，`IResultStore::commit` 签名不变）。
///
/// 为什么不让 `commit` 自己分配（Q-14 的 B 方案）：`commit` 的幂等键**就是**
/// `ResultId`（`ResultStore.h:30-31`）。让被调用方决定幂等键，重试时就分不清
/// "同一次提交重发"与"新的一次提交"，而这两者的正确行为完全相反（前者返回成功、
/// 后者必须写新行）。
struct IResultIdSource
{
    virtual ~IResultIdSource() = default;
    virtual ResultId next_result() = 0;
};

} // namespace application
} // namespace dva
