// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 启动恢复协议（P7-A1 / T-STORE-032，设计 §5.9）
//
// ## 它解决什么问题
//
// 写入顺序是"写载荷临时文件 → fsync → rename → INSERT → COMMIT"。正常失败路径上
// 每一处都有清理代码，但**进程被 kill / 断电时没有任何人执行清理**。于是会留下三类残骸：
//
//   ① `.tmp` 临时文件（写到一半）；
//   ② 正式载荷目录，但库里没有对应行（rename 完成、事务没提交）；
//   ③ 库里有行，载荷文件没了（事务提交了、文件系统没落盘，或用户手工删了目录）。
//
// 三类各自有明确归宿，**没有一个该被静默删除**。
//
// ## 三条纪律
//
// 1. 孤儿目录**移到** `payloads/_orphan/<ts>/`，不删。清理动作本身可能是 bug
//    （比如下面那条 SQL 写错了），直接删就没有回头路。何时真删由用户决定。
// 2. 缺载荷的行**只标记不修复**：把"载荷缺失"修成"删掉这条结果"会让用户以为数据丢了；
//    标记之后详情页能说清"这条结果还在，图没了"。
// 3. 恢复**可重入**：跑到一半再崩，下次打开继续。每步都是幂等扫描，
//    不做"上次跑到第几步"的状态机——那种状态机自己也会被 kill 打乱。
//
// ## A1 的范围
//
// 本切片只做"存在性"判定。CRC32 校验与 `result_outputs.payload_crc32` 的比对属于 A2
// （那时才有写载荷的代码，也才有可比对的对象）。**不要**在这里加一个恒真的 CRC 分支
// 来"看起来完整"。

#pragma once

#include "dva/store/Database.h"

#include <string>

namespace dva {
namespace store {

struct RecoveryReport
{
    /// 删掉的 `.tmp` 文件数。
    int temp_files_removed = 0;
    /// 移到 `_orphan` 的目录数（每个目录对应一个"库里没有的 result_id"）。
    int orphan_dirs_moved = 0;
    /// 标成 `payload_state=2`（载荷缺失）的结果数。
    int payloads_missing = 0;
    /// 有载荷且文件齐全的结果数（诊断用：它 + missing 应等于有输出的结果数）。
    int payloads_present = 0;
    /// 本次的孤儿目录根（`payload_root/_orphan/<ts>`）；没有孤儿时为空。
    std::string orphan_root;

    // ---- 上次是否正常退出（P7-A5 / T-STORE-042）----------------------------
    //
    // 判据在 `schema_meta.clean_shutdown`：启动时写 `'0'`，正常退出时写 `'1'`。
    // 进程被 kill / 断电 → 析构不会跑 → 这一行留在 `'0'`，下次打开就知道"上次不干净"。
    /// 上次没有正常退出。**新建库视为干净**（没有"上次"这回事）。
    bool unclean_shutdown = false;
    /// 本次是否跑了 `PRAGMA quick_check`（只在 `unclean_shutdown` 时跑——
    /// 每次启动都跑会让大库的开机时间变成秒级，而收益只在"上次崩了"之后才有）。
    bool quick_check_ran = false;
    bool quick_check_ok = true;
    /// `quick_check` 不通过时的原文（SQLite 会给出损坏对象的名字）。
    std::string quick_check_detail;

    bool changed() const noexcept
    {
        return temp_files_removed > 0 || orphan_dirs_moved > 0 || payloads_missing > 0;
    }
};

/// 打开结果库之后、装配 store 之前调用一次。
///
/// `result_dir_utf8` 是**结果目录**（UTF-8，不是 ACP），不是 `payloads` 本身。
///
/// 为什么传上一级：`result_outputs.payload_rel` 存的是相对**结果目录**的路径
/// （`payloads/<result_id>/<idx>.dvpy`，见 schema 的列注释）。传 `payloads` 进来
/// 就会把前缀拼两次，症状是"所有载荷都判定为缺失"——而它看起来像数据真的丢了。
///
/// 结果目录下没有 `payloads/` 时视为"还没有任何载荷"：不报错，返回空报告。
RecoveryReport recover(Database &db, const std::string &result_dir_utf8, StoreError *err);

/// 标记"本次正常退出"。装配层在**正常关闭**时调一次（`StoreBootstrap` 的析构）。
///
/// 不放在 `Database` 的析构里：`Database` 也被系统库（`config/dva.db`）用，
/// 而"上次是否干净退出"这件事只有结果库要回答；两个库各写各的会把语义搅在一起。
///
/// 失败不报错：进程已经在退出路径上，报出来也没人处理。下次启动会看到
/// `clean_shutdown='0'` 并跑一次 `quick_check`——**误报"上次崩了"的代价是一次自检，
/// 不是数据损坏**，所以这里宁可静默。
StoreError mark_clean_shutdown(Database &db);

} // namespace store
} // namespace dva
