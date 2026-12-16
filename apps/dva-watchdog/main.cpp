// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// dva-watchdog —— 外部兜底转储（T-ENG-050，仅 Windows）。
//
// 为什么要有进程外的它：栈溢出/堆损坏时，崩溃线程自己调 MiniDumpWriteDump
// 不可靠（可能二次崩、可能拿不到好栈）。watchdog 是独立进程，目标进程还
// 活着时从外面 dump 它，不依赖目标进程的任何内部状态。
//
// 两种模式：
//   --pid <n> --out <path>                          立即外部转储一次
//   --monitor --pid <n> --heartbeat <file>
//       [--stale-ms <n>] [--cooldown-ms <n>] [--build-id <id>] [--out-dir <dir>]
//       心跳超时（进程活着但挂了）→ 转储。
//
// 2026-11-13 修：旧实现转储一次就 `return`，于是启动 5s 后 watchdog 必然
// 已经退出——真正挂死时反而没人兜底。现在转储后继续监控：冷却期内不重复写，
// 心跳恢复后重新布防；只有心跳文件消失或目标进程退出才结束（宿主 stop_watchdog
// 靠删心跳让它退出）。文件名带 build_id + UTC + 序号，不再按 pid 互相覆盖。
// 被宿主以子进程启动（platform::start_watchdog），生命周期与宿主绑定；
// 本进程自身崩溃无副作用。心跳文件由宿主写，watchdog 只读 mtime。

#include "dva/platform/Crash.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <thread>

#if defined(DVA_OS_WINDOWS)
#  define WIN32_LEAN_AND_MEAN
#  define NOMINMAX
#  include <windows.h>

