// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// watchdog 外部兜底冒烟（T-ENG-050，仅 Windows）。
//
// 五条路径，缺一条就等于没验证：
//   1. 一次性外部转储：--pid --out，对**活进程**做 MiniDump 并落盘；
//   2. 挂死检测：--monitor + 心跳停更 → 超时后转储 dva-hang-*.dmp
//      （进程内钩子做不到这件事：挂死不崩溃，SEH 不会触发）；
//   3. 负向：心跳持续更新超过 4 倍 stale_ms → **不得**产生任何转储；
//   4. 持续监控：转储后 watchdog 不退出，心跳恢复后重新布防，再次挂死
//      又产出一份**不同文件名**的转储（旧实现 dump 完就 return，真挂死没人管）；
//   5. 正常退出：心跳文件被宿主删除 → watchdog 自己退出，不转储、不残留。
//
// 2026-10-24 修：此前只测了路径 1，而 --monitor 的参数校验在分派之前要求
// --out 非空，文档写的 monitor 用法根本进不去——没测到的路径就没人发现。
// 2026-11-13 修：路径 3/4 补上。此前只有「停更→有 dump」和「删心跳→无 dump」，
// 于是"宿主在 GUI 事件循环期间根本不打心跳、每次启动 +5s 误报一次"连续 82 次
// 全绿。判据必须包含能红的负向例。
//
// dump 文件名自 2026-11-13 起带 build_id + UTC + 序号，测试一律按前缀扫描，
// 不再硬编码 `dva-hang-<pid>.dmp`。

#ifndef DVA_WATCHDOG_EXE
#  error "DVA_WATCHDOG_EXE 未注入（tests/CMakeLists.txt 传入 $<TARGET_FILE:dva_watchdog>）"
#endif

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#ifndef DVA_TEST_TMP_DIR
#  define DVA_TEST_TMP_DIR "."
#endif

