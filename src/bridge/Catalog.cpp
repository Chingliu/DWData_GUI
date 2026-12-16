// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 确定性插件发现的实现。REQ-BRG-002（覆盖链见 dva/docs/specs/REQ-BRG-002.md）。目录遍历刻意不用 <filesystem>：
// 原因是"这活只有几十行、不值得引入 C++17 里最易漂移的一块"，**不是**因为麒麟链不上
// （实测 GCC 9.3 无需 -lstdc++fs，见 PluginHost.cpp 的同类注释）。

#include "dva/bridge/Catalog.h"

#include <algorithm>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#if defined(DVA_OS_WINDOWS)
#  define WIN32_LEAN_AND_MEAN
#  define NOMINMAX
#  include <windows.h>
#else
#  include <dirent.h>
#endif

namespace dva {
namespace bridge {
namespace {

constexpr const char *kManifestSuffix = ".manifest.json";
#if defined(DVA_OS_WINDOWS)
constexpr const char *kLibrarySuffix = ".dll";
constexpr char kSep = '\\';
#else
constexpr const char *kLibrarySuffix = ".so";
constexpr char kSep = '/';
#endif

bool ends_with(const std::string &text, const char *suffix)
{
    const std::size_t length = std::char_traits<char>::length(suffix);
    return text.size() >= length && text.compare(text.size() - length, length, suffix) == 0;
}

#if defined(DVA_OS_WINDOWS)

std::vector<std::string> list_names(const std::string &directory)
{
    std::vector<std::string> names;
    const int size = MultiByteToWideChar(CP_UTF8, 0, directory.c_str(), -1, nullptr, 0);
    if (size <= 0) {
        return names;
    }
    std::wstring pattern(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, directory.c_str(), -1, pattern.data(), size);
    if (!pattern.empty() && pattern.back() == L'\0') {
        pattern.pop_back();
    }
    pattern += L"\\*.manifest.json";

    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileW(pattern.c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
        return names;
    }
    do {
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
            const int utf8_size = WideCharToMultiByte(CP_UTF8, 0, data.cFileName, -1, nullptr, 0,
                                                      nullptr, nullptr);
            if (utf8_size > 1) {
                std::string name(static_cast<std::size_t>(utf8_size - 1), '\0');
                WideCharToMultiByte(CP_UTF8, 0, data.cFileName, -1, name.data(), utf8_size, nullptr,
                                    nullptr);
                names.push_back(name);
            }
        }
    } while (FindNextFileW(find, &data));
    FindClose(find);
    return names;
}

#else

std::vector<std::string> list_names(const std::string &directory)
{
    std::vector<std::string> names;
    DIR *dir = opendir(directory.c_str());
    if (dir == nullptr) {
        return names;
    }
    const dirent *entry = readdir(dir); // NOLINT(concurrency-mt-unsafe)
    while (entry != nullptr) {
        const std::string name = entry->d_name;
        if (ends_with(name, kManifestSuffix)) {
            names.push_back(name);
        }
        entry = readdir(dir); // NOLINT(concurrency-mt-unsafe)
    }
    closedir(dir);
    return names;
}

#endif

bool file_exists(const std::string &path)
{
    std::FILE *file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
        return false;
    }
    std::fclose(file);
    return true;
}

catalog_entry make_rejected(const std::string &manifest_path, manifest_error code,
                            const std::string &field, const std::string &message)
{
    catalog_entry entry;
    entry.manifest_path = manifest_path;
    entry.code = code;
    entry.field = field;
    entry.message = message;
    return entry;
}

// 处理一条 manifest：解析 → 路径检查 → 库文件存在 → 环境/ABI 校验。
catalog_entry process_manifest(const std::string &manifest_path, const host_env &env)
{
    catalog_entry entry;
    entry.manifest_path = manifest_path;

    manifest_result parsed = load_manifest(manifest_path);
    if (!parsed.ok) {
        entry.code = parsed.code;
        entry.field = parsed.field;
        entry.message = parsed.message;
        return entry;
    }

    // 库文件按部署约定推导：`X.manifest.json` ↔ `X.dll` / `X.so`。
    const std::string library = library_path_for_manifest(manifest_path);
    entry.library_path = library;
    entry.decl = parsed.value;
    entry.decl.library_path = library;

    if (!file_exists(library)) {
        entry.code = manifest_error::file_missing;
        entry.field = "library";
        entry.message =
                "Manifest 声明的库文件不存在（按约定应为同名 " + std::string(kLibrarySuffix) + "）";
        return entry;
    }

    manifest_result validated = validate_manifest(parsed.value, env);
    if (!validated.ok) {
        entry.code = validated.code;
        entry.field = validated.field;
        entry.message = validated.message;
        return entry;
    }
    entry.code = manifest_error::none;
    return entry;
}

std::string sort_key(const catalog_entry &entry)
{
    // 解析失败时没有 id：用 manifest 路径兜底，保证排序仍然确定。
    return entry.decl.id.empty() ? entry.manifest_path : entry.decl.id;
}

} // namespace

