// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 统计卡的持久域实现：按**自然日**聚合 `source_occurrences`。
//
// ## 为什么"重启后仍然是 N"必须落到 SQL 里
//
// 事故：重启程序后四张卡全是 0，而今天明明已经处理过文件。原因有两层：
//   * 计数在 `PipelineHost` 的成员变量里（`parsed_` / `archived_`），进程重启归零；
//   * `seen` 是内存态、`FileQueryAdapter` 也是内存表——没有任何东西能回答
//     "上一次会话干了什么"。
//
// 而 `source_occurrences` 表**一直在写**每次发现的墙钟时间与结果
// （`record_occurrence` → `mark_occurrence("parsed"|"parse_failed")`），
// 只是从来没有人按时间窗聚合它。这里补上聚合，"今日"就有了跨重启的定义。
//
// ## 两个口径（本提交的核心）
//
//   * `discovered` 数**不同身份的文件**（`COUNT(DISTINCT identity_key)`）——
//     同一文件重放/重试多次只算一个；
//   * `parsed` / `attention` 也数**不同身份的文件**（2026-11-09 改）。
//
// ## 为什么 `parsed` 不再数事件行（2026-11-09 现场）
//
// 原口径是"一次发现一行"，于是同一文件被重新解析 N 次就是 N。现场一天库里
// 18 条 `state='parsed'` 行只对应 8 个文件，界面显示"今日发现 7 / 解析完成 15"
// ——一个不可能自洽的组合（解析完成 > 发现）。用户的第一反应是"这数字不可信"，
// 而他是对的：这张卡问的是"今天解析完成了几个文件"，不是"发生了多少次解析"。
//
// 事件行的信息没有丢：它还在 `source_occurrences` 里，`origin` 也区分了
// 监控发现（0）与离线导入（1）。要诊断"重试了几次"请查表，不要拿卡片当计数器。
//
// 两张卡必须能互相对照：`parsed <= discovered`、`parsed + attention <= discovered`
// 是结构性的。为此"需要关注"也是**一条** DISTINCT（`state IN ('parse_failed',
// 'rejected')`），不是两种状态各数一遍——同一文件先失败、重试又被拒，按两条
// 相加会变成 2 个文件，实测就是这么多了 1。
//
// ## 时区与"现在"
//
// "今日"的边界由调用方（`PipelineHost::daily_stats()`）用注入的时钟算好传进来，
// 本类**不调 `time()`**：否则单元测试无法固定"现在"，而"今日"这类统计最容易
// 在跨零点/夏令时那天漏数或多数一天。

#include "adapters/sqlite_daily_stats.h"

#include "dva/store/Database.h"

#include <cstdint>
#include <string>

namespace dva {
namespace app {
namespace {

/// 一个 COUNT(*) 查询。`where` 是**编译期常量**片段（不是用户输入），
/// 参数只有时间下界——SQLite 参数占位符不能用于标识符，而这里的片段全部来自
/// 本文件，没有拼接外部数据的入口。
std::uint64_t count_or_zero(store::Database &db, const char *sql, std::int64_t since_unix_ns)
{
    store::StoreError err;
    auto stmt = db.prepare(sql, &err);
    if (!stmt) {
        return 0;
    }
    if (!stmt->bind_int64(1, since_unix_ns).ok()) {
        return 0;
    }
    store::StoreError step_err;
    if (!stmt->step(&step_err) || !step_err.ok()) {
        return 0;
    }
    const std::int64_t n = stmt->column_int64(0);
    return n < 0 ? 0 : static_cast<std::uint64_t>(n);
}

} // namespace

DailyStats SqliteDailyStats::today(std::int64_t since_unix_ns) const
{
    DailyStats out;
    out.scope = DailyStats::Scope::kToday;

    // 边界由调用方给（本地时区零点，见 `local_midnight_unix_ns`）。
    // 本类不调 `time()`：否则测试无法固定"现在"。
    const std::int64_t since = since_unix_ns;

    out.discovered = count_or_zero(
            db_,
            "SELECT COUNT(DISTINCT identity_key) FROM source_occurrences"
            " WHERE discovered_unix_ns >= ?",
            since);
    out.parsed = count_or_zero(
            db_,
            "SELECT COUNT(DISTINCT identity_key) FROM source_occurrences"
            " WHERE discovered_unix_ns >= ? AND state = 'parsed'",
            since);
    // "需要关注" = 解析失败 + 被拒。两者都是"用户看不到结果、需要人看"的状态；
    // `pending`（还在队列里）不算——那是正常的在途。
    //
    // **一条查询而不是两条相加**：同一文件先失败、重试又被拒时，两条 DISTINCT
    // 相加会把它算两次（实测 3 而不是 2）。这张卡问的是"几个文件需要人看"，
    // 一个文件就是一个。
    out.attention = count_or_zero(
            db_,
            "SELECT COUNT(DISTINCT identity_key) FROM source_occurrences"
            " WHERE discovered_unix_ns >= ? AND state IN ('parse_failed','rejected')",
            since);
    out.scope_note = "今日 00:00 起（按本地时区，重启后仍保留）";
    return out;
}

} // namespace app
} // namespace dva
