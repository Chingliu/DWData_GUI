// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// POSIX signal crash-tail integration test: fork/exec child, write logs, SIGSEGV,
// then parent verifies preopened crash-tail and lastwords output.
#include "dva/platform/Crash.h"
#include "dva/platform/Log.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

#ifndef DVA_TEST_TMP_DIR
#  define DVA_TEST_TMP_DIR "."
#endif

#include <csignal>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
std::string read_text(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}
void check(bool ok, const char *message, int *failures)
{
    std::printf("%s%s\n", ok ? "[PASS] " : "[FAIL] ", message);
    if (!ok)
        ++*failures;
}
std::string self_path()
{
    char path[4096] = {};
    const ssize_t n = ::readlink("/proc/self/exe", path, sizeof(path) - 1);
    return n > 0 ? std::string(path, static_cast<std::size_t>(n)) : std::string();
}
} // namespace

int main(int argc, char **argv)
{
    if (argc == 3 && std::strcmp(argv[1], "--crash") == 0) {
        struct rlimit core_limit
        {
            0, 0
        };
        (void)::setrlimit(RLIMIT_CORE, &core_limit);
        if (!dva::platform::install_crash_handler(argv[2]))
            return 3;
        const std::string logs = std::string(argv[2]) + "/logs";
        dva::log::config cfg;
        cfg.log_dir = logs.c_str();
        cfg.async = false;
        // 默认阈值是 info；夹具写 debug 会被过滤，crash tail 恒为空。
        cfg.default_level = dva::log::level::debug;
        if (!dva::log::init(cfg))
            return 4;
        for (int i = 0; i < 12; ++i) {
            dva::log::write(dva::log::level::debug, "platform", "crash.signal.fixture",
                            "pre-crash record");
        }
        volatile int *bad = reinterpret_cast<volatile int *>(static_cast<std::intptr_t>(0));
        *bad = 1;
        return 0;
    }

    int failures = 0;
    const std::string dir = std::string(DVA_TEST_TMP_DIR) + "/crash-signal-drill";
    const std::string exe = self_path();
    const pid_t child = ::fork();
    if (child == 0) {
        ::execl(exe.c_str(), exe.c_str(), "--crash", dir.c_str(), static_cast<char *>(nullptr));
        _exit(127);
    }
    if (child < 0) {
        check(false, "fork child", &failures);
        return 1;
    }
    int status = 0;
    const pid_t waited = ::waitpid(child, &status, 0);
    check(waited == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV,
          "child terminated by SIGSEGV after handler re-raise", &failures);
    const std::string tail = read_text(dir + "/crash-tail.jsonl");
    check(tail.find("crash.signal.fixture") != std::string::npos,
          "POSIX signal handler exported crash-tail records", &failures);
    check(tail.find("\"schema_version\":2") != std::string::npos, "POSIX crash-tail remains JSONL",
          &failures);
    const std::string words = read_text(dir + "/lastwords.txt");
    check(words.find("SIGSEGV") != std::string::npos && words.find("build=") != std::string::npos,
          "POSIX signal handler wrote precomputed lastwords", &failures);
    return failures == 0 ? 0 : 1;
}
