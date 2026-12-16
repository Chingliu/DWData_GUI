// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `Process.h` 的实现。平台差异全在这里，业务侧只看 `ProcessResult`。

#include "dva/platform/Process.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#if defined(DVA_OS_WINDOWS)
#  define WIN32_LEAN_AND_MEAN
#  define NOMINMAX
#  include <windows.h>
#else
#  include <cerrno>
#  include <chrono>
#  include <csignal>
#  include <fcntl.h>
#  include <sys/types.h>
#  include <sys/wait.h>
#  include <thread>
#  include <unistd.h>
#endif

namespace dva {
namespace platform {
namespace {

#if defined(DVA_OS_WINDOWS)

// CreateProcessA 的 lpCommandLine 是可写缓冲，且参数里的空格必须自己加引号。
// 规则取自 MSVC CRT 的 argv 拆分方式（与 mcr_worker 的派发保持同一套）。
std::string quote_arg(const std::string &a)
{
    if (!a.empty() && a.find_first_of(" \t\"") == std::string::npos) {
        return a;
    }
    std::string out = "\"";
    for (std::size_t i = 0; i < a.size(); ++i) {
        std::size_t backslashes = 0;
        while (i < a.size() && a[i] == '\\') {
            ++backslashes;
            ++i;
        }
        if (i == a.size()) {
            out.append(backslashes * 2, '\\');
            break;
        }
        if (a[i] == '"') {
            out.append(backslashes * 2 + 1, '\\');
            out.push_back('"');
        } else {
            out.append(backslashes, '\\');
            out.push_back(a[i]);
        }
    }
    out.push_back('"');
    return out;
}

// NTSTATUS 的 severity 位为 11 时是错误码（0xC0000005 = 访问违例）。
// 正常退出只会是 0..255，所以这两类不会撞。
bool looks_like_ntstatus_crash(DWORD code)
{
    return (code & 0xC0000000u) == 0xC0000000u;
}

#else

std::string errno_text(int e)
{
    return std::strerror(e);
}

#endif

} // namespace

std::string sibling_executable(const std::string &stem)
{
#if defined(DVA_OS_WINDOWS)
    const std::string name = stem + ".exe";
    char self[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameA(nullptr, self, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        return {};
    }
    std::string path(self, n);
    const std::size_t slash = path.find_last_of("\\/");
    if (slash == std::string::npos) {
        return {};
    }
    const std::string candidate = path.substr(0, slash + 1) + name;
    const DWORD attr = GetFileAttributesA(candidate.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return {};
    }
    return candidate;
#else
    const std::string name = stem;
    char self[4096] = {};
    const ssize_t n = ::readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n <= 0) {
        return {};
    }
    std::string path(self, static_cast<std::size_t>(n));
    const std::size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) {
        return {};
    }
    const std::string candidate = path.substr(0, slash + 1) + name;
    if (::access(candidate.c_str(), X_OK) != 0) {
        return {};
    }
    return candidate;
#endif
}

ProcessResult run_and_wait(const std::string &executable, const std::vector<std::string> &args,
                           std::uint64_t timeout_ms)
{
    ProcessResult r;
    if (executable.empty()) {
        r.outcome = ProcessOutcome::kSpawnFailed;
        r.why = "子进程可执行文件路径为空";
        return r;
    }

#if defined(DVA_OS_WINDOWS)
    std::string command = quote_arg(executable);
    for (const std::string &a : args) {
        command.push_back(' ');
        command += quote_arg(a);
    }

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    // CREATE_NO_WINDOW：这是后台探测，弹出控制台窗口会被用户当成故障。
    if (!CreateProcessA(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                        nullptr, &si, &pi)) {
        r.outcome = ProcessOutcome::kSpawnFailed;
        r.why = "CreateProcess 失败（GetLastError=" + std::to_string(GetLastError()) + "）："
                + executable;
        return r;
    }
    CloseHandle(pi.hThread);

    const DWORD wait = WaitForSingleObject(pi.hProcess, static_cast<DWORD>(timeout_ms));
    if (wait == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 0x7FFFu);
        WaitForSingleObject(pi.hProcess, 5000);
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        r.outcome = ProcessOutcome::kCrashed;
        r.exit_code = static_cast<int>(code);
        r.timed_out = true;
        r.why = "子进程超过 " + std::to_string(timeout_ms) + " ms 未返回，已强制终止";
        return r;
    }
    if (wait != WAIT_OBJECT_0) {
        CloseHandle(pi.hProcess);
        r.outcome = ProcessOutcome::kSpawnFailed;
        r.why = "等待子进程失败（WaitForSingleObject 返回 " + std::to_string(wait) + "）";
        return r;
    }

    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    r.exit_code = static_cast<int>(code);
    if (looks_like_ntstatus_crash(code)) {
        char text[16] = {};
        std::snprintf(text, sizeof(text), "0x%08X", static_cast<unsigned>(code));
        r.outcome = ProcessOutcome::kCrashed;
        r.why = std::string("子进程异常终止（") + text + "）";
        return r;
    }
    r.outcome = ProcessOutcome::kExited;
    return r;
#else
    std::vector<char *> argv;
    argv.reserve(args.size() + 2);
    argv.push_back(const_cast<char *>(executable.c_str()));
    for (const std::string &a : args) {
        argv.push_back(const_cast<char *>(a.c_str()));
    }
    argv.push_back(nullptr);

