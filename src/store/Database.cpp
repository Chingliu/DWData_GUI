// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `Database` / `Statement` 的实现（P7-A1 / T-STORE-016）
//
// 本文件是全仓**唯一**允许 `#include <sqlite3.h>` 的地方之一（另一个是
// `IdSequence.cpp` 不需要它——它只用 `Database`/`Statement`）。
// 违反这一条的表现不是编译错误，而是 `arch_check` 的层归属告警与"到底用了
// SQLite 哪些能力"再也说不清。

#include "dva/store/Database.h"

#include <sqlite3.h>

#include <cstdio>
#include <utility>

namespace dva {
namespace store {
namespace {

/// SQLite 的返回码 → 稳定错误码。
///
/// 顺序有讲究：先看**扩展码**（`SQLITE_READONLY_DIRECTORY`、`SQLITE_FULL` 之类），
/// 再退到主码。只判主码会把"只读目录"和"文件权限"混成同一个 `readonly`，
/// 而两者的处置完全不同（前者换目录，后者改权限）。
const char *map_rc(int rc)
{
    switch (rc & 0xff) {
    case SQLITE_OK:
        return code::kOk;
    case SQLITE_BUSY:
    case SQLITE_LOCKED:
        return code::kBusy;
    case SQLITE_CORRUPT:
    case SQLITE_NOTADB:
        return code::kCorrupt;
    case SQLITE_READONLY:
        return code::kReadonly;
    case SQLITE_FULL:
        return code::kFull;
    case SQLITE_CONSTRAINT:
        return code::kConstraint;
    case SQLITE_IOERR:
    case SQLITE_CANTOPEN:
        return code::kIo;
    case SQLITE_MISUSE:
        return code::kMisuse;
    default:
        return code::kOpenFailed;
    }
}

void fill(StoreError *err, const char *code_value, std::string detail)
{
    if (err == nullptr) {
        return;
    }
    err->code = code_value;
    err->detail = std::move(detail);
}

/// 扩展码优先的映射（`sqlite3_extended_errcode` 的低 8 位是主码，高位是细分）。
const char *map_db_error(sqlite3 *db)
{
    const int primary = sqlite3_errcode(db);
    const char *mapped = map_rc(primary);
    // `SQLITE_CANTOPEN` 在"目录不可写"时也会出现，此时对用户是"只读"语义。
    // 不细分的话，只读目录会报 `io`，而 UI 的文案是"磁盘读写失败"——指错方向。
    if (primary == SQLITE_CANTOPEN || primary == SQLITE_READONLY) {
        const int extended = sqlite3_extended_errcode(db);
        if ((extended & 0xff) == SQLITE_READONLY) {
            return code::kReadonly;
        }
    }
    return mapped;
}

} // namespace

struct Database::Impl
{
    sqlite3 *db = nullptr;
    std::string path; // UTF-8，备份命名与错误信息要用
    std::string journal_mode = "delete";
};

struct Statement::Impl
{
    sqlite3 *db = nullptr;
    sqlite3_stmt *stmt = nullptr;
};

Database::Database() : impl_(std::make_unique<Impl>()) { }

Database::~Database()
{
    if (impl_ && impl_->db != nullptr) {
        // 关闭前的 checkpoint 由调用方决定（§7.4 的 clean_shutdown），这里只负责不泄漏。
        sqlite3_close_v2(impl_->db);
        impl_->db = nullptr;
    }
}

Database::Database(Database &&) noexcept = default;
Database &Database::operator=(Database &&) noexcept = default;

std::unique_ptr<Database> Database::open(const std::string &utf8_path, OpenMode mode,
                                         const OpenOptions &options, StoreError *err)
{
    if (err != nullptr) {
        err->clear();
    }

    int flags = mode == OpenMode::kReadOnly ? SQLITE_OPEN_READONLY
                                            : (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    // FULLMUTEX：P7 §5.7 的兜底。设计意图仍是"一个连接一个线程"，
    // 但绕过 mutex 的代码不该直接把进程炸掉。
    flags |= SQLITE_OPEN_FULLMUTEX;
    if (mode != OpenMode::kReadOnly) {
        flags |= SQLITE_OPEN_URI; // 允许将来用 file:...?mode=ro 的形式，且不改变默认行为
    }

    auto self = std::unique_ptr<Database>(new Database());
    sqlite3 *handle = nullptr;

    // **直接传 UTF-8**：sqlite3_open_v2 按 UTF-8 解释路径（Windows 上它自己转 UTF-16）。
    // 这里若改成 `fs::path::string()`（ACP），中文目录会打开到别处或失败——
    // 而且失败信息看起来像"权限不足"（DEV-025 / P7 M-2 的变异点）。
    const int rc = sqlite3_open_v2(utf8_path.c_str(), &handle, flags, nullptr);
    if (rc != SQLITE_OK) {
        const char *msg = handle != nullptr ? sqlite3_errmsg(handle) : "open failed";
        fill(err, map_rc(rc), std::string("open: ") + msg + " path=" + utf8_path);
        if (handle != nullptr) {
            sqlite3_close_v2(handle);
        }
        return nullptr;
    }
    self->impl_->db = handle;
    self->impl_->path = utf8_path;

    // 连接属性：每一条都对应 P7 §3.3 的一个决定。
    // 失败不一律致命——`journal_mode=wal` 在网络盘上会失败，那是"降级"不是"打不开"。
    if (options.wal) {
        sqlite3_exec(handle, "PRAGMA journal_mode=WAL", nullptr, nullptr, nullptr);
    }
    if (options.foreign_keys) {
        const int fk = sqlite3_exec(handle, "PRAGMA foreign_keys=ON", nullptr, nullptr, nullptr);
        if (fk != SQLITE_OK) {
            fill(err, map_db_error(handle),
                 std::string("pragma foreign_keys: ") + sqlite3_errmsg(handle));
            return nullptr;
        }
    }
    sqlite3_busy_timeout(handle, options.busy_timeout_ms);

    // `synchronous=NORMAL` 是 WAL 的常规搭配：掉电最多丢最后一个事务，
    // 而 `FULL` 会让每次 commit 都等磁盘。P7 §5.2 的"载荷先落盘"已经保证了
    // 载荷本身的安全，这里没必要用 FULL 换性能。
    sqlite3_exec(handle, "PRAGMA synchronous=NORMAL", nullptr, nullptr, nullptr);

    // 读回真实的 journal_mode：调用方据此判断"WAL 到底生效没有"。
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(handle, "PRAGMA journal_mode", -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char *text = sqlite3_column_text(stmt, 0);
            if (text != nullptr) {
                self->impl_->journal_mode = reinterpret_cast<const char *>(text);
            }
        }
        sqlite3_finalize(stmt);
    }

    return self;
}

StoreError Database::exec(const std::string &sql)
{
    StoreError err;
    char *message = nullptr;
    const int rc = sqlite3_exec(impl_->db, sql.c_str(), nullptr, nullptr, &message);
    if (rc != SQLITE_OK) {
        fill(&err, map_rc(rc), message != nullptr ? message : sqlite3_errmsg(impl_->db));
        if (message != nullptr) {
            sqlite3_free(message);
        }
    }
    return err;
}

std::unique_ptr<Statement> Database::prepare(const std::string &sql, StoreError *err)
{
    if (err != nullptr) {
        err->clear();
    }
    sqlite3_stmt *handle = nullptr;
    const int rc = sqlite3_prepare_v2(impl_->db, sql.c_str(), -1, &handle, nullptr);
    if (rc != SQLITE_OK) {
        fill(err, map_rc(rc), std::string("prepare: ") + sqlite3_errmsg(impl_->db));
        return nullptr;
    }
    auto stmt = std::unique_ptr<Statement>(new Statement());
    stmt->impl_->stmt = handle;
    stmt->impl_->db = impl_->db;
    return stmt;
}

int Database::last_changes() const
{
    return sqlite3_changes(impl_->db);
}

std::int64_t Database::last_insert_rowid() const
{
    return sqlite3_last_insert_rowid(impl_->db);
}

const std::string &Database::path() const
{
    return impl_->path;
}

StoreError Database::backup_to(const std::string &utf8_path)
{
    StoreError err;

    sqlite3 *dest = nullptr;
    const int rc = sqlite3_open_v2(utf8_path.c_str(), &dest,
                                   SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    if (rc != SQLITE_OK) {
        fill(&err, map_rc(rc),
             std::string("backup open: ")
                     + (dest != nullptr ? sqlite3_errmsg(dest) : "open failed"));
        if (dest != nullptr) {
            sqlite3_close_v2(dest);
        }
        return err;
    }

    sqlite3_backup *handle = sqlite3_backup_init(dest, "main", impl_->db, "main");
    if (handle == nullptr) {
        fill(&err, map_db_error(dest), std::string("backup init: ") + sqlite3_errmsg(dest));
        sqlite3_close_v2(dest);
        return err;
    }

    // `-1` = 一次拷完所有页。迁移前备份是"停下来做的事"，不需要分片让出。
    const int step = sqlite3_backup_step(handle, -1);
    const int finish = sqlite3_backup_finish(handle);
    const int result = (step == SQLITE_DONE) ? finish : step;
    if (result != SQLITE_OK) {
        // 失败时把半截目标文件删掉：留着一个"看起来是备份"的半截库，
        // 比没有备份更危险——恢复时才知道它是坏的。
        sqlite3_close_v2(dest);
        std::remove(utf8_path.c_str());
        fill(&err, map_rc(result), std::string("backup step: ") + sqlite3_errstr(result));
        return err;
    }

    sqlite3_close_v2(dest);
    return err;
}

std::string Database::journal_mode() const
{
    return impl_->journal_mode;
}

std::string Database::library_version()
{
    return sqlite3_libversion();
}

Statement::Statement() : impl_(std::make_unique<Impl>()) { }

Statement::~Statement()
{
    if (impl_ && impl_->stmt != nullptr) {
        sqlite3_finalize(impl_->stmt);
        impl_->stmt = nullptr;
    }
}

Statement::Statement(Statement &&) noexcept = default;
Statement &Statement::operator=(Statement &&) noexcept = default;

StoreError Statement::bind_int64(int index, std::int64_t value)
{
    StoreError err;
    const int rc = sqlite3_bind_int64(impl_->stmt, index, value);
    if (rc != SQLITE_OK) {
        fill(&err, map_rc(rc), sqlite3_errmsg(impl_->db));
    }
    return err;
}

StoreError Statement::bind_double(int index, double value)
{
    StoreError err;
    const int rc = sqlite3_bind_double(impl_->stmt, index, value);
    if (rc != SQLITE_OK) {
        fill(&err, map_rc(rc), sqlite3_errmsg(impl_->db));
    }
    return err;
}

StoreError Statement::bind_text(int index, const std::string &utf8)
{
    StoreError err;
    // SQLITE_TRANSIENT：让 SQLite 自己拷一份。用 SQLITE_STATIC 而调用方传临时串
    // 是典型的悬垂指针——症状是"参数偶尔变成乱码"，不可复现。
    const int rc = sqlite3_bind_text(impl_->stmt, index, utf8.c_str(),
                                     static_cast<int>(utf8.size()), SQLITE_TRANSIENT);
    if (rc != SQLITE_OK) {
        fill(&err, map_rc(rc), sqlite3_errmsg(impl_->db));
    }
    return err;
}

StoreError Statement::bind_null(int index)
{
    StoreError err;
    const int rc = sqlite3_bind_null(impl_->stmt, index);
    if (rc != SQLITE_OK) {
        fill(&err, map_rc(rc), sqlite3_errmsg(impl_->db));
    }
    return err;
}

bool Statement::step(StoreError *err)
{
    if (err != nullptr) {
        err->clear();
    }
    const int rc = sqlite3_step(impl_->stmt);
    if (rc == SQLITE_ROW) {
        return true;
    }
    if (rc == SQLITE_DONE) {
        return false;
    }
    fill(err, map_rc(rc), sqlite3_errmsg(impl_->db));
    return false;
}

std::int64_t Statement::column_int64(int index) const
{
    return sqlite3_column_int64(impl_->stmt, index);
}

double Statement::column_double(int index) const
{
    return sqlite3_column_double(impl_->stmt, index);
}

std::string Statement::column_text(int index) const
{
    const unsigned char *text = sqlite3_column_text(impl_->stmt, index);
    if (text == nullptr) {
        return std::string();
    }
    const int bytes = sqlite3_column_bytes(impl_->stmt, index);
    return std::string(reinterpret_cast<const char *>(text), static_cast<std::size_t>(bytes));
}

bool Statement::column_is_null(int index) const
{
    return sqlite3_column_type(impl_->stmt, index) == SQLITE_NULL;
}

StoreError Statement::reset()
{
    StoreError err;
    const int rc = sqlite3_reset(impl_->stmt);
    sqlite3_clear_bindings(impl_->stmt);
    if (rc != SQLITE_OK) {
        fill(&err, map_rc(rc), sqlite3_errmsg(impl_->db));
    }
    return err;
}

} // namespace store
} // namespace dva
