// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 迁移器实现（P7-A1 / T-STORE-017）
//
// 规则见 `include/dva/store/Migration.h` 的头注释；这里只写实现上的取舍。
//
// ## 为什么版本读取要单独处理"表不存在"
//
// `schema_meta` 是 v1 迁移自己建的表。空库上读版本时它还不存在——
// 此时正确答案是 0（"什么都没有"），不是"报错"。把这种情况当错误，
// 第一次启动就永远迁移不了。

#include "dva/store/Migration.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>

namespace dva {
namespace store {
namespace {

/// 把 Unix 秒拆成 `yyyyMMddTHHmmss`（UTC）。
///
/// 不用 `std::gmtime`：它在 MSVC 上是 C4996 弃用项，在 CI 的 `/WX` 下会把
/// 一次无害的格式化变成构建失败。这段纯算术没有平台分支，也便于测试。
std::string utc_stamp(std::int64_t unix_s)
{
    std::int64_t days = unix_s / 86400;
    std::int64_t rem = unix_s % 86400;
    if (rem < 0) {
        rem += 86400;
        --days;
    }
    const int hour = static_cast<int>(rem / 3600);
    const int minute = static_cast<int>((rem % 3600) / 60);
    const int second = static_cast<int>(rem % 60);

    // days-from-civil 的逆运算（Howard Hinnant 的算法），纪元 1970-01-01。
    days += 719468;
    const std::int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    const auto doe = static_cast<std::int64_t>(days - era * 146097);
    const std::int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const std::int64_t y = yoe + era * 400;
    const std::int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const std::int64_t mp = (5 * doy + 2) / 153;
    const std::int64_t d = doy - (153 * mp + 2) / 5 + 1;
    const std::int64_t m = mp < 10 ? mp + 3 : mp - 9;
    const std::int64_t year = (m <= 2) ? y + 1 : y;

    char buf[32] = { 0 };
    std::snprintf(buf, sizeof(buf), "%04lld%02lld%02lldT%02d%02d%02d", static_cast<long long>(year),
                  static_cast<long long>(m), static_cast<long long>(d), hour, minute, second);
    return std::string(buf);
}

bool table_exists(Database &db, const char *name, StoreError *err)
{
    auto stmt = db.prepare("SELECT 1 FROM sqlite_master WHERE type='table' AND name = ?", err);
    if (!stmt) {
        return false;
    }
    if (StoreError bind = stmt->bind_text(1, name); !bind.ok()) {
        if (err != nullptr) {
            *err = bind;
        }
        return false;
    }
    StoreError step_err;
    const bool found = stmt->step(&step_err);
    if (!step_err.ok() && err != nullptr) {
        *err = step_err;
    }
    return found;
}

} // namespace

int schema_version(Database &db, StoreError *err)
{
    if (err != nullptr) {
        err->clear();
    }
    if (!table_exists(db, "schema_meta", err)) {
        return 0; // 空库：没有任何版本信息，按 0 处理（不是错误）
    }

    auto stmt = db.prepare("SELECT value FROM schema_meta WHERE key = 'schema.version'", err);
    if (!stmt) {
        return 0;
    }
    StoreError step_err;
    if (!stmt->step(&step_err)) {
        if (!step_err.ok() && err != nullptr) {
            *err = step_err;
        }
        return 0;
    }
    const std::string text = stmt->column_text(0);
    try {
        return std::stoi(text);
    } catch (...) {
        if (err != nullptr) {
            err->code = code::kCorrupt;
            err->detail = "schema.version is not an integer: '" + text + "'";
        }
        return 0;
    }
}

MigrationReport migrate(Database &db, const std::vector<Migration> &migrations, StoreError *err)
{
    if (err != nullptr) {
        err->clear();
    }

    MigrationReport report;
    report.from_version = schema_version(db, err);
    report.to_version = report.from_version;
    if (err != nullptr && !err->ok()) {
        return report;
    }

    // 步骤必须严格递增且唯一：重复的版本号意味着"同一版有两份 DDL"，
    // 那比没有迁移更危险（先跑的那份决定结果，另一份永远不生效却看起来存在）。
    for (std::size_t i = 1; i < migrations.size(); ++i) {
        if (migrations[i].version <= migrations[i - 1].version) {
            if (err != nullptr) {
                err->code = code::kMisuse;
                err->detail = "migration versions must be strictly increasing ("
                        + std::to_string(migrations[i - 1].version) + " then "
                        + std::to_string(migrations[i].version) + ")";
            }
            return report;
        }
    }

    const int code_version = migrations.empty() ? 0 : migrations.back().version;

    // 规则 4：库比程序新 → 拒绝。继续跑会让新版列被旧代码写入，损坏是不可逆的。
    if (report.from_version > code_version) {
        if (err != nullptr) {
            err->code = code::kVersionAhead;
            err->detail = "database schema v" + std::to_string(report.from_version)
                    + " is newer than this build (v" + std::to_string(code_version) + ")";
        }
        return report;
    }

    if (report.from_version == code_version) {
        return report; // 已是最新：不备份、不写库
    }

    // 规则 3：迁移前必须备份，备份失败就不迁移。
    // 新建库（版本 0）没有东西可备份，跳过——这不是"偷懒"，是"备份一个空文件没意义"。
    if (report.from_version > 0) {
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        const auto secs = std::chrono::duration_cast<std::chrono::seconds>(now).count();
        report.backup_path = db.path() + ".bak-v" + std::to_string(report.from_version) + "-"
                + utc_stamp(static_cast<std::int64_t>(secs));

        const StoreError backup_err = db.backup_to(report.backup_path);
        if (!backup_err.ok()) {
            if (err != nullptr) {
                *err = backup_err;
            }
            report.backup_path.clear();
            return report;
        }
    }

    for (const Migration &step : migrations) {
        if (step.version <= report.from_version) {
            continue;
        }

        // 规则 2：每步一个事务。失败 → 回滚该步，库停在旧版本（可再次尝试）。
        StoreError tx = db.exec("BEGIN IMMEDIATE");
        if (!tx.ok()) {
            if (err != nullptr) {
                *err = tx;
            }
            return report;
        }

        tx = db.exec(step.sql);
        if (tx.ok()) {
            // 版本写入与 DDL 同事务：分开写会出现"表建好了但版本还是旧的"，
            // 下次启动会把同一份 DDL 再跑一遍（`CREATE TABLE` 直接报错，卡死）。
            //
            // **用 upsert，不能用 `from_version == 0 ? INSERT : UPDATE`**：
            // 那个判断的是"这次调用开始时"的版本，而不是"这一步时"的版本。
            // 新建库一次跑完 v1→v2 时，第二步仍看见 `from_version == 0`，
            // 于是再 INSERT 一次 `schema.version` → UNIQUE 冲突，整个迁移在
            // 第二步失败并回滚（v2 落地时实测）。upsert 两种情形都对。
            const std::string sql = "INSERT INTO schema_meta(key, value) VALUES('schema.version', '"
                    + std::to_string(step.version)
                    + "') ON CONFLICT(key) DO UPDATE SET value = excluded.value";
            tx = db.exec(sql);
        }

        if (!tx.ok()) {
            db.exec("ROLLBACK"); // 回滚本身失败无处可报：错误已经由 tx 带出
            if (err != nullptr) {
                *err = tx;
                err->detail = "migration " + std::to_string(step.version) + ":" + step.name
                        + " failed: " + tx.detail;
            }
            return report;
        }

        const StoreError commit = db.exec("COMMIT");
        if (!commit.ok()) {
            db.exec("ROLLBACK");
            if (err != nullptr) {
                *err = commit;
            }
            return report;
        }

        report.to_version = step.version;
        report.applied.push_back(std::to_string(step.version) + ":" + step.name);
    }

    return report;
}

} // namespace store
} // namespace dva
