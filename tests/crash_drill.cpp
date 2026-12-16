// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 崩溃演练（T-ENG-050 / GATE-1E："故意崩溃能产出可符号化的 dump"）。
//
// 这条测试回答三个问题，缺一个 GATE-1E 就不成立：
//   1. 进程真的崩了（子进程以 0xC0000005 退出，不是"被测试框架吞掉"）；
//   2. 进程内钩子真的写下了 dump，且最后遗言带 build id（dump 与符号能对上）；
//   3. dump **结构可解析**且模块表里有崩溃的那个可执行文件——这是"可符号化"
//      的最低含义：调试器拿到 dump 后能定位到具体模块，再配上同 build id 归档的
//      PDB 就能还原调用栈。只检查"文件非空"是不够的：一个被截断的文件同样非空。
//
// 用法：
//   dva_crash_drill.exe --crash <dir>     # 子进程模式：装钩子后故意空指针写
//   dva_crash_drill.exe                   # 父进程模式：拉子进程 + 校验产物

#include "dva/platform/Crash.h"
#include "dva/platform/Log.h"
#include "dva/platform/Version.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#include <werapi.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#ifndef DVA_TEST_TMP_DIR
#  define DVA_TEST_TMP_DIR "."
#endif

namespace {

int g_failures = 0;

void check(bool ok, const char *what)
{
    std::printf("%s%s\n", ok ? "[PASS] " : "[FAIL] ", what);
    if (!ok) {
        ++g_failures;
    }
}

std::string self_path()
{
    char buffer[MAX_PATH] = { 0 };
    GetModuleFileNameA(nullptr, buffer, MAX_PATH);
    return std::string(buffer);
}

bool spawn_crashing_child(const std::string &exe, const std::string &crash_dir, DWORD *exit_code)
{
    std::string command = "\"" + exe + "\" --crash \"" + crash_dir + "\"";
    std::vector<char> mutable_command(command.begin(), command.end());
    mutable_command.push_back('\0');

    STARTUPINFOA startup = {};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child = {};
    if (CreateProcessA(nullptr, mutable_command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                       nullptr, nullptr, &startup, &child)
        == 0) {
        return false;
    }
    // WER 在崩溃后要生成 AppCrash 报告，实测 5~9 s；跑满套件时更慢（本机
    // HKLM\SOFTWARE\Microsoft\Windows\Windows Error Reporting\ServiceTimeout
    // = 60000）。30 s 曾被拖成超时，于是下面两个断言一起假红。给足余量，
    // 同时约定：一旦真的超时就主动收尸，不能留一个活着的子进程占着句柄。
    const DWORD waited = WaitForSingleObject(child.hProcess, 90000);
    const bool ok = waited == WAIT_OBJECT_0;
    if (ok) {
        GetExitCodeProcess(child.hProcess, exit_code);
    } else {
        // 用不可能被误认成 0xC0000005 的哨兵；不回写 *exit_code，
        // 让"子进程按时退出"这条断言保持能红。
        TerminateProcess(child.hProcess, 0xDEADBEEFu);
        WaitForSingleObject(child.hProcess, 5000);
    }
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
    return ok;
}

bool read_file(const char *path, std::vector<char> *out)
{
    // 崩溃子进程持有 crash-tail.jsonl 的预打开写句柄（install 时 CreateFileA，
    // 只在进程退出时才由 OS 关闭）。只读打开时必须允许 FILE_SHARE_WRITE，
    // 否则只要子进程还活着就报 ERROR_SHARING_VIOLATION，读回空串并把
    // "Crash Tail" 两条断言变成与被测行为无关的假红。
    HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER size = {};
    GetFileSizeEx(file, &size);
    if (size.QuadPart <= 0 || size.QuadPart > (64LL << 20)) { // 64MB 上限：测试不该读到这么大
        CloseHandle(file);
        return false;
    }
    out->resize(static_cast<std::size_t>(size.QuadPart));
    DWORD read = 0;
    const BOOL ok = ReadFile(file, out->data(), static_cast<DWORD>(out->size()), &read, nullptr);
    CloseHandle(file);
    return ok != 0 && read == out->size();
}

// dump 是否"可符号化"的最低判据：模块表可解析，且包含指定模块名。
bool dump_lists_module(const char *dump_path, const char *needle)
{
    std::vector<char> bytes;
    if (!read_file(dump_path, &bytes)) {
        return false;
    }
    const auto *base = reinterpret_cast<const BYTE *>(bytes.data());
    PMINIDUMP_DIRECTORY directory = nullptr;
    PVOID stream = nullptr;
    ULONG stream_size = 0;
    if (MiniDumpReadDumpStream(const_cast<BYTE *>(base), ModuleListStream, &directory, &stream,
                               &stream_size)
        == FALSE) {
        return false;
    }
    const auto *list = static_cast<const MINIDUMP_MODULE_LIST *>(stream);
    for (ULONG i = 0; i < list->NumberOfModules; ++i) {
        const MINIDUMP_MODULE &module = list->Modules[i];
        const auto *name = reinterpret_cast<const MINIDUMP_STRING *>(base + module.ModuleNameRva);
        const std::size_t chars = name->Length / sizeof(WCHAR);
        std::string narrow;
        narrow.reserve(chars);
        for (std::size_t c = 0; c < chars; ++c) {
            const WCHAR wc = name->Buffer[c];
            narrow.push_back(wc < 128 ? static_cast<char>(wc) : '?');
        }
        if (narrow.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

std::string read_text(const char *path)
{
    std::vector<char> bytes;
    if (!read_file(path, &bytes)) {
        return {};
    }
    return std::string(bytes.begin(), bytes.end());
}

} // namespace

int main(int argc, char **argv)
{
    if (argc >= 3 && std::strcmp(argv[1], "--crash") == 0) {
        // 这是一次**故意**崩溃，不需要 WerFault 为它生成 AppCrash 报告：
        // 生成/排队报告会拖住进程 5~60 s，还会在 ReportArchive 里堆垃圾，
        // 而崩溃演练关心的只是 SEH 钩子有没有写全产物。关掉 UI、快照与
        // 上报队列（WerSetFlags 传的 flags 不含 QUEUE，等价于取消排队）。
        // 注意这不改变崩溃本身：进程仍由未处理 SEH 以 0xC0000005 终止，
        // 退出码是 OS 给的，不是测试自己写的；EXCEPTION_CONTINUE_SEARCH
        // 的路径也照走，平台库的线上行为一点没动。
        ::SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);
        (void)::WerSetFlags(WER_FAULT_REPORTING_NO_UI
                            | WER_FAULT_REPORTING_DISABLE_SNAPSHOT_CRASH
                            | WER_FAULT_REPORTING_FLAG_DISABLE_THREAD_SUSPENSION);
        dva::platform::install_crash_handler(argv[2]);
        const std::string log_dir = std::string(argv[2]) + "/logs";
        dva::log::config log_cfg;
        log_cfg.log_dir = log_dir.c_str();
        log_cfg.async = false; // crash-tail 测试不依赖异步 worker 调度
        // 夹具必须真的落进 crash tail：默认阈值是 info，写 debug 会被 facade
        // 直接过滤（并计入 filtered），导出恒为空——测的就不是 ring 了。
        log_cfg.default_level = dva::log::level::debug;
        if (dva::log::init(log_cfg)) {
            for (int i = 0; i < 12; ++i) {
                dva::log::write(dva::log::level::debug, "platform", "crash.drill.context",
                                "crash-tail fixture");
            }
        }
        // 故意空指针写：走的是"未处理 SEH → SetUnhandledExceptionFilter"这条真实路径。
        // 用变量传 0 而不是字面量 0，避免优化器把这次写整段删掉；volatile 保证不会被省。
        intptr_t zero = 0;
        volatile int *bomb = reinterpret_cast<volatile int *>(zero);
        *bomb = 1;
        std::printf("%s\n", "[FAIL] 空指针写没有触发崩溃——本测试的前提不成立");
        return 0;
    }

    const std::string crash_dir = std::string(DVA_TEST_TMP_DIR) + "/crash-drill";
    // 先清掉上一轮的产物：否则"找到了 .dmp"可能找到的是旧的，测试就成了摆设。
    // 用 remove_all 同时删子目录（logs/<session>），否则每轮都会留下旧会话日志。
    {
        std::error_code ec;
        std::filesystem::remove_all(crash_dir, ec);
    }

    DWORD exit_code = 0;
    check(spawn_crashing_child(self_path(), crash_dir, &exit_code), "拉起故意崩溃的子进程");
    check(exit_code == 0xC0000005u, "子进程以访问违例退出（0xC0000005）");

    // 文件名带子进程 pid，父进程只知道目录：按目录找 .dmp。
    std::string found_dump;
    {
        WIN32_FIND_DATAA data = {};
        const std::string pattern = crash_dir + "/*.dmp";
        HANDLE find = FindFirstFileA(pattern.c_str(), &data);
        if (find != INVALID_HANDLE_VALUE) {
            do {
                found_dump = crash_dir + "/" + data.cFileName;
            } while (FindNextFileA(find, &data));
            FindClose(find);
        }
    }
    check(!found_dump.empty(), "进程内钩子产出了 .dmp");
    if (found_dump.empty()) {
        std::printf("\ncrash.drill: FAIL (%d failure(s))\n", g_failures);
        return 1;
    }

    check(dump_lists_module(found_dump.c_str(), "dva_crash_drill"),
          "dump 模块表可解析且包含 dva_crash_drill（可符号化的最低判据）");

    const std::string crash_tail = read_text((crash_dir + "/crash-tail.jsonl").c_str());
    check(crash_tail.find("crash.drill.context") != std::string::npos,
          "真实 SEH handler 导出已提交 Crash Tail");
    check(crash_tail.find("\"schema_version\":2") != std::string::npos,
          "Crash Tail 保持 JSONL schema");
    const std::string lastwords = read_text((crash_dir + "/lastwords.txt").c_str());
    check(lastwords.find("build=") != std::string::npos, "最后遗言带 build 标识");
    check(lastwords.find(dva::platform::build_id()) != std::string::npos,
          "最后遗言里的 build id 与当前二进制一致（dump 与符号能对上）");

    std::printf("\ncrash.drill: %s (%d failure(s)), dump=%s\n", g_failures == 0 ? "PASS" : "FAIL",
                g_failures, found_dump.c_str());
    return g_failures == 0 ? 0 : 1;
}
