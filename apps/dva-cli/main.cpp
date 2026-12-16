// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// dva-cli diag（T-ENG-051）：现场诊断的最小入口。
//
//   dva-cli diag tail [--session <id>] [--last N] [--logs-root <dir>]
//   dva-cli diag bundle --out <dir> [--session <id>] [--logs-root <dir>] [--dump <path>]...
//   dva-cli diag --attach <session-id> ...   # attach 即 --session 的别名：
//                                            # "attach" 的对象是会话产物（日志/转储），
//                                            # 不是活进程——活进程诊断属 watchdog。
//
// bundle 产出的 manifest.json 由 tools/check_bundle.py 校验（结构 + build id 格式 +
// 文件存在）。现场无外网，bundle 是人工带回的唯一载体，所以它必须自描述。

#include "dva/json/Json.h"
#include "dva/platform/LogReader.h"
#include "dva/platform/Version.h"

#include <algorithm>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#if defined(DVA_OS_WINDOWS)
#  define WIN32_LEAN_AND_MEAN
#  define NOMINMAX
#  include <windows.h>
#  include <direct.h>
#else
#  include <dirent.h>
#  include <sys/stat.h>
#endif

namespace {

// 目录列举：与 bridge 同款平台分支，但这里不碰动态库（dva-cli 不依赖 bridge）。
std::vector<std::string> list_dirs(const std::string &parent)
{
    std::vector<std::string> names;
#if defined(DVA_OS_WINDOWS)
    std::string pattern = parent + "\\*";
    WIN32_FIND_DATAA data{};
    HANDLE find = FindFirstFileA(pattern.c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
        return names;
    }
    do {
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u
            && std::strcmp(data.cFileName, ".") != 0 && std::strcmp(data.cFileName, "..") != 0) {
            names.push_back(data.cFileName);
        }
    } while (FindNextFileA(find, &data));
    FindClose(find);
#else
    DIR *dir = opendir(parent.c_str());
    if (dir == nullptr) {
        return names;
    }
    const dirent *entry = readdir(dir); // NOLINT(concurrency-mt-unsafe)
    while (entry != nullptr) {
        const std::string name = entry->d_name;
        if (name != "." && name != "..") {
            names.push_back(name);
        }
        entry = readdir(dir); // NOLINT(concurrency-mt-unsafe)
    }
    closedir(dir);
#endif
    return names;
}

// 会话目录名形如 20261023-142005-18272（8 位日期 + 6 位时间 + pid），字典序即时间序。
// 只判"首字符是数字"太松：日志根下任何数字开头的目录都会被当成会话，
// 然后 tail 去读一个不存在的 dva.log。
bool looks_like_session(const std::string &name)
{
    if (name.size() < 16) {
        return false;
    }
    if (name[8] != '-' || name[15] != '-') {
        return false;
    }
    for (std::size_t i = 0; i < 15; ++i) {
        if (i == 8) {
            continue;
        }
        if (name[i] < '0' || name[i] > '9') {
            return false;
        }
    }
    return true;
}

std::string newest_session(const std::string &logs_root)
{
    const std::vector<std::string> dirs = list_dirs(logs_root);
    std::string best;
    for (const std::string &name : dirs) {
        if (looks_like_session(name) && name > best) {
            best = name;
        }
    }
    return best;
}

// 严格的十进制正整数解析：--last abc / --last -5 直接报用法错误，
// 而不是让 strtol 静默返回 0 或负数（负数会让 tail 的起点算到 size 之后）。
bool parse_positive(const char *text, long *out)
{
    errno = 0;
    char *end = nullptr;
    const long value = std::strtol(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || value <= 0) {
        return false;
    }
    *out = value;
    return true;
}

// 文件大小（字节）：文件不存在或不可读返回 -1，区分"没有"与"是空的"。
long file_size(const std::string &path)
{
    FILE *f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) {
        return -1;
    }
    long size = -1;
    if (std::fseek(f, 0, SEEK_END) == 0) {
        size = std::ftell(f);
    }
    std::fclose(f);
    return size;
}

bool copy_file_contents(const std::string &source, const std::string &destination,
                        std::string *error)
{
    FILE *in = std::fopen(source.c_str(), "rb");
    if (in == nullptr) {
        if (error != nullptr)
            *error = "cannot open source file: " + source.substr(source.find_last_of("/\\\\") + 1);
        return false;
    }
    FILE *out = std::fopen(destination.c_str(), "wb");
    if (out == nullptr) {
        std::fclose(in);
        if (error != nullptr)
            *error = "cannot open bundle file: "
                    + destination.substr(destination.find_last_of("/\\\\") + 1);
        return false;
    }
    bool ok = true;
    char buffer[8192];
    std::size_t n = 0;
    while ((n = std::fread(buffer, 1, sizeof(buffer), in)) > 0) {
        if (std::fwrite(buffer, 1, n, out) != n) {
            ok = false;
            break;
        }
    }
    if (std::ferror(in) != 0)
        ok = false;
    if (std::fclose(in) != 0)
        ok = false;
    if (std::fclose(out) != 0)
        ok = false;
    if (!ok && error != nullptr)
        *error = "copy I/O failed: " + source.substr(source.find_last_of("/\\\\") + 1);
    return ok;
}

