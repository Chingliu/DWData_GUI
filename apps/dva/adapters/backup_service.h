// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果库的备份与恢复（P7-A5 / T-STORE-025，设计 §7.3、DEV-044）
//
// ## 备份单元是"三件套"，不是"一个 .db"
//
//     dva-results.db  +  payloads/  +  manifest.json
//
// 少任何一件都不叫备份：只备库会得到"有行没载荷"的库（图打不开），只备载荷会
// 得到一堆没人索引的二进制。`manifest.json` 是**清单**——它记录每个载荷的
// 相对路径 / 字节数 / CRC32，恢复时据此逐个核对。
//
// ## 为什么库必须走 `Database::backup_to`，不能 `fs::copy_file`
//
// 库是 WAL 模式，最新的事务可能还在 `-wal` 里。直接拷 `.db` 会得到一个
// "少了最后几次提交"的库——**而它看起来完全正常**（`Database.h:119` 的原话）。
// `backup_to` 走 SQLite 自己的备份 API，拿到的是一致快照。
//
// ## 顺序：**manifest 最后写**
//
// 备份中途断电/被 kill 时，只要 manifest 不在，这份备份就是"未完成"，
// `verify()` 会拒绝它。反过来（先写 manifest 再拷数据）会留下一个"清单说齐全、
// 实际缺文件"的备份，而那种备份**看起来是好的**。
//
// ## 恢复不做"覆盖"
//
// 目标目录必须不存在或为空。覆盖一个正在用的结果目录 = 把用户现有结果换掉，
// 而"恢复"的本意是找回数据，不是丢数据。要换目录请走 `T-STORE-034` 的切换协议。
//
// ## 缺载荷不阻止恢复
//
// 清单里有、备份里没有的载荷：跳过并计数（`payloads_missing`）。恢复出来的库
// 仍然可读，`store::recover()` 下次启动会把对应行标成 `payload_state=2`
// ——"这条结果还在、图没了"，与"这条结果没了"是两件事。

#pragma once

#include "dva/store/Database.h"

#include <cstdint>
#include <string>

namespace dva {
namespace app {

/// 清单格式标识。**改格式必须改这个串**：旧备份要能被新程序认出来并拒绝，
/// 而不是按新格式去解析旧文件（那会得到"字段缺失但看起来正常"的清单）。
inline constexpr const char *kBackupFormat = "dva-backup-1";
inline constexpr const char *kBackupManifestName = "manifest.json";
inline constexpr const char *kBackupDbName = "dva-results.db";

/// 备份的中断点（真 `_Exit(9)`，不是 `return false`）。
///
/// 为什么要它：判据"备份中途 kill → manifest 不存在"必须真的在进程里死一次。
/// `return false` 只能证明"错误分支会返回"，证明不了"顺序是 manifest 最后写"。
enum class BackupCrash {
    kNone = 0,
    kAfterDb,       ///< 库快照已写、载荷还没拷
    kAfterPayloads, ///< 载荷已拷完、manifest 还没写（**最关键的那一格**）
};

/// 备份结果。`ok == false` 时 `code` 是 `store::code::*` 之一。
struct BackupReport
{
    bool ok = false;
    std::string code;
    std::string detail;

    std::string dir;      ///< 备份目录（UTF-8）
    std::string db_file;  ///< 备份里的库文件名（相对备份目录）
    bool manifest_written = false;

    std::uint64_t db_bytes = 0;
    std::uint64_t payload_count = 0;
    std::uint64_t payload_bytes = 0;
    std::int64_t created_unix_ms = 0;
    /// 轮转时删掉的旧备份份数（`backup()` 恒为 0）。
    int pruned = 0;
};

/// 校验 / 恢复结果。
struct RestoreReport
{
    bool ok = false;
    std::string code;
    std::string detail;

    std::uint64_t payloads_ok = 0;      ///< 清单里有、备份里也有且校验通过
    std::uint64_t payloads_missing = 0; ///< 清单里有、备份里没有（恢复时跳过）
    std::uint64_t payloads_bad = 0;     ///< 有文件但字节数或 CRC32 不符
    std::uint64_t payload_bytes = 0;
    std::int64_t created_unix_ms = 0;
};

class BackupService
{
public:
    /// 备份 `<result_dir>` → `<dest_dir>`。
    ///
    /// `dest_dir` 必须不存在或为空（拒绝往一份已有备份里叠加）。
    /// 顺序：库快照 → 载荷 → **manifest 最后**。
    static BackupReport backup(store::Database &db, const std::string &result_dir_utf8,
                               const std::string &dest_dir_utf8,
                               BackupCrash crash = BackupCrash::kNone);

    /// 只校验，不落地。`verify()` 是 `restore()` 的第一步，也可以单独跑
    /// （"这份备份还能用吗"）。
    static RestoreReport verify(const std::string &backup_dir_utf8);
    /// 恢复 `<backup_dir>` → `<dest_dir>`（目录必须不存在或为空）。
    /// 先 `verify()`，再拷库与载荷。**不拷 manifest**：恢复出来的是活的结果目录，
    /// 不是一份新备份。
    static RestoreReport restore(const std::string &backup_dir_utf8,
                                 const std::string &dest_dir_utf8);

    /// 轮转备份：备到 `<root>/<UTC 时间戳>/`，并只保留最近 `keep` 份（T-STORE-043）。
    ///
    /// ## 为什么不是"备份到同一个目录、覆盖旧的"
    ///
    /// 备份的价值在于"上一份还能用"。覆盖式备份最坏的时机恰好是最常见的时机：
    /// 库被写坏之后用户又点了一次备份——那一次会把**唯一的好备份**冲掉。
    ///
    /// ## 只删"看起来是我们的"目录
    ///
    /// 清理只碰 `<root>` 下**带 `manifest.json` 且目录名像时间戳**的子目录。
    /// 用户往 `<root>` 里放别的东西（说明文件、手工拷的一份），不许被当成旧备份删掉。
    ///
    /// `keep == 0` 按 1 处理：一份都不留等于没备份，那是 bug 不是配置。
    static BackupReport backup_rotating(store::Database &db, const std::string &result_dir_utf8,
                                        const std::string &root_dir_utf8, std::size_t keep,
                                        BackupCrash crash = BackupCrash::kNone);
};

} // namespace app
} // namespace dva
