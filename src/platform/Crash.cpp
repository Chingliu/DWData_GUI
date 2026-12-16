// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 崩溃转储实现（T-ENG-050）。平台差异全在这里；崩溃路径上不碰堆、不碰锁、
// 不碰 spdlog——只有 Win32 API / 预打开 fd 的直接 write。

#include "dva/platform/Crash.h"

#include "dva/platform/Log.h"
#include "dva/platform/Version.h"

#include <cstdio>
#include <cstring>
#include <string>

#if defined(DVA_OS_WINDOWS)
#  define WIN32_LEAN_AND_MEAN
#  define NOMINMAX
#  include <windows.h>
#  include <dbghelp.h>
#else
#  include <cerrno>
#  include <csignal>
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

namespace dva {
namespace platform {
namespace {

char g_crash_dir[520] = { 0 };
bool g_installed = false;
void build_line(char *out, unsigned long capacity, const char *reason);

char g_signal_lines[5][512] = {};
std::size_t g_signal_line_lengths[5] = {};

void prepare_signal_lines() noexcept
{
    const char *reasons[5] = { "SIGSEGV", "SIGABRT", "SIGFPE", "SIGBUS", "fatal signal" };
    for (std::size_t i = 0; i < 5; ++i) {
        build_line(g_signal_lines[i], sizeof(g_signal_lines[i]), reasons[i]);
        g_signal_line_lengths[i] = std::strlen(g_signal_lines[i]);
    }
}

std::size_t signal_line_index(int sig) noexcept
{
#if !defined(DVA_OS_WINDOWS)
    if (sig == SIGSEGV)
        return 0;
    if (sig == SIGABRT)
        return 1;
    if (sig == SIGFPE)
        return 2;
    if (sig == SIGBUS)
        return 3;
#else
    (void)sig;
#endif
    return 4;
}

// watchdog 的外部兜底状态（仅 Windows 使用；非 Windows 走下面的空实现）。
#if defined(DVA_OS_WINDOWS)
HANDLE g_watchdog_process = nullptr;
char g_heartbeat_path[600] = { 0 };

// 崩溃路径禁止格式化字符串/碰堆：三条路径在 install 期一次性生成，
// SEH handler 里只读这些静态缓冲。
char g_crash_dump_path[600] = { 0 };
char g_lastwords_path[600] = { 0 };
char g_crash_tail_path[600] = { 0 };

// 文件名同时带 build_id 与 UTC 时间，dump 才有机会与同次构建的 PDB 对上。
// 2026-11-13 的现场教训：`dva-crash-28364.dmp` 产生后 exe/PDB 被重编覆盖，
// cdb 报 "Unable to verify timestamp"，崩溃栈只剩 Qt 侧帧可看。
void prepare_crash_paths(const char *crash_dir) noexcept
{
    SYSTEMTIME utc{};
    ::GetSystemTime(&utc);
    std::snprintf(g_crash_dump_path, sizeof(g_crash_dump_path),
                  "%s\\dva-crash-%s-%04u%02u%02uT%02u%02u%02uZ-%lu.dmp", crash_dir,
                  build_id(), static_cast<unsigned>(utc.wYear),
                  static_cast<unsigned>(utc.wMonth), static_cast<unsigned>(utc.wDay),
                  static_cast<unsigned>(utc.wHour), static_cast<unsigned>(utc.wMinute),
                  static_cast<unsigned>(utc.wSecond), ::GetCurrentProcessId());
    std::snprintf(g_lastwords_path, sizeof(g_lastwords_path), "%s\\lastwords.txt", crash_dir);
    std::snprintf(g_crash_tail_path, sizeof(g_crash_tail_path), "%s\\crash-tail.jsonl",
                  crash_dir);
}

// 心跳 = 覆盖写一个 4 字节文件。不用 SetFileTime：有的文件系统/杀软会拦时间戳
// 篡改，而"重新写一遍内容"在任何地方都成立。
bool touch_heartbeat() noexcept
{
    if (g_heartbeat_path[0] == '\0') {
        return false;
    }
    HANDLE file = CreateFileA(g_heartbeat_path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD written = 0;
    WriteFile(file, "beat", 4, &written, nullptr);
    CloseHandle(file);
    return written == 4;
}
#endif

void build_line(char *out, unsigned long capacity, const char *reason)
{
    // 最后遗言的统一格式：reason + build id + 版本。纯 ASCII + 已知缓冲，
    // 不碰堆；build_id/version 是静态字符串字面量，崩溃路径上读它们是安全的。
    std::snprintf(out, capacity, "last-words: %s | build=%s | version=%s\n", reason, build_id(),
                  version());
}

#if defined(DVA_OS_WINDOWS)

// crash-tail 预打开句柄（§8.1）：install 时打开，崩溃时只做 WriteFile。
// 崩溃路径不 open/close 普通文件、不做 JSON 序列化。
HANDLE g_crash_tail_handle = INVALID_HANDLE_VALUE;

// 转储类型：**不要退回 `MiniDumpNormal`**。
//
// `MiniDumpNormal` 只留栈和寄存器，堆里一个字节都没有——2026-11-25 那次
// `QWidget::setFocus+0x299` 读 `[this+8]` 拿到 `0x2130000000a`（低 32 位 = 10）
// 的崩溃，就因为它只能证明"某个 QWidget 的 d_ptr 被写坏了"，**认不出是哪个
// 控件**，四种复现环境全绿也定不了位。三个附加段各管一件事：
//
//   - `MiniDumpWithDataSegs`：模块的 .data/.rdata。Qt 的
//     `QApplicationPrivate::focus_widget`、`qt_button_down`、`qt_last_mouse_receiver`
//     都在 Qt5Widgets 的 .data 里——能直接看出崩溃瞬间焦点挂在谁身上。
//   - `MiniDumpWithIndirectlyReferencedMemory`：栈上指针指向的那块内存（每个
//     限额 4 KB）。坏控件对象本身（几百字节）就在里面，能读 vtable 认类名。
//   - `MiniDumpWithUnloadedModules`：几 KB，排查"热更后加载了旧 DLL"这类问题。
//
// **不加 `MiniDumpWithFullMemory`**：本进程常驻 109 MB 的 .dxd 解出的几亿字节
// 浮点数据，全内存转储会到 GB 级，在异常处理里写这么久会被 watchdog 直接掐死。
constexpr MINIDUMP_TYPE kDumpType = static_cast< MINIDUMP_TYPE >(
        MiniDumpNormal | MiniDumpWithDataSegs | MiniDumpWithIndirectlyReferencedMemory
        | MiniDumpWithUnloadedModules);

// LONG_PTR 供 SetUnhandledExceptionFilter；崩溃路径上只允许 Win32 直接调用。
LONG CALLBACK seh_filter(EXCEPTION_POINTERS *info)
{
    // crash-tail：把 ring 里已序列化的行写到预打开句柄。该函数按 ADR-LOG-001
    // 的契约不取锁、不分配内存（见 Log.h），两边平台都满足"handler 里不分配"。
    if (g_crash_tail_handle != INVALID_HANDLE_VALUE) {
        ::SetFilePointer(g_crash_tail_handle, 0, nullptr, FILE_BEGIN);
        (void)dva::log::dump_crash_tail_to_fd(reinterpret_cast<intptr_t>(g_crash_tail_handle));
        (void)::FlushFileBuffers(g_crash_tail_handle);
        ::FlushFileBuffers(g_crash_tail_handle);
    }
    // MiniDumpWriteDump 内部会调用堆函数——堆已损坏时可能二次崩，这是
    // 进程内方案的已知上限，所以外部有 watchdog 兜底 + WER LocalDumps 兜底。
    if (g_crash_dump_path[0] != '\0') {
        HANDLE file = CreateFileA(g_crash_dump_path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            MINIDUMP_EXCEPTION_INFORMATION mei = { GetCurrentThreadId(), info, FALSE };
            MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file, kDumpType,
                              info != nullptr ? &mei : nullptr, nullptr, nullptr);
            CloseHandle(file);
        }
        HANDLE t = CreateFileA(g_lastwords_path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (t != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(t, g_signal_lines[4], static_cast<DWORD>(g_signal_line_lengths[4]), &written,
                      nullptr);
            CloseHandle(t);
        }
    }
    // 让默认处理继续（WER LocalDumps 兜底），返回 continue search。
    return EXCEPTION_CONTINUE_SEARCH;
}

#else

int g_lastwords_fd = -1;
int g_crash_tail_fd = -1;

void signal_handler(int sig)
{
    // Crash Tail 使用预打开 fd 与 lock-free 固定槽 snapshot，不取普通 mutex、不分配内存。
    if (g_crash_tail_fd >= 0) {
        (void)dva::log::dump_crash_tail_to_fd(static_cast<intptr_t>(g_crash_tail_fd));
        (void)::fsync(g_crash_tail_fd);
    }
    // 只允许 async-signal-safe：预打开 fd 上的 write 是安全的（fd 在 install
    // 时打开，处理期间不 open/close）。写完恢复默认处理并重发，让
    // systemd-coredump / core_pattern 照常拿 core。
    if (g_lastwords_fd >= 0) {
        const std::size_t index = signal_line_index(sig);
        const ssize_t rc =
                write(g_lastwords_fd, g_signal_lines[index], g_signal_line_lengths[index]);
        (void)rc; // 崩溃路径上没有比"尽力写"更好的选择
        (void)::fsync(g_lastwords_fd);
    }
    std::signal(sig, SIG_DFL);
    // 重新触发同样的信号，走默认处理拿 core dump。
    std::raise(sig);
}

#endif

} // namespace

bool install_crash_handler(const char *crash_dir) noexcept
{
    if (crash_dir == nullptr || crash_dir[0] == '\0') {
        return false;
    }
#if defined(DVA_OS_WINDOWS)
    // SHCreateDirectoryEx 需要额外依赖；这里用 CreateDirectory 逐级建——
    // crash_dir 通常只有一层，浅层失败时返回 false，调用方可见。
    if (CreateDirectoryA(crash_dir, nullptr) == 0 && GetLastError() != ERROR_ALREADY_EXISTS) {
        return false;
    }
    std::snprintf(g_crash_dir, sizeof(g_crash_dir), "%s", crash_dir);
    prepare_signal_lines();
    // dump / lastwords / crash-tail 三条路径都在 install 期算好：崩溃时只读缓冲。
    prepare_crash_paths(g_crash_dir);
    // 预打开 crash-tail（§8.1）：崩溃时只 WriteFile，不 open/create。
    if (g_crash_tail_handle != INVALID_HANDLE_VALUE) {
        ::CloseHandle(g_crash_tail_handle);
        g_crash_tail_handle = INVALID_HANDLE_VALUE;
    }
    g_crash_tail_handle = CreateFileA(g_crash_tail_path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                      CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    SetUnhandledExceptionFilter(&seh_filter);
    g_installed = true;
    return true;
#else
    // 目录：POSIX 无逐级 API，mkdir 一层（与 Windows 同假设）。
    if (::mkdir(crash_dir, 0755) != 0 && errno != EEXIST) {
        return false;
    }
    // 最后遗言在 install 时预生成：信号处理器只做 write，不跑 snprintf。
    prepare_signal_lines();
    char path[600] = { 0 };
    std::snprintf(path, sizeof(path), "%s/lastwords.txt", crash_dir);
    // O_TRUNC：最后遗言只关心"最近一次"。
    int fd = ::open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return false;
    }
    // (void)close(old); 允许重复安装：旧 fd 关闭，避免句柄泄漏。
    if (g_lastwords_fd >= 0) {
        ::close(g_lastwords_fd);
    }
    g_lastwords_fd = fd;
    char tail_path[600] = { 0 };
    std::snprintf(tail_path, sizeof(tail_path), "%s/crash-tail.jsonl", crash_dir);
    if (g_crash_tail_fd >= 0) {
        ::close(g_crash_tail_fd);
        g_crash_tail_fd = -1;
    }
    g_crash_tail_fd = ::open(tail_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    // crash-tail 文件不可写不阻止 lastwords/core handler 安装（降级而非静默崩溃）。
    std::snprintf(g_crash_dir, sizeof(g_crash_dir), "%s", crash_dir);
    std::signal(SIGSEGV, &signal_handler);
    std::signal(SIGABRT, &signal_handler);
    std::signal(SIGFPE, &signal_handler);
    std::signal(SIGBUS, &signal_handler);
    g_installed = true;
    return true;
#endif
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
unsigned long write_last_words(const char *crash_dir, const char *reason) noexcept
{
    char line[512];
    build_line(line, sizeof(line), reason != nullptr ? reason : "unknown");
#if defined(DVA_OS_WINDOWS)
    if (crash_dir == nullptr || crash_dir[0] == '\0') {
        return 0;
    }
    char path[600] = { 0 };
    std::snprintf(path, sizeof(path), "%s\\lastwords.txt", crash_dir);
    HANDLE t = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                           nullptr);
    if (t == INVALID_HANDLE_VALUE) {
        return 0;
    }
    DWORD written = 0;
    WriteFile(t, line, static_cast<DWORD>(std::strlen(line)), &written, nullptr);
    CloseHandle(t);
    return written;
#else
    char path[600] = { 0 };
    std::snprintf(path, sizeof(path), "%s/lastwords.txt", crash_dir);
    int fd = ::open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return 0;
    }
    ssize_t rc = ::write(fd, line, std::strlen(line));
    ::close(fd);
    return rc > 0 ? static_cast<unsigned long>(rc) : 0;
#endif
}

#if defined(DVA_OS_WINDOWS)
bool write_external_dump(unsigned long pid, const char *out_path) noexcept
{
    if (out_path == nullptr || out_path[0] == '\0') {
        return false;
    }
    // 最小权限：MiniDumpWriteDump 只需要查询 + 读内存。
    // 用 PROCESS_ALL_ACCESS 会在目标提权/受保护进程时必然失败（同用户同权限
    // 的测试永远发现不了），而且那本身就是个越权申请。
    HANDLE target = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    if (target == nullptr) {
        return false;
    }
    HANDLE file = CreateFileA(out_path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        CloseHandle(target);
        return false;
    }
    // 外部转储不传 ExceptionParam（目标没有崩溃线程上下文可取）。
    const BOOL ok = MiniDumpWriteDump(target, pid, file, kDumpType, nullptr, nullptr, nullptr);
    CloseHandle(file);
    CloseHandle(target);
    return ok != FALSE;
}
#else
bool write_external_dump(unsigned long /*pid*/, const char * /*out_path*/) noexcept
{
    // Linux 的外部转储是 ptrace 领域（gcore），运行时不可假设 gdb 存在；
    // core dump 由 systemd-coredump 接管（见头注释）。诚实返回不支持。
    return false;
}
#endif

// ---------------------------------------------------------------- watchdog 接线
#if defined(DVA_OS_WINDOWS)
bool start_watchdog(const watchdog_options &options) noexcept
{
    if (g_watchdog_process != nullptr) {
        return true; // 幂等：已经起来了就不重复拉
    }
    if (options.exe_path == nullptr || options.exe_path[0] == '\0' || options.out_dir == nullptr
        || options.out_dir[0] == '\0') {
        return false;
    }
    if (CreateDirectoryA(options.out_dir, nullptr) == 0 && GetLastError() != ERROR_ALREADY_EXISTS) {
        return false;
    }
    std::snprintf(g_heartbeat_path, sizeof(g_heartbeat_path), "%s\\watchdog.heartbeat",
                  options.out_dir);
    if (!touch_heartbeat()) {
        g_heartbeat_path[0] = '\0';
        return false;
    }

    char command[2048];
    // build_id 由宿主注入：watchdog 是独立 exe，只重编宿主时它的编译期
    // build_id 会落后，用它自己的会错位。文件名必须与宿主同一次构建对齐。
    std::snprintf(command, sizeof(command),
                  "\"%s\" --monitor --pid %lu --heartbeat \"%s\" --stale-ms %d "
                  "--cooldown-ms %d --build-id \"%s\" --out-dir \"%s\"",
                  options.exe_path, GetCurrentProcessId(), g_heartbeat_path, options.stale_ms,
                  options.cooldown_ms, build_id(), options.out_dir);

    STARTUPINFOA startup = {};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child = {};
    // CREATE_NO_WINDOW：宿主是控制台程序时不要在用户屏幕上再闪一个黑框。
    if (CreateProcessA(nullptr, command, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                       nullptr, &startup, &child)
        == 0) {
        // 起不来就把心跳文件收掉：留一个孤儿心跳，下次 watchdog 会以为宿主还活着。
        DeleteFileA(g_heartbeat_path);
        g_heartbeat_path[0] = '\0';
        return false;
    }
    CloseHandle(child.hThread);
    g_watchdog_process = child.hProcess;
    return true;
}

void beat_watchdog() noexcept
{
    touch_heartbeat();
}

void stop_watchdog() noexcept
{
    if (g_watchdog_process == nullptr) {
        g_heartbeat_path[0] = '\0';
        return;
    }
    // 先删心跳：watchdog 看到心跳消失就自己退出（见 apps/dva-watchdog 的 monitor）。
    if (g_heartbeat_path[0] != '\0') {
        DeleteFileA(g_heartbeat_path);
    }
    WaitForSingleObject(g_watchdog_process, 5000);
    CloseHandle(g_watchdog_process);
    g_watchdog_process = nullptr;
    g_heartbeat_path[0] = '\0';
}
#else
bool start_watchdog(const watchdog_options & /*options*/) noexcept
{
    // Linux 没有外部 watchdog 进程：core dump 归 systemd-coredump / core_pattern。
    return false;
}

void beat_watchdog() noexcept { }

void stop_watchdog() noexcept { }
#endif

} // namespace platform
} // namespace dva
