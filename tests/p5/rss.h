// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 进程驻留内存探针（P5-S6-05/08，对应 P5 详细设计 SC-09 ⑤、§11.8 L5）
//
// ## 为什么这个探针必须写在测试里而不是产品里
//
// `RSS` 是**进程**属性，不是模块属性。产品里没有"我占了多少内存"这个接口，
// 也不该有——那会把操作系统的口径焊进应用层。测试读它，只是为了让
// "1000 次拒绝后没有泄漏"与"浸泡 30 分钟没有单调上升"这两条**可判定**。
//
// ## 两条纪律
//
// 1. **取不到就返回 0，调用方必须自己判 0**。返回 0 表示"这次没测到"，
//    不是"内存是 0"。把 0 当基线会让"增长 < 阈值"恒成立——那是假绿。
// 2. **只在同进程内比较**。跨平台绝对值不可比（Windows 的 WorkingSet 含
//    共享页，Linux 的 VmRSS 不含），判据一律写成"本进程前后差值"。

#pragma once

#include <cstdint>

#if defined(_WIN32)
#  include <windows.h>
#  include <psapi.h>
#else
#  include <cstdio>
#  include <unistd.h>
#endif

namespace dva {
namespace test {

/// 当前进程的驻留集（字节）。取不到返回 0（见文件头纪律 1）。
inline std::uint64_t current_rss_bytes()
{
#if defined(_WIN32)
    // `GetProcessMemoryInfo` 在 PSAPI_VERSION>=2 时映射到 Kernel32 的
    // `K32GetProcessMemoryInfo`，因此**不需要**额外链接 psapi.lib。
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    if (::GetProcessMemoryInfo(::GetCurrentProcess(),
                               reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&pmc),
                               static_cast<DWORD>(sizeof(pmc)))
        == 0) {
        return 0;
    }
    return static_cast<std::uint64_t>(pmc.WorkingSetSize);
#else
    std::FILE *fp = std::fopen("/proc/self/statm", "rb");
    if (fp == nullptr) {
        return 0;
    }
    unsigned long pages_total = 0;
    unsigned long pages_resident = 0;
    const int n = std::fscanf(fp, "%lu %lu", &pages_total, &pages_resident);
    std::fclose(fp);
    if (n != 2) {
        return 0;
    }
    const long page = ::sysconf(_SC_PAGESIZE);
    const std::uint64_t unit = page > 0 ? static_cast<std::uint64_t>(page) : 4096ull;
    return static_cast<std::uint64_t>(pages_resident) * unit;
#endif
}

} // namespace test
} // namespace dva
