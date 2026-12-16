// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// SDK 运行时加载的实现（P3-S3）。
//
// 平台差异只在本文件出现：
//   Windows —— LoadLibraryW（宽字符，避免 ANSI 代码页把中文路径搞坏）
//   Linux   —— dlopen(RTLD_NOW | RTLD_LOCAL)
//
// RTLD_LOCAL 是刻意的：SDK 的符号不该污染其它插件的解析空间。

#include "sdk_binding.h"

#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <dlfcn.h>
#  include <unistd.h>
#endif

namespace dva {
namespace io_dxd {
namespace sdk {
namespace {

#if defined(_WIN32)
constexpr const char *kLibName = "DWDataReaderLib64.dll";
#else
constexpr const char *kLibName = "DWDataReaderLib64.so";
#endif

/// 把 UTF-8 转成 Windows 宽字符。Linux 侧不用。
#if defined(_WIN32)
std::wstring to_wide(const std::string &utf8)
{
    if (utf8.empty())
    {
        return std::wstring();
    }
    const int need = ::MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(),
                                           static_cast<int>(utf8.size()), nullptr, 0);
    if (need <= 0)
    {
        return std::wstring();
    }
    std::wstring out(static_cast<std::size_t>(need), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), &out[0], need);
    return out;
}
#endif

std::string exe_dir()
{
#if defined(_WIN32)
    wchar_t buf[MAX_PATH] = { 0 };
    const DWORD n = ::GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH)
    {
        return std::string();
    }
    std::wstring w(buf, n);
    const std::size_t pos = w.find_last_of(L"\\/");
    if (pos == std::wstring::npos)
    {
        return std::string();
    }
    w.resize(pos);
    // 转回 UTF-8（只用于拼路径，最终仍走宽字符加载）
    const int need = ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                                           nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(need), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), &out[0], need, nullptr,
                          nullptr);
    return out;
#else
    char buf[4096] = { 0 };
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0)
    {
        return std::string();
    }
    std::string p(buf, static_cast<std::size_t>(n));
    const std::size_t pos = p.find_last_of('/');
    return (pos == std::string::npos) ? std::string() : p.substr(0, pos);
#endif
}

void *open_library(const std::string &path, std::string *why)
{
#if defined(_WIN32)
    const std::wstring w = to_wide(path);
    HMODULE h = ::LoadLibraryW(w.c_str());
    if (h == nullptr)
    {
        const DWORD err = ::GetLastError();
        if (why != nullptr)
        {
            *why = "LoadLibraryW 失败，GetLastError=" + std::to_string(err);
        }
    }
    return reinterpret_cast<void *>(h);
#else
    void *h = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (h == nullptr)
    {
        const char *e = ::dlerror();
        if (why != nullptr)
        {
            *why = std::string("dlopen 失败：") + (e != nullptr ? e : "未知");
        }
    }
    return h;
#endif
}

void *resolve(void *module, const char *name)
{
#if defined(_WIN32)
    return reinterpret_cast<void *>(
            ::GetProcAddress(reinterpret_cast<HMODULE>(module), name));
#else
    return ::dlsym(module, name);
#endif
}

std::string join_path(const std::string &dir, const char *name)
{
    if (dir.empty())
    {
        return std::string(name);
    }
    const char sep =
#if defined(_WIN32)
            '\\';
#else
            '/';
#endif
    if (dir.back() == '\\' || dir.back() == '/')
    {
        return dir + name;
    }
    return dir + sep + name;
}

/// 加载结果缓存：load() 是幂等的，失败也缓存（避免每次 op 都重试一遍）。
struct cache_t
{
    std::once_flag once;
    load_result result;
};

cache_t &cache()
{
    static cache_t c;
    return c;
}

} // namespace

api &instance()
{
    static api a;
    return a;
}

bool version_at_least(const std::string &have, int major, int minor, int patch)
{
    int h[3] = { 0, 0, 0 };
    if (std::sscanf(have.c_str(), "%d.%d.%d", &h[0], &h[1], &h[2]) != 3)
    {
        return false;
    }
    const int want[3] = { major, minor, patch };
    for (int i = 0; i < 3; ++i)
    {
        if (h[i] != want[i])
        {
            return h[i] > want[i];
        }
    }
    return true;
}

