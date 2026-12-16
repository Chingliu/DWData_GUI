// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 启动恢复的实现（P7-A1 / T-STORE-032）
//
// 规则见 `include/dva/store/Recovery.h`；这里只写实现上的两个取舍。
//
// ## 为什么用 `fs::u8path`
//
// 载荷目录的父路径来自用户设置（可能是中文）。Windows 上 `fs::path` 从窄串构造时
// 按 ACP 解释——用错的表现不是报错，而是"扫描了一个不存在的目录，报告 0 个孤儿"，
// 而真正的孤儿还在原地堆着。DEV-025 是同一个坑。
//
// ## 为什么孤儿判定用"目录名能否解析成整数"
//
// `payloads/` 下除了 `<result_id>/` 还会有 `_orphan/`。不先判断就遍历，
// 会把 `_orphan` 自己当成"库里没有的 result_id"再移进去一次（无限套娃）。

#include "dva/store/Recovery.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace dva {
namespace store {
namespace {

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

/// 目录名是否是一个正整数（`<result_id>`）。`_orphan` 之类返回 false。
bool parse_id(const std::string &name, std::int64_t *out)
{
    if (name.empty()) {
        return false;
    }
    for (char c : name) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    try {
        *out = std::stoll(name);
    } catch (...) {
        return false;
    }
    return *out > 0;
}

} // namespace

RecoveryReport recover(Database &db, const std::string &result_dir_utf8, StoreError *err)
{
    if (err != nullptr) {
        err->clear();
    }

    RecoveryReport report;
    const fs::path result_dir = fs::u8path(result_dir_utf8);

    // ---- ⓪ 上次是否正常退出（P7-A5 / T-STORE-042）-------------------------
    //
    // 放在**载荷检查之前**：`payloads/` 不存在时后面会提前返回，而"上次崩没崩"
    // 与"有没有载荷"无关（新建库也一样要回答）。
    //
    // 读不到 `schema_meta`（空库 / 版本 0）→ 没有"上次"，按干净处理。
    // **不许把"读不到"当成"脏"**：那会把"库还没建好"变成"上次崩了"，然后每次
    // 首次启动都白跑一次 quick_check。
    {
        StoreError read_err;
        auto stmt =
                db.prepare("SELECT value FROM schema_meta WHERE key = 'clean_shutdown'", &read_err);
        if (stmt) {
            StoreError step_err;
            if (stmt->step(&step_err)) {
                report.unclean_shutdown = stmt->column_text(0) == "0";
            }
        }
    }
    if (report.unclean_shutdown) {
        report.quick_check_ran = true;
        StoreError qc_err;
        auto stmt = db.prepare("PRAGMA quick_check", &qc_err);
        if (!stmt) {
            report.quick_check_ok = false;
            report.quick_check_detail = qc_err.detail;
        } else {
            StoreError step_err;
            const bool row = stmt->step(&step_err);
            const std::string text = row ? stmt->column_text(0) : std::string();
            report.quick_check_ok = row && text == "ok";
            if (!report.quick_check_ok) {
                report.quick_check_detail = text.empty() ? "quick_check 没有返回结果" : text;
            }
        }
    }
    // 标记"使用中"。进程被 kill 时这一行会留在 '0'，下次就知道上次没干净退出。
    // 写失败不报错：库可能是只读打开（诊断场景），那时"标不了"不影响恢复本身。
    {
        StoreError w_err;
        db.exec("INSERT INTO schema_meta(key, value) VALUES('clean_shutdown','0')"
                " ON CONFLICT(key) DO UPDATE SET value = excluded.value");
    }

    const fs::path root = result_dir / fs::u8path("payloads");
    std::error_code ec;
    if (!fs::is_directory(root, ec)) {
        // 还没有任何载荷：不是错误，也不是"恢复失败"。
        return report;
    }

    // ---- ① 清 `.tmp` ----------------------------------------------------
    // 临时文件永远不该跨进程存活：它的存在只说明"上次写到一半"。
    {
        std::vector<fs::path> temps;
        for (fs::recursive_directory_iterator it(root, ec), end; it != end; it.increment(ec)) {
            if (ec) {
                break;
            }
            if (!it->is_regular_file(ec)) {
                continue;
            }
            const std::string name = it->path().filename().u8string();
            if (name.size() > 4 && name.compare(name.size() - 4, 4, ".tmp") == 0) {
                temps.push_back(it->path());
            }
        }
        for (const fs::path &p : temps) {
            std::error_code rm_ec;
            if (fs::remove(p, rm_ec) && !rm_ec) {
                ++report.temp_files_removed;
            }
        }
    }

    // ---- ② 孤儿目录 ------------------------------------------------------
    //
    // 判据：目录名是正整数，且 `results` 里没有这个 id。
    // 移而不是删（纪律 1），目标目录带时间戳，便于用户判断"这批是什么时候的"。
    {
        std::vector<fs::path> orphans;
        for (fs::directory_iterator it(root, ec), end; it != end; it.increment(ec)) {
            if (ec) {
                break;
            }
            if (!it->is_directory(ec)) {
                continue;
            }
            const std::string name = it->path().filename().u8string();
            std::int64_t id = 0;
            if (!parse_id(name, &id)) {
                continue; // `_orphan` 等
            }

            auto stmt = db.prepare("SELECT 1 FROM results WHERE result_id = ?", err);
            if (!stmt) {
                return report;
            }
            stmt->bind_int64(1, id);
            StoreError step_err;
            const bool exists = stmt->step(&step_err);
            if (!step_err.ok()) {
                if (err != nullptr) {
                    *err = step_err;
                }
                return report;
            }
            if (!exists) {
                orphans.push_back(it->path());
            }
        }

        if (!orphans.empty()) {
            const auto now = std::chrono::system_clock::now().time_since_epoch();
            const auto secs = std::chrono::duration_cast<std::chrono::seconds>(now).count();
            const fs::path orphan_root = root / fs::u8path("_orphan")
                    / fs::u8path(utc_stamp(static_cast<std::int64_t>(secs)));
            std::error_code mk_ec;
            fs::create_directories(orphan_root, mk_ec);

            for (const fs::path &dir : orphans) {
                std::error_code mv_ec;
                fs::rename(dir, orphan_root / dir.filename(), mv_ec);
                if (!mv_ec) {
                    ++report.orphan_dirs_moved;
                }
            }
            if (report.orphan_dirs_moved > 0) {
                report.orphan_root = orphan_root.u8string();
            }
        }
    }

    // ---- ③ 缺载荷的行 ----------------------------------------------------
    //
    // 按 result 聚合：一个结果有多个输出，任何一个文件缺失就把整条标成 2
    // （"这张图缺一块"和"这张图画不出来"对用户是同一件事）。
    {
        auto results = db.prepare("SELECT result_id FROM results ORDER BY result_id", err);
        if (!results) {
            return report;
        }

        std::vector<std::int64_t> ids;
        for (;;) {
            StoreError step_err;
            const bool row = results->step(&step_err);
            if (!step_err.ok()) {
                if (err != nullptr) {
                    *err = step_err;
                }
                return report;
            }
            if (!row) {
                break;
            }
            ids.push_back(results->column_int64(0));
        }

        for (std::int64_t id : ids) {
            auto outs =
                    db.prepare("SELECT payload_rel FROM result_outputs WHERE result_id = ?", err);
            if (!outs) {
                return report;
            }
            outs->bind_int64(1, id);

            bool any_payload = false; // 至少一路**声明了**载荷文件
            bool missing = false;
            for (;;) {
                StoreError step_err;
                const bool row = outs->step(&step_err);
                if (!step_err.ok()) {
                    if (err != nullptr) {
                        *err = step_err;
                    }
                    return report;
                }
                if (!row) {
                    break;
                }
                const std::string rel = outs->column_text(0);
                if (rel.empty()) {
                    // **合法**，不是缺失：0 元素的输出（文本/诊断类）本来就不写载荷
                    // 文件——`ResultRepository.cpp:182` 的约定就是 `payload_rel` 留空。
                    //
                    // 这里曾经写成 `missing = true`（注释还写着"正常形态"，代码却当成缺失），
                    // 于是**任何带文本输出的结果每次启动都被标成 `payload_state=2`**：
                    // 结果页显示"载荷缺失、无法绘图"，而载荷一个不少。
                    // 它一直没被发现，因为 `recover()` 在产品里从来没被调用过（A2.5 的接线缺口）；
                    // 接上之后第一次跑真 `spectrum.bode`（第 4 路是诊断文本）就照出来了。
                    continue;
                }
                any_payload = true;
                std::error_code ex_ec;
                if (!fs::exists(result_dir / fs::u8path(rel), ex_ec)) {
                    missing = true;
                }
            }

            // 没有输出行 → `payload_state=1`（"无载荷"，合法）；有输出但缺文件 → 2。
            // 判据是"**声明了**的载荷文件不见了"，不是"这条结果没有载荷"。
            const int state = missing ? 2 : (any_payload ? 0 : 1);
            if (state == 2) {
                ++report.payloads_missing;
            } else if (state == 0) {
                ++report.payloads_present;
            }

            auto upd = db.prepare("UPDATE results SET payload_state = ? WHERE result_id = ?", err);
            if (!upd) {
                return report;
            }
            upd->bind_int64(1, state);
            upd->bind_int64(2, id);
            StoreError upd_err;
            upd->step(&upd_err);
            if (!upd_err.ok()) {
                if (err != nullptr) {
                    *err = upd_err;
                }
                return report;
            }
        }
    }

    return report;
}

StoreError mark_clean_shutdown(Database &db)
{
    return db.exec("INSERT INTO schema_meta(key, value) VALUES('clean_shutdown','1')"
                   " ON CONFLICT(key) DO UPDATE SET value = excluded.value");
}

} // namespace store
} // namespace dva
