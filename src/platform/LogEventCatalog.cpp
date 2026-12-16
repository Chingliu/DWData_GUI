// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 事件目录加载实现。设计说明见头文件。

#include "dva/platform/LogEventCatalog.h"

#include "dva/json/Json.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <system_error>

#if defined(DVA_OS_WINDOWS)
#  include <windows.h>
#else
#  include <unistd.h>
#endif

namespace dva {
namespace log {
namespace {

namespace fs = std::filesystem;

const char kRelative[] = "ops/log-events.json";

/// 当前可执行文件所在目录；拿不到返回空。
///
/// 和 `Process.cpp` 一样各写一份而**不抽公共函数**：那边的 `sibling_executable()`
/// 找的是"同目录的某个可执行文件"，语义与这里不同，合并只会让两边都变难懂。
fs::path self_dir()
{
#if defined(DVA_OS_WINDOWS)
    char self[MAX_PATH] = {};
    const DWORD n = ::GetModuleFileNameA(nullptr, self, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        return {};
    }
    return fs::path(std::string(self, n)).parent_path();
#else
    char self[4096] = {};
    const ssize_t n = ::readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n <= 0) {
        return {};
    }
    return fs::path(std::string(self, static_cast<std::size_t>(n))).parent_path();
#endif
}

bool is_file(const fs::path &p)
{
    std::error_code ec;
    return fs::is_regular_file(p, ec);
}

/// 依次试候选；返回第一个存在的绝对路径，都不存在返回空。
///
/// 「往上 4 级」覆盖的是本仓的构建布局（`build/<tree>/bin/<cfg>/dva.exe` →
/// 仓库根），不是通用搜索：**只在固定的几层里找**，不做无限上溯。
fs::path resolve_default()
{
    std::error_code ec;
    const fs::path cwd_candidate = fs::current_path(ec) / kRelative;
    if (!ec && is_file(cwd_candidate)) {
        return fs::absolute(cwd_candidate, ec);
    }
    fs::path dir = self_dir();
    for (int up = 0; up <= 4 && !dir.empty(); ++up) {
        const fs::path candidate = dir / kRelative;
        if (is_file(candidate)) {
            return fs::absolute(candidate, ec);
        }
        if (!dir.has_parent_path() || dir.parent_path() == dir) {
            break;
        }
        dir = dir.parent_path();
    }
    return {};
}

bool read_file(const fs::path &path, std::string *out, std::string *error)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        *error = "无法打开 " + path.string();
        return false;
    }
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (text.empty()) {
        *error = "文件为空：" + path.string();
        return false;
    }
    *out = std::move(text);
    return true;
}

} // namespace

EventCatalog load_event_catalog(const std::string &explicit_path)
{
    EventCatalog catalog;

    fs::path path;
    if (!explicit_path.empty()) {
        path = fs::path(explicit_path);
        if (!is_file(path)) {
            catalog.error = "未找到事件目录 " + explicit_path;
            return catalog;
        }
    } else {
        path = resolve_default();
        if (path.empty()) {
            catalog.error = std::string("未找到事件目录 ") + kRelative;
            return catalog;
        }
    }

    std::string text;
    std::string read_error;
    if (!read_file(path, &text, &read_error)) {
        catalog.error = read_error;
        return catalog;
    }

    json::Document doc;
    json::ParseError parse_error;
    if (!doc.parse(text, &parse_error)) {
        catalog.error = "事件目录解析失败：" + parse_error.message;
        return catalog;
    }

    const json::Value events = doc.root().member("events");
    if (!events.is_array()) {
        catalog.error = "事件目录缺少 events 数组";
        return catalog;
    }

    for (std::size_t i = 0; i < events.size(); ++i) {
        const json::Value item = events.at(i);
        if (!item.is_object()) {
            continue;
        }
        EventEntry entry;
        entry.event = std::string(item.member("event").string(""));
        entry.category = std::string(item.member("category").string(""));
        entry.channel = std::string(item.member("channel").string(""));
        if (entry.event.empty()) {
            continue; // 没有 event 名的条目对下拉没有意义，跳过而不是塞个空项
        }
        catalog.entries.push_back(std::move(entry));
    }

    std::sort(catalog.entries.begin(), catalog.entries.end(),
              [](const EventEntry &a, const EventEntry &b) { return a.event < b.event; });
    if (catalog.entries.empty()) {
        catalog.error = "事件目录为空";
    }
    return catalog;
}

} // namespace log
} // namespace dva