load_result load()
{
    cache_t &c = cache();
    std::call_once(c.once, [&c]() {
        load_result r;
        api &a = instance();

        std::vector<std::string> tries;
        if (const char *env = std::getenv("DVA_DXD_SDK_PATH"))
        {
            tries.emplace_back(env); // 完整路径优先
        }
        const std::string exe = exe_dir();
        if (!exe.empty())
        {
            tries.push_back(join_path(exe, kLibName));
        }
        // 系统搜索路径兜底：直接给库名，交给加载器自己找
        tries.emplace_back(kLibName);

        std::string last_why;
        for (const auto &p : tries)
        {
            std::string why;
            void *h = open_library(p, &why);
            if (h == nullptr)
            {
                last_why = why;
                continue;
            }
            a.module = h;
            a.get_version_ex = reinterpret_cast<decltype(a.get_version_ex)>(
                    resolve(h, "DWGetVersionEx"));
            a.init = reinterpret_cast<decltype(a.init)>(resolve(h, "DWInit"));
            a.deinit = reinterpret_cast<decltype(a.deinit)>(resolve(h, "DWDeInit"));
            a.add_reader = reinterpret_cast<decltype(a.add_reader)>(resolve(h, "DWAddReader"));
            a.get_num_readers = reinterpret_cast<decltype(a.get_num_readers)>(
                    resolve(h, "DWGetNumReaders"));
            a.set_active_reader = reinterpret_cast<decltype(a.set_active_reader)>(
                    resolve(h, "DWSetActiveReader"));
            a.open_data_file = reinterpret_cast<decltype(a.open_data_file)>(
                    resolve(h, "DWOpenDataFile"));
            a.close_data_file = reinterpret_cast<decltype(a.close_data_file)>(
                    resolve(h, "DWCloseDataFile"));
            a.get_channel_list_count = reinterpret_cast<decltype(a.get_channel_list_count)>(
                    resolve(h, "DWGetChannelListCount"));
            a.get_channel_list = reinterpret_cast<decltype(a.get_channel_list)>(
                    resolve(h, "DWGetChannelList"));
            a.get_channel_props = reinterpret_cast<decltype(a.get_channel_props)>(
                    resolve(h, "DWGetChannelProps"));
            a.get_scaled_samples_count = reinterpret_cast<decltype(a.get_scaled_samples_count)>(
                    resolve(h, "DWGetScaledSamplesCount"));
            a.get_scaled_samples = reinterpret_cast<decltype(a.get_scaled_samples)>(
                    resolve(h, "DWGetScaledSamples"));

            // 符号完整性：缺一个就整体失败（ADR-0007 的"加载后自检"）
            const bool complete = a.init != nullptr && a.deinit != nullptr
                    && a.add_reader != nullptr && a.get_num_readers != nullptr
                    && a.set_active_reader != nullptr && a.open_data_file != nullptr
                    && a.close_data_file != nullptr && a.get_channel_list_count != nullptr
                    && a.get_channel_list != nullptr && a.get_channel_props != nullptr
                    && a.get_scaled_samples_count != nullptr && a.get_scaled_samples != nullptr;
            if (!complete)
            {
                last_why = "缺少预期导出符号（SDK 版本不匹配？）";
                a = api{};
                continue;
            }

            // **必须 DWInit**：SDK 的 reader 管理（DWAddReader）在未初始化时
            // 会失败。v1 漏了这一步，现象是"第一次 open 就报已达上限"。
            if (a.init() != DWSTAT_OK)
            {
                last_why = "DWInit 失败（SDK 初始化失败）";
                a = api{};
                continue;
            }

            r.ok = true;
            r.path = p;
            if (a.get_version_ex != nullptr)
            {
                std::int32_t maj = 0, min = 0, pat = 0;
                if (a.get_version_ex(&maj, &min, &pat) == DWSTAT_OK)
                {
                    r.version = std::to_string(maj) + "." + std::to_string(min) + "."
                            + std::to_string(pat);
                }
            }
            if (r.version.empty())
            {
                r.version = "unknown";
            }
            if (!version_at_least(r.version, 5, 0, 8))
            {
                // 版本过旧：不尝试降级使用（4.2 与 5.0.8 解析一致，但旧版缺少
                // 若干行为保证，且我们的 rc=10 结论是在 5.0.8 上测的）
                r.ok = false;
                r.reason = "Dewesoft 运行时版本 " + r.version + " 过旧，需要 >= 5.0.8";
                a = api{};
                continue;
            }
            break;
        }

        if (!r.ok && r.reason.empty())
        {
            r.reason = "未找到 Dewesoft 运行时（" + std::string(kLibName) + "）";
            if (!last_why.empty())
            {
                r.reason += "：" + last_why;
            }
        }
        c.result = r;
    });
    return c.result;
}

} // namespace sdk
} // namespace io_dxd
} // namespace dva
