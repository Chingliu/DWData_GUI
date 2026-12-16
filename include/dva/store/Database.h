// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果库/账号库的 SQLite 门面（P7-A1 / T-STORE-016）
//
// ## 为什么 store 层的公开头里不能出现 sqlite3.h
//
// T-STORE-014 的原话是"store 层不向 domain 暴露 SQLite 类型"。本文进一步：
// **连 store 自己的公开头也不出现 `sqlite3`**。理由是升级成本——`sqlite3.h`
// 有 640 KB、约 1 万个符号；一旦某个头 include 了它，任何改动它的 TU 都要重编，
// 而且"我们到底用了 SQLite 的哪些能力"这个问题就再也答不清了。
//
// 所以这里只有：不透明的 `Impl`、UTF-8 路径、稳定错误码。`sqlite3*` 只活在 .cpp 里。
//
// ## 错误码是字符串常量，不是枚举
//
// 与 `docs/design/P7-DETAILED-DESIGN.md` §8.1 一致：同一个码要在日志、UI、测试三处
// 是同一个字符串。枚举会在三个地方各转一次，转错一次就出现"日志说 io、界面说磁盘满"。
//
// ## 路径一律 UTF-8
//
// 传进来的 `std::string` 必须是 UTF-8（不是 ACP、不是 GBK）。SQLite 的
// `sqlite3_open_v2` 期望 UTF-8，而 Windows 上 `std::string` 从 `argv` 拿到的是 ACP——
// 所以**调用方**必须先用 `application::path_from_utf8` 那一套把它变成 UTF-8 文本
// （DEV-025）。本层不猜编码：猜错的表现是"中文目录打开成功但文件在别处"。

#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace dva {
namespace store {

/// 稳定错误码（P7 §8.1）。**新增码要同步 §8.1 的表**，否则 UI 拿不到文案。
namespace code {
inline constexpr const char *kOk = "ok";
inline constexpr const char *kOpenFailed = "open_failed";
inline constexpr const char *kBusy = "busy";
inline constexpr const char *kCorrupt = "corrupt";
inline constexpr const char *kReadonly = "readonly";
inline constexpr const char *kFull = "full";
inline constexpr const char *kConstraint = "constraint";
inline constexpr const char *kIo = "io";
inline constexpr const char *kMisuse = "misuse"; // SQL 写错/参数没绑：**我们的 bug**，不是环境问题
inline constexpr const char *kNotFound = "not_found"; // 序列名不存在（迁移没跑）
inline constexpr const char *kVersionAhead = "version_ahead"; // 库比程序新（§7.5）
inline constexpr const char *kMigrateFailed = "migrate_failed"; // 迁移失败已回滚
inline constexpr const char *kPayloadBad = "payload_crc_mismatch"; // 载荷坏了（读的时候发现）
// 备份/恢复（P7-A5）。三个码都是"用户要看到具体怎么办"的场合，不能混进 kIo：
//   * `backup_incomplete`：备份目录里没有 manifest（多半是上次备份中途被杀）→
//     "这份备份不完整，请重新备份"，而不是"文件读不了"；
//   * `backup_format`：manifest 的格式串不认识（旧版本/别的程序）→ 拒绝解析，
//     不能按新格式硬读（那会得到"字段缺失但看起来正常"的清单）；
//   * `dest_not_empty`：目标目录非空 → "恢复不覆盖"，让用户换一个目录。
inline constexpr const char *kBackupIncomplete = "backup_incomplete";
inline constexpr const char *kBackupFormat = "backup_format";
inline constexpr const char *kDestNotEmpty = "dest_not_empty";
} // namespace code

/// 一次操作的失败原因。`ok()` 为真时 `code == code::kOk`。
struct StoreError
{
    std::string code = code::kOk;
    /// 面向排障的细节（含 SQLite 的英文原话）。**不要**直接显示给用户：
    /// 用户看到的是 `apps` 按 `code` 查出来的中文。
    std::string detail;