void print_usage()
{
    std::printf("%s\n", "usage: dva-cli diag tail [--session <id>] [--last N] [--logs-root <dir>]");
    std::printf("%s\n",
                "       dva-cli diag bundle --out <dir> [--session <id>] [--logs-root <dir>]");
    std::printf("%s\n",
                "                                [--dump <path>]...   (attach = --session 别名)");
}

int cmd_tail(int argc, char **argv)
{
    std::string logs_root = "logs";
    std::string session;
    long last = 20;
    for (int i = 0; i < argc; ++i) {
        if ((std::strcmp(argv[i], "--session") == 0 || std::strcmp(argv[i], "--attach") == 0)
            && i + 1 < argc) {
            session = argv[++i];
        } else if (std::strcmp(argv[i], "--last") == 0 && i + 1 < argc) {
            if (!parse_positive(argv[++i], &last)) {
                std::printf("%s\n", "diag: --last 需要正整数");
                return 2;
            }
        } else if (std::strcmp(argv[i], "--logs-root") == 0 && i + 1 < argc) {
            logs_root = argv[++i];
        }
    }
    if (session.empty()) {
        session = newest_session(logs_root);
    }
    if (session.empty()) {
        std::printf("%s\n", "diag: no session found under logs root");
        return 1;
    }
    // 统一读取实现（LOG-DESIGN §8.3 / L-D12）：CLI tail 与 UI 查看器读同一个
    // `dva::log::reader`，保证"CLI 看到的行"与"界面看到的行"一致。
    const std::string path = logs_root + "/" + session + "/dva.log";
    dva::log::reader::Filter filter; // 不过滤：tail 是原始尾部
    const dva::log::reader::QueryResult result = dva::log::reader::query_file(path, filter);
    if (result.read_errors > 0 && result.records.empty()) {
        std::printf("%s%s\n", "diag: cannot read session log: ", session.c_str());
        return 1;
    }
    const std::size_t total = result.records.size();
    std::printf("%s%s%s%zu%s\n", "session ", session.c_str(), ", ", total, " events; tail:");
    const std::size_t start = (last > 0 && total > static_cast<std::size_t>(last))
            ? total - static_cast<std::size_t>(last)
            : 0;
    for (std::size_t i = start; i < total; ++i) {
        const dva::log::reader::Record &r = result.records[i];
        if (r.parse_error) {
            // 损坏行也照原样打印——现场排查要看到"这一行坏了"，而不是被静默跳过。
            std::printf("%s\n", r.raw_line.c_str());
        } else {
            std::printf("%s %s [%s] %s: %s\n", r.timestamp.c_str(), r.session.c_str(),
                        std::string(dva::log::reader::level_name(r.level)).c_str(), r.event.c_str(),
                        r.message.c_str());
        }
    }
    return 0;
}

