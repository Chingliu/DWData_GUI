// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 统计卡的数据口径（源数据页四张卡）。
//
// ## 为什么不是 `SessionCounters::pushed`
//
// 2026-11-06 现场：只分析了**1 个**文件，卡片"今日发现文件"显示 **2**。
// 因为 `pushed` 是**入队尝试次数**——首次观察必被稳定性门拒（`FileAdmission.cpp`
// 的"第一次见到永远先等"），同一个文件会 push 两次。计数口径与用户问题
// （"今天发现了几个文件"）不是一回事。这里把两件事分开：
//   * `discovered` = 去重后的**文件数**（进入流水线）；
//   * 尝试次数仍然在 `SessionCounters::pushed` 里，留给诊断。
//
// ## 两个来源
//
//   * `kToday`：持久域（结果库的 `source_occurrences`）按自然日查询——
//     重启程序后仍然成立，这才是"今日"两个字的含义；
//   * `kSession`：持久域不可用时（结果库没配/打不开）退回本次运行的计数，
//     并且**必须**在脚注里说明范围，否则用户会把"本次"读成"今日"。
//
// `kUnavailable` 表示"没有可查的来源"：页面显示 `—` 而不是 `0`（P9 §8.2 的
// 空态纪律：0 是"查了、今天没有"，`—` 是"查不了"）。
//
// ## 为什么这两个小函数是 inline
//
// `session_daily_stats` 与 `local_midnight_unix_ns` 同时被 `dva_pipeline_host`
// （Qt-free 的宿主库）与 `dva_app_adapters`（持久域实现）使用，而两者之间没有
// 链接关系（装配层同时链两者）。放进某一个静态库会让另一个变成未定义符号，
// 为两个纯函数新增第三个库又不划算——inline 是这里最小的正确解。

#pragma once

#include <cstdint>
#include <ctime>
#include <string>

namespace dva {
namespace app {

struct DailyStats
{
    enum class Scope {
        kUnavailable = 0,
        kSession,
        kToday,
    };

    Scope scope = Scope::kUnavailable;
    std::uint64_t discovered = 0;
    std::uint64_t parsed = 0;
    std::uint64_t attention = 0;
    /// 已翻译好的范围说明（"今日 00:00 起" / "本次运行" / 不可用原因）。
    std::string scope_note;
};

/// 持久域统计源（`adapters/sqlite_daily_stats.*` 是生产实现）。
///
/// 为什么是 app 层接口而不是 `application` 的端口：端口清单是冻结的 10 个
/// （ADR-0018 v2），而这条查询只有界面在用、没有跨层契约客户。放在 app 层
/// 还能让测试直接注入一个假实现，而不必拖 store 层进 UI 用例。
class IDailyStatsSource
{
public:
    virtual ~IDailyStatsSource() = default;
    /// 查询**从 `since_unix_ns` 起**（含）的统计。
    ///
    /// 边界由调用方算：`PipelineHost` 用注入的时钟 + `local_midnight_unix_ns()`
    /// 得出"今天零点"。实现方**不自己调 `time()`**——否则测试无法固定"现在"，
    /// 而跨零点/夏令时正是这类统计最容易错的时刻。
    virtual DailyStats today(std::int64_t since_unix_ns) const = 0;
};

/// 本次运行的统计（`kSession`）。持久域不可用时的降级来源。
///
/// 值由 `PipelineHost` 从自己的原子计数填进来——这里只做一次口径转换
/// （`attention = 解析失败 + 归档失败 + 放弃`），不持有任何状态。
inline DailyStats session_daily_stats(std::uint64_t discovered, std::uint64_t parsed,
                                      std::uint64_t attention)
{
    DailyStats stats;
    stats.scope = DailyStats::Scope::kSession;
    stats.discovered = discovered;
    stats.parsed = parsed;
    stats.attention = attention;
    // 范围必须写出来。用户看到"今日发现 3"而实际是"本次运行 3"，
    // 就是这次事故的原样复现。
    stats.scope_note = "本次运行（结果库不可用，重启后从头计数）";
    return stats;
}

/// `now_unix_ns` 所在**本地时区自然日**的零点（纳秒）。
///
/// 为什么单独成函数：`localtime_s`（MSVC）/ `localtime_r`（POSIX）的差异、
/// 以及"按本地时区而不是 UTC"这条口径，只该有一处。用 UTC 零点会让
/// 东八区的用户在北京时间 08:00 之前看到"昨天"的数字。
inline std::int64_t local_midnight_unix_ns(std::int64_t now_unix_ns)
{
    constexpr std::int64_t kNanosPerSecond = 1000000000LL;
    const std::time_t seconds = static_cast<std::time_t>(now_unix_ns / kNanosPerSecond);
    std::tm local {};
#if defined(_WIN32)
    if (localtime_s(&local, &seconds) != 0) {
        return 0;
    }
#else
    if (localtime_r(&seconds, &local) == nullptr) {
        return 0;
    }
#endif
    local.tm_hour = 0;
    local.tm_min = 0;
    local.tm_sec = 0;
    // `mktime` 按本地时区解释 `tm`——这正是我们要的。
    const std::time_t midnight = std::mktime(&local);
    if (midnight == static_cast<std::time_t>(-1)) {
        return 0;
    }
    return static_cast<std::int64_t>(midnight) * kNanosPerSecond;
}

} // namespace app
} // namespace dva