const catalog_entry *catalog::find(const std::string &id) const
{
    const catalog_entry *found = nullptr;
    for (const catalog_entry &entry : entries) {
        if (!entry.accepted() || entry.decl.id != id) {
            continue;
        }
        if (found != nullptr) {
            return nullptr; // 理论上不会发生：重复 ID 已被标成 rejected
        }
        found = &entry;
    }
    return found;
}

catalog build_catalog(const catalog_options &options)
{
    catalog result;

    for (const std::string &raw_root : options.roots) {
        const std::string root = resolve_real_path(normalize_path(raw_root));
        std::vector<std::string> names = list_names(root);
        // 目录枚举顺序不是契约：先按名字排序，后续所有处理都基于有序序列。
        std::sort(names.begin(), names.end());
        for (const std::string &name : names) {
            std::string path = root;
            path += kSep;
            path += name;
            if (!options.allow_outside_roots && !path_within(root, path)) {
                result.entries.push_back(
                        make_rejected(path, manifest_error::path_rejected, "",
                                      "Manifest 路径越出允许的根目录（符号链接或路径穿越）"));
                continue;
            }
            result.entries.push_back(process_manifest(normalize_path(path), options.env));
        }
    }

    for (const std::string &raw_path : options.extra_manifests) {
        const std::string path = resolve_real_path(normalize_path(raw_path));
        if (!options.allow_outside_roots) {
            bool inside = false;
            for (const std::string &raw_root : options.roots) {
                const std::string root = resolve_real_path(normalize_path(raw_root));
                if (path_within(root, path)) {
                    inside = true;
                    break;
                }
            }
            if (!inside) {
                result.entries.push_back(
                        make_rejected(path, manifest_error::path_rejected, "",
                                      "显式指定的 Manifest 不在任何允许的根目录内"));
                continue;
            }
        }
        result.entries.push_back(process_manifest(path, options.env));
    }

    std::stable_sort(result.entries.begin(), result.entries.end(),
                     [](const catalog_entry &lhs, const catalog_entry &rhs) {
                         const std::string lhs_key = sort_key(lhs);
                         const std::string rhs_key = sort_key(rhs);
                         if (lhs_key != rhs_key) {
                             return lhs_key < rhs_key;
                         }
                         if (lhs.decl.version != rhs.decl.version) {
                             return lhs.decl.version < rhs.decl.version;
                         }
                         return lhs.manifest_path < rhs.manifest_path;
                     });

    // 重复 ID：默认策略是**拒绝歧义**，不按目录顺序选一个。
    std::map<std::string, std::vector<std::size_t>> by_id;
    for (std::size_t i = 0; i < result.entries.size(); ++i) {
        const catalog_entry &entry = result.entries[i];
        if (entry.code == manifest_error::none && !entry.decl.id.empty()) {
            by_id[entry.decl.id].push_back(i);
        }
    }
    for (const auto &pair : by_id) {
        if (pair.second.size() < 2u) {
            continue;
        }
        std::string paths;
        for (const std::size_t index : pair.second) {
            if (!paths.empty()) {
                paths += "、";
            }
            paths += result.entries[index].manifest_path;
        }
        for (const std::size_t index : pair.second) {
            result.entries[index].duplicate = true;
            result.entries[index].code = manifest_error::duplicate_id;
            result.entries[index].field = "id";
            result.entries[index].message = "插件 ID \"" + pair.first + "\" 出现 "
                    + std::to_string(pair.second.size()) + " 次（" + paths
                    + "）；默认拒绝歧义，不按目录顺序选择";
        }
    }

    for (const catalog_entry &entry : result.entries) {
        if (entry.accepted()) {
            ++result.accepted_count;
        } else {
            ++result.rejected_count;
        }
    }
    return result;
}

} // namespace bridge
} // namespace dva