    // **"起不来"必须与"起来了又崩了"分开**（`ProcessOutcome::kSpawnFailed` vs `kCrashed`）。
    //
    // POSIX 上 `execv` 失败发生在**子进程**里，父进程只能看到"子进程退出了"。早先的实现让
    // 子进程 `_exit(127)`，父进程于是报 `kExited, exit_code=127`——「找不到可执行文件」被
    // 说成「程序跑完返回 127」。MSVC 侧用 `CreateProcessA` 的返回值判，天然没有这个问题，
    // 所以只在麒麟上暴露（`p5.platform.process` 的"不存在的可执行文件"一条）。
    //
    // 判据用 CLOEXEC 管道：exec **成功**时内核关闭写端 → 父进程读到 EOF；exec **失败**时
    // 子进程把 errno 写进管道 → 父进程读到 4 字节。这是无竞态的唯一判据，不能靠退出码猜
    // （子进程自己也可以返回 127）。
    int err_pipe[2] = { -1, -1 };
    if (::pipe(err_pipe) != 0) {
        r.outcome = ProcessOutcome::kSpawnFailed;
        r.why = "pipe 失败：" + errno_text(errno);
        return r;
    }
    (void)::fcntl(err_pipe[1], F_SETFD, FD_CLOEXEC);

    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);
        r.outcome = ProcessOutcome::kSpawnFailed;
        r.why = "fork 失败：" + errno_text(errno);
        return r;
    }
    if (pid == 0) {
        // 子进程：只做 execv。失败就把 errno 写给父进程再退出，绝不回父进程的代码路径
        // （否则子进程会继续跑宿主的循环，症状是"文件被读了两遍"）。
        ::close(err_pipe[0]);
        ::execv(executable.c_str(), argv.data());
        const int exec_errno = errno;
        const ssize_t written = ::write(err_pipe[1], &exec_errno, sizeof(exec_errno));
        (void)written;
        ::_exit(127);
    }

    ::close(err_pipe[1]);
    int child_errno = 0;
    ssize_t got_bytes = 0;
    do {
        got_bytes = ::read(err_pipe[0], &child_errno, sizeof(child_errno));
    } while (got_bytes < 0 && errno == EINTR);
    ::close(err_pipe[0]);

    if (got_bytes == static_cast<ssize_t>(sizeof(child_errno))) {
        // exec 失败：先把子进程收尸，再如实报"起不来"
        int ignored = 0;
        ::waitpid(pid, &ignored, 0);
        r.outcome = ProcessOutcome::kSpawnFailed;
        r.why = "exec 失败：" + errno_text(child_errno);
        return r;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    int status = 0;
    for (;;) {
        const pid_t got = ::waitpid(pid, &status, WNOHANG);
        if (got == pid) {
            break;
        }
        if (got < 0) {
            r.outcome = ProcessOutcome::kSpawnFailed;
            r.why = "waitpid 失败：" + errno_text(errno);
            return r;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            ::kill(pid, SIGKILL);
            ::waitpid(pid, &status, 0);
            r.outcome = ProcessOutcome::kCrashed;
            r.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            r.timed_out = true;
            r.why = "子进程超过 " + std::to_string(timeout_ms) + " ms 未返回，已强制终止";
            return r;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    if (WIFSIGNALED(status)) {
        r.outcome = ProcessOutcome::kCrashed;
        r.exit_code = -1;
        r.why = "子进程被信号 " + std::to_string(WTERMSIG(status)) + " 终止";
        return r;
    }
    if (!WIFEXITED(status)) {
        r.outcome = ProcessOutcome::kCrashed;
        r.why = "子进程状态异常（非正常退出）";
        return r;
    }
    r.outcome = ProcessOutcome::kExited;
    r.exit_code = WEXITSTATUS(status);
    return r;
#endif
}

} // namespace platform
} // namespace dva