    bool ok() const noexcept { return code == code::kOk; }
    void clear() noexcept
    {
        code = code::kOk;
        detail.clear();
    }
};

enum class OpenMode {
    kReadWrite, ///< 不存在则创建
    kReadOnly, ///< 只读打开；写操作返回 `kReadonly`
};

/// 连接属性。默认值就是 P7 §3.3 的基线，改它要写理由。
struct OpenOptions
{
    bool wal = true; ///< 尝试 WAL；网络盘上会失败，此时 `journal_mode()` 报真实值
    int busy_timeout_ms = 5000; ///< §5.1：多实例排队，不是立刻失败
    bool foreign_keys = true; ///< 复合外键（results → channels）靠它生效
};

class Statement;

/// 一个 SQLite 连接。
///
/// **线程模型**：一个 `Database` 只在一个线程上用（P7 §5.7 用 `SQLITE_OPEN_FULLMUTEX`
/// 兜底，但那不是设计意图）。要并发就多开连接，靠 WAL + `busy_timeout` 排队。
class Database
{
public:
    /// 打开失败返回 `nullptr` 并填 `err`。**不抛异常**：调用方在启动路径上，
    /// 抛出去会变成"启动即崩"，而这里需要的是"弹一句话然后降级"。
    static std::unique_ptr<Database> open(const std::string &utf8_path, OpenMode mode,
                                          const OpenOptions &options, StoreError *err);

    ~Database();
    Database(Database &&) noexcept;
    Database &operator=(Database &&) noexcept;
    Database(const Database &) = delete;
    Database &operator=(const Database &) = delete;

    /// 执行一条或多条不返回行的 SQL。
    StoreError exec(const std::string &sql);

    /// 预编译。失败返回 `nullptr` 并填 `err`。
    std::unique_ptr<Statement> prepare(const std::string &sql, StoreError *err);

    /// 上一条 `INSERT`/`UPDATE`/`DELETE` 影响的**行数**。
    ///
    /// 幂等判据依赖它：`INSERT ... ON CONFLICT DO NOTHING` 命中冲突时影响 0 行，
    /// 而 SQLite 对"成功"和"什么都没做"都返回 `SQLITE_OK`——不看行数就分不出来。
    int last_changes() const;

    /// 最近一次成功 INSERT 产生的 rowid（`sqlite3_last_insert_rowid`）。
    ///
    /// 只在"同线程、紧跟着 INSERT、表有 INTEGER PRIMARY KEY"的窗口里读。
    /// FULLMUTEX 连接不保护这个值的归属——别的线程插入会把它换掉，
    /// 所以调用方必须自己保证"INSERT 与读取之间没有别人插行"。
    std::int64_t last_insert_rowid() const;

    /// 打开时用的 UTF-8 路径（备份命名要用它）。
    const std::string &path() const;

    /// 在线备份到另一个文件（`sqlite3_backup_*`，P7 §7.3）。
    ///
    /// **为什么不是 `fs::copy_file`**：WAL 模式下最新事务可能还在 `-wal` 里，
    /// 只拷 `.db` 会得到一个"少了最后几次提交"的库——而它看起来完全正常。
    /// 备份 API 走的是 SQLite 自己的页缓存，拿到的是**一致快照**。
    ///
    /// 目标文件必须不存在（备份 API 的行为：存在则覆盖内容，但目录必须可写）。
    /// 迁移前的自动备份依赖它：**备份失败就不迁移**（§7.1 规则 3）。
    StoreError backup_to(const std::string &utf8_path);

    /// 实际生效的 `journal_mode`（`"wal"` / `"delete"` / …）。网络盘上不是 `wal`。
    ///
    /// 为什么要暴露它：P7 R-2 要求"启动探测 journal_mode 读回值，非 wal 且是网络盘
    /// → 拒绝落库并明确文案"。没有这个读数，那条要求无处落地。
    std::string journal_mode() const;

    /// SQLite 的运行期版本（`sqlite3_libversion()`）。证据里要记它，
    /// 否则"3.45 上验过"这句话无法证伪。
    static std::string library_version();

private:
    Database();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// 一条预编译语句。移动语义，不可拷贝。
class Statement
{
public:
    ~Statement();
    Statement(Statement &&) noexcept;
    Statement &operator=(Statement &&) noexcept;
    Statement(const Statement &) = delete;
    Statement &operator=(const Statement &) = delete;

    /// 参数下标从 **1** 开始（SQLite 的约定，不改成 0——改了下一个人一定会错一次）。
    StoreError bind_int64(int index, std::int64_t value);
    /// REAL 列必须用它。STRICT 表不接受把数字绑成 TEXT——SQLite 会直接报
    /// "cannot store TEXT value in REAL column"，而错误信息不会告诉你是哪一列。
    StoreError bind_double(int index, double value);
    StoreError bind_text(int index, const std::string &utf8);
    StoreError bind_null(int index);

    /// 有行返回 true；无行（含执行完毕）返回 false；出错时返回 false 并填 `err`。
    bool step(StoreError *err);

    std::int64_t column_int64(int index) const;
    double column_double(int index) const;
    std::string column_text(int index) const;
    bool column_is_null(int index) const;

    /// 复用：重置并清空绑定。
    StoreError reset();

private:
    friend class Database;
    Statement();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace store
} // namespace dva