namespace {

int failures = 0;
const char *kTmpDir = DVA_TEST_TMP_DIR;

void check(bool ok, const char *what)
{
    std::printf("%s%s\n", ok ? "[PASS] " : "[FAIL] ", what);
    if (!ok) {
        ++failures;
    }
}

bool spawn_child(const char *self_exe, PROCESS_INFORMATION *pi)
{
    STARTUPINFOA si = {};
    si.cb = sizeof(si);
    char cmd[1024];
    std::snprintf(cmd, sizeof(cmd), "\"%s\" --child-sleep", self_exe);
    return CreateProcessA(nullptr, cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, pi) != 0;
}

// 路径 1 专用：watchdog 一次性模式会自己退出，可以同步等。
bool run_watchdog(char *command, DWORD *exit_code)
{
    STARTUPINFOA si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    if (CreateProcessA(nullptr, command, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)
        == 0) {
        return false;
    }
    const DWORD waited = WaitForSingleObject(pi.hProcess, 30000);
    const bool ok = waited == WAIT_OBJECT_0;
    if (ok) {
        GetExitCodeProcess(pi.hProcess, exit_code);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return ok;
}

bool write_text(const char *path, const char *text)
{
    HANDLE f = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD written = 0;
    const DWORD length = static_cast<DWORD>(std::strlen(text));
    WriteFile(f, text, length, &written, nullptr);
    CloseHandle(f);
    return written == length;
}

bool file_bigger_than(const char *path, long long minimum)
{
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER size = {};
    GetFileSizeEx(f, &size);
    CloseHandle(f);
    return size.QuadPart > minimum;
}

// 按前缀找产物：文件名带 build_id/UTC/序号后，硬编码 pid 的名字不再成立。
std::vector<std::string> hang_dumps()
{
    std::vector<std::string> out;
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(kTmpDir, ec)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const std::string name = entry.path().filename().string();
        if (name.rfind("dva-hang-", 0) == 0 && entry.path().extension() == ".dmp") {
            out.push_back(entry.path().string());
        }
    }
    return out;
}

void clear_hang_dumps()
{
    std::error_code ec;
    for (const std::string &path : hang_dumps()) {
        std::filesystem::remove(path, ec);
    }
    check(hang_dumps().empty(), "清理上一轮的挂死转储");
}

bool wait_for_dump_count(std::size_t want, DWORD timeout_ms)
{
    const DWORD start = GetTickCount();
    while (GetTickCount() - start < timeout_ms) {
        if (hang_dumps().size() >= want) {
            return true;
        }
        Sleep(25);
    }
    return hang_dumps().size() >= want;
}

// monitor 模式现在会一直跑：只能异步拉起，靠删心跳让它退出。
bool launch_watchdog(char *command, PROCESS_INFORMATION *wd)
{
    STARTUPINFOA si = {};
    si.cb = sizeof(si);
    return CreateProcessA(nullptr, command, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                          nullptr, &si, wd)
           != 0;
}

bool wait_watchdog_exit(PROCESS_INFORMATION *wd, DWORD timeout_ms, DWORD *exit_code)
{
    const DWORD waited = WaitForSingleObject(wd->hProcess, timeout_ms);
    const bool ok = waited == WAIT_OBJECT_0;
    if (ok) {
        GetExitCodeProcess(wd->hProcess, exit_code);
    } else {
        TerminateProcess(wd->hProcess, 1);
    }
    CloseHandle(wd->hThread);
    CloseHandle(wd->hProcess);
    wd->hProcess = nullptr;
    return ok;
}

void kill_child(PROCESS_INFORMATION *child)
{
    if (child->hProcess == nullptr) {
        return;
    }
    TerminateProcess(child->hProcess, 0);
    CloseHandle(child->hThread);
    CloseHandle(child->hProcess);
    child->hProcess = nullptr;
}

// ---------------------------------------------------------------- 路径 1
void check_immediate_dump(const char *self_exe)
{
    clear_hang_dumps();
    PROCESS_INFORMATION child = {};
    check(spawn_child(self_exe, &child), "拉起 --child-sleep 子进程");
    if (child.hProcess == nullptr) {
        return;
    }
    char dmp[MAX_PATH] = { 0 };
    std::snprintf(dmp, sizeof(dmp), "%s/watchdog.dmp", kTmpDir);
    char cmd[1200] = { 0 };
    std::snprintf(cmd, sizeof(cmd), "\"%s\" --pid %lu --out \"%s\"", DVA_WATCHDOG_EXE,
                  GetProcessId(child.hProcess), dmp);
    DWORD rc = 1;
    check(run_watchdog(cmd, &rc), "watchdog（一次性模式）退出");
    check(rc == 0, "watchdog 退出码 0");
    check(file_bigger_than(dmp, 1024), "dump 文件非空（>1KiB）");
    kill_child(&child);
}

// ---------------------------------------------------------------- 路径 2
void check_hang_detection(const char *self_exe)
{
    clear_hang_dumps();
    PROCESS_INFORMATION child = {};
    check(spawn_child(self_exe, &child), "拉起 --child-sleep 子进程（挂死检测用）");
    if (child.hProcess == nullptr) {
        return;
    }
    const DWORD child_pid = GetProcessId(child.hProcess);

    char heartbeat[MAX_PATH] = { 0 };
    std::snprintf(heartbeat, sizeof(heartbeat), "%s/hang.heartbeat", kTmpDir);
    check(write_text(heartbeat, "beat"), "写初始心跳");

    char cmd[1400] = { 0 };
    std::snprintf(cmd, sizeof(cmd),
                  "\"%s\" --monitor --pid %lu --heartbeat \"%s\" --stale-ms 300 "
                  "--cooldown-ms 2000 --build-id smoke --out-dir \"%s\"",
                  DVA_WATCHDOG_EXE, child_pid, heartbeat, kTmpDir);
    PROCESS_INFORMATION wd = {};
    check(launch_watchdog(cmd, &wd), "拉起 watchdog（monitor 模式）");
    if (wd.hProcess == nullptr) {
        kill_child(&child);
        return;
    }

    check(wait_for_dump_count(1, 10000), "心跳停更后产出挂死转储");
    check(hang_dumps().size() == 1, "冷却期内不重复转储");

    check(DeleteFileA(heartbeat) != 0, "删除心跳文件");
    DWORD rc = 1;
    check(wait_watchdog_exit(&wd, 5000, &rc), "心跳消失后 watchdog 自行退出（5s 内）");
    check(rc == 0, "monitor 退出码 0");
    // 文件刚 CreateFile 时是 0 字节，MiniDumpWriteDump 还在写；等 watchdog
    // 退出后再量大小，才是"转储完整落盘"而不是"文件已存在"。
    const std::vector<std::string> dumps = hang_dumps();
    check(dumps.size() == 1 && file_bigger_than(dumps.front().c_str(), 1024),
          "挂死转储完整落盘且非空（>1KiB）");
    kill_child(&child);
}

// ---------------------------------------------------------------- 路径 3（负向）
// 这条能红：把 watchdog 的"心跳新鲜"判断短路掉，就会在界面正常运行时误报。
void check_no_false_dump_while_beating(const char *self_exe)
{
    clear_hang_dumps();
    PROCESS_INFORMATION child = {};
    check(spawn_child(self_exe, &child), "拉起 --child-sleep 子进程（负向用）");
    if (child.hProcess == nullptr) {
        return;
    }
    const DWORD child_pid = GetProcessId(child.hProcess);

    char heartbeat[MAX_PATH] = { 0 };
    std::snprintf(heartbeat, sizeof(heartbeat), "%s/beating.heartbeat", kTmpDir);
    check(write_text(heartbeat, "beat"), "写初始心跳（负向用）");

    char cmd[1400] = { 0 };
    std::snprintf(cmd, sizeof(cmd),
                  "\"%s\" --monitor --pid %lu --heartbeat \"%s\" --stale-ms 300 "
                  "--cooldown-ms 500 --build-id smoke --out-dir \"%s\"",
                  DVA_WATCHDOG_EXE, child_pid, heartbeat, kTmpDir);
    PROCESS_INFORMATION wd = {};
    check(launch_watchdog(cmd, &wd), "拉起 watchdog（负向：心跳持续更新）");
    if (wd.hProcess == nullptr) {
        kill_child(&child);
        return;
    }

    std::atomic<bool> keep_beating{ true };
    std::thread beater([&] {
        while (keep_beating.load()) {
            write_text(heartbeat, "beat");
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    });
    Sleep(2000);   // > 6 倍 stale_ms
    const bool no_dump = hang_dumps().empty();
    keep_beating.store(false);
    beater.join();
    check(no_dump, "心跳持续更新 2s（stale=300ms）不产生误报转储");

    check(DeleteFileA(heartbeat) != 0, "删除心跳文件（负向用）");
    DWORD rc = 1;
    check(wait_watchdog_exit(&wd, 5000, &rc), "负向用例后 watchdog 自行退出");
    check(rc == 0, "负向用例 monitor 退出码 0");
    kill_child(&child);
}

// ---------------------------------------------------------------- 路径 4（持续监控）
// 这条能红：旧 watchdog 第一次转储后 return，恢复心跳再挂死不会有第二份 dump。
void check_rearm_after_recovery(const char *self_exe)
{
    clear_hang_dumps();
    PROCESS_INFORMATION child = {};
    check(spawn_child(self_exe, &child), "拉起 --child-sleep 子进程（持续监控用）");
    if (child.hProcess == nullptr) {
        return;
    }
    const DWORD child_pid = GetProcessId(child.hProcess);

    char heartbeat[MAX_PATH] = { 0 };
    std::snprintf(heartbeat, sizeof(heartbeat), "%s/rearm.heartbeat", kTmpDir);
    check(write_text(heartbeat, "beat"), "写初始心跳（持续监控用）");

    char cmd[1400] = { 0 };
    std::snprintf(cmd, sizeof(cmd),
                  "\"%s\" --monitor --pid %lu --heartbeat \"%s\" --stale-ms 300 "
                  "--cooldown-ms 400 --build-id smoke --out-dir \"%s\"",
                  DVA_WATCHDOG_EXE, child_pid, heartbeat, kTmpDir);
    PROCESS_INFORMATION wd = {};
    check(launch_watchdog(cmd, &wd), "拉起 watchdog（持续监控）");
    if (wd.hProcess == nullptr) {
        kill_child(&child);
        return;
    }

    check(wait_for_dump_count(1, 10000), "第一次挂死产出转储");

    // 模拟 UI 恢复：持续打心跳，让 watchdog 观察 fresh 并重新布防。
    std::atomic<bool> keep_beating{ true };
    std::thread beater([&] {
        while (keep_beating.load()) {
            write_text(heartbeat, "beat");
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    });
    Sleep(600);   // > 250ms 轮询 + 400ms 冷却
    check(hang_dumps().size() == 1, "心跳恢复期间不再转储");
    keep_beating.store(false);
    beater.join();

    check(wait_for_dump_count(2, 5000), "watchdog 转储后仍存活，再次挂死会再次转储");
    const std::vector<std::string> dumps = hang_dumps();
    check(dumps.size() >= 2, "两次转储落成两个不同文件（不按 pid 覆盖）");

    check(DeleteFileA(heartbeat) != 0, "删除心跳文件（持续监控用）");
    DWORD rc = 1;
    check(wait_watchdog_exit(&wd, 5000, &rc), "持续监控用例后 watchdog 自行退出");
    check(rc == 0, "持续监控 monitor 退出码 0");
    kill_child(&child);
}

// ---------------------------------------------------------------- 路径 5
void check_clean_exit(const char *self_exe)
{
    clear_hang_dumps();
    PROCESS_INFORMATION child = {};
    check(spawn_child(self_exe, &child), "拉起 --child-sleep 子进程（正常退出用）");
    if (child.hProcess == nullptr) {
        return;
    }
    const DWORD child_pid = GetProcessId(child.hProcess);

    char heartbeat[MAX_PATH] = { 0 };
    std::snprintf(heartbeat, sizeof(heartbeat), "%s/exit.heartbeat", kTmpDir);
    check(write_text(heartbeat, "beat"), "写初始心跳（正常退出用）");

    char cmd[1400] = { 0 };
    std::snprintf(cmd, sizeof(cmd),
                  "\"%s\" --monitor --pid %lu --heartbeat \"%s\" --stale-ms 60000 "
                  "--cooldown-ms 60000 --build-id smoke --out-dir \"%s\"",
                  DVA_WATCHDOG_EXE, child_pid, heartbeat, kTmpDir);

    PROCESS_INFORMATION wd = {};
    check(launch_watchdog(cmd, &wd), "拉起 watchdog（monitor / 长超时）");
    if (wd.hProcess != nullptr) {
        // 让 watchdog 先进入轮询，再删心跳：模拟宿主正常退出。
        Sleep(600);
        DeleteFileA(heartbeat);
        DWORD rc = 1;
        check(wait_watchdog_exit(&wd, 5000, &rc), "心跳消失后 watchdog 自行退出（5s 内）");
        check(rc == 0, "正常退出码 0");
    }

    check(hang_dumps().empty(), "正常退出不产生挂死转储");
    kill_child(&child);
}

} // namespace

int main(int argc, char **argv)
{
    if (argc >= 2 && std::strcmp(argv[1], "--child-sleep") == 0) {
        Sleep(15000); // 给父进程留足转储窗口；父进程结束时会终止本进程
        return 0;
    }

    char self_path[MAX_PATH] = { 0 };
    GetModuleFileNameA(nullptr, self_path, MAX_PATH);

    // C4819 雷区：中文与 \n 同一个字面量会触发（MSVC 按 ANSI 读时把尾字节与
    // 反斜杠凑成一对），所以中文一律走 %s 参数——与 crt_leak_guard 同款。
    std::printf("%s\n", "-- 路径 1：一次性外部转储");
    check_immediate_dump(self_path);
    std::printf("%s\n", "-- 路径 2：挂死检测（心跳停更）");
    check_hang_detection(self_path);
    std::printf("%s\n", "-- 路径 3：心跳持续更新不误报（负向）");
    check_no_false_dump_while_beating(self_path);
    std::printf("%s\n", "-- 路径 4：转储后继续监控 + 恢复后重新布防");
    check_rearm_after_recovery(self_path);
    std::printf("%s\n", "-- 路径 5：心跳消失后自行退出");
    check_clean_exit(self_path);

    std::printf("\nwatchdog.smoke: %s (%d failure(s))\n", failures == 0 ? "PASS" : "FAIL",
                failures);
    return failures == 0 ? 0 : 1;
}