int cmd_bundle(int argc, char **argv)
{
    std::string logs_root = "logs";
    std::string session;
    std::string out;
    std::vector<std::string> dumps;
    for (int i = 0; i < argc; ++i) {
        if ((std::strcmp(argv[i], "--session") == 0 || std::strcmp(argv[i], "--attach") == 0)
            && i + 1 < argc) {
            session = argv[++i];
        } else if (std::strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            out = argv[++i];
        } else if (std::strcmp(argv[i], "--logs-root") == 0 && i + 1 < argc) {
            logs_root = argv[++i];
        } else if (std::strcmp(argv[i], "--dump") == 0 && i + 1 < argc) {
            dumps.push_back(argv[++i]);
        }
    }
    if (out.empty()) {
        print_usage();
        return 2;
    }
    if (session.empty()) {
        session = newest_session(logs_root);
    }

#if defined(DVA_OS_WINDOWS)
    if (CreateDirectoryA(out.c_str(), nullptr) == 0 && GetLastError() != ERROR_ALREADY_EXISTS) {
#else
    if (::mkdir(out.c_str(), 0755) != 0 && errno != EEXIST) {
#endif
        std::printf("%s%s\n", "diag: cannot create bundle dir: ", out.c_str());
        return 1;
    }

    std::vector<std::string> files;
    std::vector<std::string> errors;
    const auto add_copy = [&](const std::string &source, const std::string &requested_name) {
        std::string name = requested_name;
        unsigned suffix = 2;
        while (std::find(files.begin(), files.end(), name) != files.end()) {
            const std::size_t dot = requested_name.find_last_of('.');
            const std::string stem =
                    dot == std::string::npos ? requested_name : requested_name.substr(0, dot);
            const std::string ext =
                    dot == std::string::npos ? std::string() : requested_name.substr(dot);
            name = stem + "-" + std::to_string(suffix++) + ext;
        }
        const std::string destination = out + "/" + name;
        std::string error;
        if (copy_file_contents(source, destination, &error)) {
            files.push_back(name);
        } else {
            errors.push_back(error);
        }
    };
    if (!session.empty()) {
        // 诊断包收集全部轮转日志，不仅是当前 dva.log。
        const std::string session_dir = logs_root + "/" + session;
        const std::vector<std::string> discovered =
                dva::log::reader::discover_log_files(session_dir);
        if (discovered.empty())
            errors.push_back("missing session log: " + session_dir);
        for (const std::string &src : discovered) {
            const std::string name = src.substr(src.find_last_of("/\\") + 1);
            add_copy(src, name);
        }
    } else {
        errors.push_back("missing session under logs root");
    }
    for (const std::string &dump : dumps) {
        const std::string name = dump.substr(dump.find_last_of("/\\") + 1);
        add_copy(dump, name);
    }
    // 崩溃上下文属于可选附件：缺失不令 bundle 失败。
    // 崩溃上下文属于可选附件：缺失不令 bundle 失败。
    //
    // **0 字节的附件不登记**：`install_crash_handler` 会在启动时就预打开
    // crash-tail.jsonl / lastwords.txt（崩溃时才能只 write 不 open）。进程没崩，
    // 它们就是 0 字节——把它登记进 manifest 等于宣称"带回了崩溃上下文"，而
    // check_bundle 的"登记的文件必须非空"正是为了拦这种情况。这里把它们记进
    // `skipped_empty`，既不冒充附件，也不静默丢弃。
    std::vector<std::string> skipped_empty;
    for (const char *optional_name : { "crash-tail.jsonl", "lastwords.txt", "context.json" }) {
        const std::string source = std::string("crash/") + optional_name;
        const long size = file_size(source);
        if (size < 0) {
            continue; // 不存在：本轮没有崩溃上下文，正常
        }
        if (size == 0) {
            skipped_empty.push_back(optional_name);
            continue;
        }
        add_copy(source, optional_name);
    }

    const char *bundle_status = files.empty() ? (errors.empty() ? "missing" : "error")
                                              : (errors.empty() ? "complete" : "partial");
    // manifest：状态与采集错误必须显式呈现，不能静默漏文件。
    std::string manifest_text;
    {
        dva::json::Writer writer(manifest_text);
        writer.begin_object();
        writer.key("bundle_version");
        writer.value(2LL);
        writer.key("status");
        writer.value(bundle_status);
        writer.key("session");
        writer.value(session);
        writer.key("build_id");
        writer.value(dva::platform::build_id());
        writer.key("dva_version");
        writer.value(dva::platform::version());
#if defined(DVA_OS_WINDOWS)
        writer.key("platform");
        writer.value("windows");
#else
        writer.key("platform");
        writer.value("linux");
#endif
        writer.key("files");
        writer.begin_array();
        for (const std::string &name : files)
            writer.value(name);
        writer.end_array();
        writer.key("errors");
        writer.begin_array();
        for (const std::string &error : errors)
            writer.value(error);
        writer.end_array();
        // 0 字节的可选附件：不存在于包里，但也从未被静默处理掉。
        writer.key("skipped_empty");
        writer.begin_array();
        for (const std::string &name : skipped_empty)
            writer.value(name);
        writer.end_array();
        writer.end_object();
    }
    const std::string manifest = out + "/manifest.json";
    FILE *mf = std::fopen(manifest.c_str(), "wb");
    if (mf == nullptr) {
        std::printf("%s\n", "diag: cannot write manifest.json");
        return 1;
    }
    std::fwrite(manifest_text.data(), 1, manifest_text.size(), mf);
    std::fputc('\n', mf);
    std::fclose(mf);

    std::printf("bundle: %s (status=%s, %zu file(s), %zu error(s), %zu empty-skipped, build %s)\n",
                out.c_str(), bundle_status, files.size(), errors.size(), skipped_empty.size(),
                dva::platform::build_id());
    return (std::strcmp(bundle_status, "complete") == 0
            || std::strcmp(bundle_status, "partial") == 0)
            ? 0
            : 1;
}

int run(int argc, char **argv)
{
    if (argc < 2 || std::strcmp(argv[1], "diag") != 0) {
        print_usage();
        return 2;
    }
    if (argc < 3) {
        print_usage();
        return 2;
    }
    if (std::strcmp(argv[2], "tail") == 0) {
        return cmd_tail(argc - 3, argv + 3);
    }
    if (std::strcmp(argv[2], "bundle") == 0) {
        return cmd_bundle(argc - 3, argv + 3);
    }
    print_usage();
    return 2;
}

} // namespace

int main(int argc, char **argv)
{
    try {
        return run(argc, argv);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "%s\n", "[FATAL] 未预期的异常：");
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    } catch (...) {
        std::fprintf(stderr, "%s\n", "[FATAL] 未识别的异常");
        return 1;
    }
}