static unsigned long long filetime_ms(const FILETIME &ft)
{
    return (static_cast<unsigned long long>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

int dump_now(unsigned long pid, const char *out)
{
    if (dva::platform::write_external_dump(pid, out)) {
        std::printf("watchdog: dump written to %s\n", out);
        return 0;
    }
    std::printf("watchdog: dump FAILED (pid=%lu, out=%s, GetLastError=%lu)\n", pid, out,
                GetLastError());
    return 1;
}

// UTC 基本格式时间戳：文件名里不能有空格/冒号，也不受本机时区影响。
void stamp_utc(char out[32])
{
    SYSTEMTIME utc{};
    ::GetSystemTime(&utc);
    std::snprintf(out, 32, "%04u%02u%02uT%02u%02u%02uZ",
                  static_cast<unsigned>(utc.wYear), static_cast<unsigned>(utc.wMonth),
                  static_cast<unsigned>(utc.wDay), static_cast<unsigned>(utc.wHour),
                  static_cast<unsigned>(utc.wMinute), static_cast<unsigned>(utc.wSecond));
}

int monitor(unsigned long pid, const char *heartbeat, long stale_ms, long cooldown_ms,
            const char *out_dir, const char *build_id)
{
    const char *build = (build_id != nullptr && build_id[0] != '\0') ? build_id : "unknown";
    // 同一段挂死最多留 3 份：持续挂死一整天不该写满磁盘；心跳恢复后归零。
    constexpr unsigned kMaxDumpsPerHang = 3;
    unsigned sequence = 0;      // 文件名序号，单调递增，避免同一秒互相覆盖
    unsigned consecutive = 0;   // 本次挂死已转储次数
    unsigned long long last_dump_ms = 0;
    bool armed = true;          // 心跳恢复后允许立刻转储下一次挂死

    while (true) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        WIN32_FILE_ATTRIBUTE_DATA cur{};
        if (GetFileAttributesExA(heartbeat, GetFileExInfoStandard, &cur) == 0) {
            // 心跳文件消失 = 宿主正常退出：监控使命结束（宿主退出后由
            // 宿主自己负责清理；watchdog 不是尸体检验员）。
            std::printf("watchdog: heartbeat gone, exiting\n");
            return 0;
        }
        FILETIME now_ft{};
        GetSystemTimeAsFileTime(&now_ft);
        const unsigned long long now_ms = filetime_ms(now_ft) / 10000ull;
        const unsigned long long beat_ms = filetime_ms(cur.ftLastWriteTime) / 10000ull;
        // 时钟回拨不能当成挂死：无符号减法会得到一个巨大的差值。
        const bool clock_skew = now_ms < beat_ms;
        const unsigned long long diff_ms = clock_skew ? 0ull : now_ms - beat_ms;
        if (clock_skew || diff_ms <= static_cast<unsigned long long>(stale_ms)) {
            armed = true;
            consecutive = 0;
            continue;
        }
        // 心跳停了，但目标可能已经正常退出（来不及删心跳）——那种情况
        // 进程内钩子已经处理过或根本没崩，这里不该报错。
        HANDLE probe = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (probe == nullptr) {
            std::printf("watchdog: heartbeat stale but pid %lu is gone, nothing to dump\n",
                        pid);
            return 0;
        }
        CloseHandle(probe);
        if (consecutive >= kMaxDumpsPerHang) {
            continue;
        }
        if (!armed && now_ms - last_dump_ms < static_cast<unsigned long long>(cooldown_ms)) {
            continue;   // 冷却中：继续盯心跳与进程，但不重复写
        }
        // 心跳停滞 = 进程活着但疑似挂死：从外面转储**活进程**——这正是
        // 进程内 handler 做不到的事（挂死不崩溃，SEH 不会触发）。
        char stamp[32] = { 0 };
        stamp_utc(stamp);
        char out[700];
        std::snprintf(out, sizeof(out), "%s\\dva-hang-%s-%s-%lu-%u.dmp", out_dir, build,
                      stamp, pid, ++sequence);
        std::printf("watchdog: heartbeat stale %llu ms > %ld ms, dumping #%u\n", diff_ms,
                    stale_ms, sequence);
        (void)dump_now(pid, out);
        last_dump_ms = now_ms;
        ++consecutive;
        armed = false;
    }
}

int main(int argc, char **argv)
{
    unsigned long pid = 0;
    const char *out = nullptr;
    const char *heartbeat = nullptr;
    const char *out_dir = ".";
    const char *build_id = nullptr;
    long stale_ms = 5000;
    long cooldown_ms = 60000;
    bool monitor_mode = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--pid") == 0 && i + 1 < argc) {
            pid = std::strtoul(argv[++i], nullptr, 10);
        } else if (std::strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            out = argv[++i];
        } else if (std::strcmp(argv[i], "--heartbeat") == 0 && i + 1 < argc) {
            heartbeat = argv[++i];
        } else if (std::strcmp(argv[i], "--stale-ms") == 0 && i + 1 < argc) {
            stale_ms = std::strtol(argv[++i], nullptr, 10);
        } else if (std::strcmp(argv[i], "--cooldown-ms") == 0 && i + 1 < argc) {
            cooldown_ms = std::strtol(argv[++i], nullptr, 10);
        } else if (std::strcmp(argv[i], "--build-id") == 0 && i + 1 < argc) {
            build_id = argv[++i];
        } else if (std::strcmp(argv[i], "--out-dir") == 0 && i + 1 < argc) {
            out_dir = argv[++i];
        } else if (std::strcmp(argv[i], "--monitor") == 0) {
            monitor_mode = true;
        }
    }
    if (monitor_mode) {
        // monitor 模式的产物是 --out-dir 下的 dva-hang-<build>-<UTC>-<pid>-<n>.dmp，
        // 不需要 --out。
        // 2026-10-24 修：此前这段校验在分派之前，要求 --out 非空，
        // 于是文档写的 monitor 用法根本进不去（直接打印 usage 退 2）。
        if (pid == 0 || heartbeat == nullptr || out_dir == nullptr) {
            std::printf("%s\n",
                        "usage: dva-watchdog --monitor --pid <n> --heartbeat <file> "
                        "[--stale-ms <n>] [--cooldown-ms <n>] [--build-id <id>] "
                        "[--out-dir <dir>]");
            return 2;
        }
        if (stale_ms < 0) {
            stale_ms = 0;
        }
        if (cooldown_ms < 0) {
            cooldown_ms = 0;
        }
        return monitor(pid, heartbeat, stale_ms, cooldown_ms, out_dir, build_id);
    }
    if (pid == 0 || out == nullptr) {
        std::printf("%s\n", "usage: dva-watchdog --pid <n> --out <path>");
        return 2;
    }
    return dump_now(pid, out);
}

#else

// 非 Windows 平台的外部转储归 systemd-coredump / ptrace 工具链（见 Crash.h），
// watchdog 不构建。保留一个占位 main 以便误编译时给出可读错误。
int main()
{
    std::printf("%s\n",
                "dva-watchdog is Windows-only; core dumps on Linux go via systemd-coredump");
    return 3;
}

#endif
