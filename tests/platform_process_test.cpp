// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `platform::run_and_wait` / `sibling_executable` 的契约（P5-S2，DEV-012 底座）。
//
// ## 为什么它必须单独有测试
//
// 两段式打开的全部安全性都压在"**崩溃**与**正常退出**能被分开"这一件事上。
// 如果 `run_and_wait` 把段错误折成"退出码非 0"，那么适配器就分不清
// 「文件不合法」（该拒文件）和「读它的代码崩了」（该报产品缺陷）——
// 而后者正是 DEV-012 要挡的东西。这个区分不能靠"读代码觉得对"，
// 必须有一条会红的断言。
//
// ## 为什么要"派自己"
//
// 需要一个**真的会崩**的子进程。自己加一个 `--crash` 模式是最省的办法，
// 而且顺带验证了 `sibling_executable` 能找到自己（那正是适配器找
// `dva_dxd_rehearsal` 的方式）。用一个 mock 函数指针是测不出真崩溃的——
// 段错误不能靠返回值模拟。

#include "dva/platform/Process.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#if defined(DVA_OS_WINDOWS)
#  define WIN32_LEAN_AND_MEAN
#  define NOMINMAX
#  include <windows.h>
#else
#  include <csignal>
#  include <thread>
#  include <chrono>
#endif

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool ok, const char *what)
{
    std::printf("%s %s\n", ok ? "[PASS]" : "[FAIL]", what);
    if (ok) {
        ++g_pass;
    } else {
        ++g_fail;
    }
}

/// 本可执行文件的名字（不带扩展名）。`sibling_executable` 按它找自己。
constexpr const char *kSelfStem = "dva_platform_process";

int child_mode(int argc, char **argv)
{
    if (argc >= 3 && std::strcmp(argv[1], "--exit") == 0) {
        return std::atoi(argv[2]);
    }
    if (argc >= 2 && std::strcmp(argv[1], "--crash") == 0) {
#if defined(DVA_OS_WINDOWS)
        // 直接写空指针：要的是**真的**访问违例（0xC0000005），
        // 不是 raise 一个能被运行时接住的异常。
        volatile int *p = nullptr;
        *p = 42;
#else
        // 要的是**真的被信号打死**（父进程看到 WIFSIGNALED），不是"退出码非 0"。
        // 直接 `std::raise(SIGSEGV)` 在 ASan/UBSan 构建下不成立：sanitizer 在
        // 初始化时装了自己的 SIGSEGV 处理器，raise 出来的是
        // `AddressSanitizer:DEADLYSIGNAL` + `_exit(1)`，父进程看到的是"正常退出，
        // 码 1"，`kCrashed` 的两条断言就红了（2026-10-29 CI 的 san 层实测）。
        // 所以先把处理器还原成默认动作再 raise——这样有没有 sanitizer 都是同一个信号。
        std::signal(SIGSEGV, SIG_DFL);
        std::raise(SIGSEGV);
#endif
        return 0; // 走不到
    }
    if (argc >= 3 && std::strcmp(argv[1], "--sleep") == 0) {
        const int ms = std::atoi(argv[2]);
#if defined(DVA_OS_WINDOWS)
        ::Sleep(static_cast<DWORD>(ms));
#else
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
#endif
        return 0;
    }
    return -1;
}

} // namespace

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    // 子进程模式：被自己派出去时走这里。
    const int child = child_mode(argc, argv);
    if (child >= 0) {
        return child;
    }

    // ---- ① 找不到的兄弟 → 空串（不是抛异常、不是返回一个不存在的路径） ----
    const std::string missing = dva::platform::sibling_executable("dva_no_such_helper_xyz");
    check(missing.empty(), "sibling_executable：不存在的兄弟返回空串");

    // ---- ② 自己就是自己的兄弟 → 必须找得到 ----
    //
    // 这条同时也是"适配器能找到 dva_dxd_rehearsal"的同一段代码：
    // 找得到自己，就找得到同目录的任何一个真实文件。
    const std::string self = dva::platform::sibling_executable(kSelfStem);
    check(!self.empty(),
          "sibling_executable：同目录里存在的兄弟能找到（否则两段式打开会静默降级）");
    if (!self.empty()) {
        std::printf("       self = %s\n", self.c_str());
    }

    // ---- ③ 起不来的进程 → kSpawnFailed，且不是 kCrashed ----
    //
    // "没起来"和"起来了但崩了"必须分开：前者是部署问题（该报环境错），
    // 后者是数据问题（该拒文件）。混成一个，用户会被告知"文件损坏"，
    // 而实际上是程序少了个文件。
    const dva::platform::ProcessResult no_exe =
            dva::platform::run_and_wait("dva_no_such_helper_xyz", {}, 5000);
    check(no_exe.outcome == dva::platform::ProcessOutcome::kSpawnFailed,
          "run_and_wait：不存在的可执行文件 → kSpawnFailed（不是 kCrashed）");
    check(!no_exe.why.empty(), "run_and_wait：kSpawnFailed 带原因");

    if (!self.empty()) {
        // ---- ④ 正常退出 → kExited + 真实退出码 ----
        const dva::platform::ProcessResult ex =
                dva::platform::run_and_wait(self, { "--exit", "7" }, 10000);
        check(ex.outcome == dva::platform::ProcessOutcome::kExited,
              "run_and_wait：正常退出 → kExited");
        check(ex.exit_code == 7, "run_and_wait：退出码原样带回（不归一化）");
        check(!ex.timed_out, "run_and_wait：正常退出不算超时");

        // 退出码 0 也要能区分出来（别把"0"当成"没跑"）。
        const dva::platform::ProcessResult zero =
                dva::platform::run_and_wait(self, { "--exit", "0" }, 10000);
        check(zero.outcome == dva::platform::ProcessOutcome::kExited && zero.exit_code == 0,
              "run_and_wait：退出码 0 与 kSpawnFailed 不混淆");

        // ---- ⑤ 真崩溃 → kCrashed（这是整条链路的根） ----
        const dva::platform::ProcessResult crash =
                dva::platform::run_and_wait(self, { "--crash" }, 10000);
        check(crash.outcome == dva::platform::ProcessOutcome::kCrashed,
              "run_and_wait：访问违例/段错误 → kCrashed（不是「退出码非 0」）");
        check(!crash.why.empty(), "run_and_wait：kCrashed 带原因");
        std::printf("       crash: rc=%d why=%s\n", crash.exit_code, crash.why.c_str());

        // ---- ⑥ 挂住 → 超时被杀，记 kCrashed + timed_out ----
        //
        // "它能崩"和"它能挂住"是同一类风险：被调方是不可信的原生库。
        // 没有超时，一次挂住就是整个采集流程停在这里。
        const dva::platform::ProcessResult slow =
                dva::platform::run_and_wait(self, { "--sleep", "10000" }, 300);
        check(slow.outcome == dva::platform::ProcessOutcome::kCrashed && slow.timed_out,
              "run_and_wait：超时被强制终止 → kCrashed + timed_out");
        check(!slow.why.empty(), "run_and_wait：超时带原因");
    }

    std::printf("\n%d 条通过，%d 条失败\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
