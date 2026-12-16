// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// LogReader 实现（LOG-DESIGN §7.2 / §6.2.1）。
//
// 读取只用标准库 + `dva::json`：不引 spdlog、不引 Qt、不做文件发现之外的策略。

#include "dva/platform/LogReader.h"

#include "dva/json/Json.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <set>

#if defined(DVA_OS_WINDOWS)
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#else
#  include <dirent.h>
#  include <sys/stat.h>
#  include <sys/types.h>
#endif

namespace dva {
namespace log {
namespace reader {
namespace {

bool equals_ci(const std::string &a, const char *b)
{
    if (b == nullptr) {
        return false;
    }
    const std::size_t n = std::strlen(b);
    if (a.size() != n) {
        return false;
    }
    for (std::size_t i = 0; i < n; ++i) {
        const unsigned char ca = static_cast<unsigned char>(a[i]);
        const unsigned char cb = static_cast<unsigned char>(b[i]);
        const unsigned char la =
                (ca >= 'A' && ca <= 'Z') ? static_cast<unsigned char>(ca + 32) : ca;
        const unsigned char lb =
                (cb >= 'A' && cb <= 'Z') ? static_cast<unsigned char>(cb + 32) : cb;
        if (la != lb) {
            return false;
        }
    }
    return true;
}

bool contains_ci(const std::string &haystack, const std::string &needle)
{
    if (needle.empty()) {
        return true;
    }
    const std::size_t n = needle.size();
    if (haystack.size() < n) {
        return false;
    }
    for (std::size_t i = 0; i + n <= haystack.size(); ++i) {
        std::size_t j = 0;
        while (j < n) {
            const unsigned char a = static_cast<unsigned char>(haystack[i + j]);
            const unsigned char b = static_cast<unsigned char>(needle[j]);
            const unsigned char la =
                    (a >= 'A' && a <= 'Z') ? static_cast<unsigned char>(a + 32) : a;
            const unsigned char lb =
                    (b >= 'A' && b <= 'Z') ? static_cast<unsigned char>(b + 32) : b;
            if (la != lb) {
                break;
            }
            ++j;
        }
        if (j == n) {
            return true;
        }
    }
    return false;
}

bool is_log_file_name(const std::string &name)
{
    // 仅接受 dva.log 与 dva.log.<正整数>；避免把 dva.log.bak / dva.logger
    // 等同目录中的旁路文件误纳入诊断查询。
    static const std::string base = "dva.log";
    if (name == base)
        return true;
    if (name.size() <= base.size() + 1 || name.compare(0, base.size(), base) != 0
        || name[base.size()] != '.') {
        return false;
    }
    for (std::size_t i = base.size() + 1; i < name.size(); ++i) {
        if (name[i] < '0' || name[i] > '9')
            return false;
    }
    return true;
}

std::string join_path(const std::string &dir, const std::string &name)
{
#if defined(DVA_OS_WINDOWS)
    return dir + "\\" + name;
#else
    return dir + "/" + name;
#endif
}

bool file_identity(const std::string &path, std::uint64_t *device, std::uint64_t *id)
{
    if (device == nullptr || id == nullptr)
        return false;
#if defined(DVA_OS_WINDOWS)
    HANDLE file = ::CreateFileA(path.c_str(), FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    BY_HANDLE_FILE_INFORMATION info{};
    const BOOL ok = ::GetFileInformationByHandle(file, &info);
    ::CloseHandle(file);
    if (!ok)
        return false;
    *device = info.dwVolumeSerialNumber;
    *id = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
    return true;
#else
    struct stat info
    {
    };
    if (::stat(path.c_str(), &info) != 0)
        return false;
    *device = static_cast<std::uint64_t>(info.st_dev);
    *id = static_cast<std::uint64_t>(info.st_ino);
    return true;
#endif
}

bool is_directory(const std::string &path)
{
#if defined(DVA_OS_WINDOWS)
    const DWORD attr = ::GetFileAttributesA(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
#else
    struct stat st
    {
    };
    return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

std::vector<std::string> list_entries(const std::string &dir)
{
    std::vector<std::string> names;
#if defined(DVA_OS_WINDOWS)
    const std::string pattern = dir + "\\*";
    WIN32_FIND_DATAA data;
    HANDLE h = ::FindFirstFileA(pattern.c_str(), &data);
    if (h == INVALID_HANDLE_VALUE) {
        return names;
    }
    do {
        const std::string name = data.cFileName;
        if (name != "." && name != "..") {
            names.push_back(name);
        }
    } while (::FindNextFileA(h, &data));
    ::FindClose(h);
#else
    DIR *d = ::opendir(dir.c_str());
    if (d == nullptr) {
        return names;
    }
    while (dirent *entry = ::readdir(d)) {
        const std::string name = entry->d_name;
        if (name != "." && name != "..") {
            names.push_back(name);
        }
    }
    ::closedir(d);
#endif
    std::sort(names.begin(), names.end());
    return names;
}

bool level_matches(const Filter &filter, Level level)
{
    if (filter.any_level) {
        return true;
    }
    return std::find(filter.levels.begin(), filter.levels.end(), level) != filter.levels.end();
}

bool channel_matches(const Filter &filter, Channel ch)
{
    if (filter.any_channel) {
        return true;
    }
    return std::find(filter.channels.begin(), filter.channels.end(), ch) != filter.channels.end();
}

bool string_in(const std::vector<std::string> &set, const std::string &value)
{
    if (set.empty()) {
        return true;
    }
    return std::find(set.begin(), set.end(), value) != set.end();
}

bool matches(const Filter &filter, const Record &r)
{
    if (r.parse_error) {
        return false; // 解析失败的记录由调用方按 include_parse_errors 单独处理
    }
    if (!level_matches(filter, r.level) || !channel_matches(filter, r.channel)) {
        return false;
    }
    if (!string_in(filter.categories, r.category)) {
        return false;
    }
    if (!string_in(filter.sessions, r.session)) {
        return false;
    }
    if (!string_in(filter.events, r.event)) {
        return false;
    }
    if (!string_in(filter.tasks, r.task)) {
        return false;
    }
    if (!string_in(filter.modules, r.module_name)) {
        return false;
    }
    if (!string_in(filter.span_ids, r.span_id)) {
        return false;
    }
    if (!contains_ci(r.message, filter.text)) {
        return false;
    }
    // ISO-8601 UTC 毫秒时间戳按字典序与时间序一致；上下界均为闭区间。
    if (!filter.time_from.empty() && r.timestamp < filter.time_from)
        return false;
    if (!filter.time_to.empty() && r.timestamp > filter.time_to)
        return false;
    return true;
}

/// facet 统计用的计数表：value → count。
using Counts = std::map<std::string, std::uint64_t>;

void bump(Counts *counts, const std::string &value)
{
    ++(*counts)[value];
}

/// 计数表 → 按 count 降序、value 升序排好的维度候选，截断到 `cap`。
FacetDim to_dim(const Counts &counts, std::size_t cap)
{
    FacetDim dim;
    std::vector<Facet> all;
    all.reserve(counts.size());
    for (const auto &kv : counts) {
        all.push_back(Facet{ kv.first, kv.second });
    }
    std::sort(all.begin(), all.end(), [](const Facet &a, const Facet &b) {
        if (a.count != b.count) {
            return a.count > b.count;
        }
        return a.value < b.value;
    });
    if (all.size() > cap) {
        dim.dropped = static_cast<std::uint64_t>(all.size() - cap);
        all.resize(cap);
    }
    dim.values = std::move(all);
    return dim;
}

/// 去掉 `filter` 里某个维度的约束，用于"统计某一维度时不把自己筛掉"。
/// 只拷一份改一个字段，避免调用方为了统计再手搓一个 Filter。
Filter without(Filter filter, int dim)
{
    switch (dim) {
    case 0:
        filter.sessions.clear();
        break;
    case 1:
        filter.categories.clear();
        break;
    case 2:
        filter.events.clear();
        break;
    case 3:
        filter.tasks.clear();
        break;
    case 4:
        filter.modules.clear();
        break;
    case 5:
        filter.span_ids.clear();
        break;
    default:
        break;
    }
    return filter;
}

std::string trim_trailing_cr(std::string line)
{
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
        line.pop_back();
    }
    return line;
}

} // namespace

const char *level_name(Level lv) noexcept
{
    switch (lv) {
    case Level::trace:
        return "trace";
    case Level::debug:
        return "debug";
    case Level::info:
        return "info";
    case Level::warn:
        return "warn";
    case Level::error:
        return "error";
    case Level::critical:
        return "critical";
    }
    return "info";
}

const char *channel_name(Channel ch) noexcept
{
    return (ch == Channel::diag) ? "diag" : "log";
}

Level level_from_name(const std::string &name, bool *ok) noexcept
{
    if (ok != nullptr) {
        *ok = true;
    }
    if (equals_ci(name, "trace")) {
        return Level::trace;
    }
    if (equals_ci(name, "debug")) {
        return Level::debug;
    }
    if (equals_ci(name, "info")) {
        return Level::info;
    }
    if (equals_ci(name, "warn")) {
        return Level::warn;
    }
    if (equals_ci(name, "error")) {
        return Level::error;
    }
    if (equals_ci(name, "critical")) {
        return Level::critical;
    }
    if (ok != nullptr) {
        *ok = false;
    }
    return Level::info;
}

bool parse_line(const std::string &line, Record *record)
{
    if (record == nullptr) {
        return false;
    }
    *record = Record();
    const std::string text = trim_trailing_cr(line);
    if (text.empty()) {
        return false;
    }

    json::Document doc;
    json::ParseError err;
    if (!doc.parse(text, &err)) {
        record->parse_error = true;
        record->raw_line = text;
        record->error = "JSON 解析失败：" + err.message;
        return true;
    }
    const json::Value root = doc.root();
    if (!root.is_object()) {
        record->parse_error = true;
        record->raw_line = text;
        record->error = "不是 JSON 对象";
        return true;
    }

    // schema_version：缺失 = v1 历史行（§6.2.1）。
    if (root.has("schema_version")) {
        const json::Value v = root.member("schema_version");
        if (v.kind() != json::Kind::number) {
            record->parse_error = true;
            record->raw_line = text;
            record->error = "schema_version 不是整数";
            return true;
        }
        record->schema_version = static_cast<int>(v.integer(0));
        if (record->schema_version != 2) {
            record->parse_error = true;
            record->raw_line = text;
            record->error = "未知 schema 版本 v" + std::to_string(record->schema_version);
            return true;
        }
    } else {
        record->schema_version = 0; // v1
    }

    const std::string lvl(root.member("lvl").string("info"));
    bool lvl_ok = true;
    record->level = level_from_name(lvl, &lvl_ok);
    if (!lvl_ok) {
        record->parse_error = true;
        record->raw_line = text;
        record->error = "未知级别：" + lvl;
        return true;
    }

    record->category = std::string(root.member("cat").string(""));
    if (record->schema_version == 2 && root.has("channel")) {
        record->channel = equals_ci(std::string(root.member("channel").string("log")), "diag")
                ? Channel::diag
                : Channel::log;
    } else {
        // v1 行（或没有 channel 字段）：由 cat 推导（§3.2 规则 2）。
        record->channel = equals_ci(record->category, "diag") ? Channel::diag : Channel::log;
    }

    record->timestamp = std::string(root.member("ts").string(""));
    record->proc = std::string(root.member("proc").string(""));
    record->pid = root.member("pid").integer(0);
    record->tid = root.member("tid").integer(0);
    record->seq = root.member("seq").integer(0);
    if (record->seq == 0 && root.has("kv") && root.member("kv").is_object()) {
        record->seq = root.member("kv").member("seq").integer(0); // v1 compatibility
    }
    record->session = std::string(root.member("session").string(""));
    record->task = std::string(root.member("task").string(""));
    record->module_name = std::string(root.member("module").string(""));
    record->op = std::string(root.member("op").string(""));
    record->run_id = std::string(root.member("run_id").string(""));
    record->span_id = std::string(root.member("span_id").string(""));
    record->event = std::string(root.member("event").string(""));
    record->message = std::string(root.member("msg").string(""));

    if (root.has("kv") && root.member("kv").is_object()) {
        // 详情面板用的 kv：按 "k=v; " 拼成文本即可（不做完整 JSON 回写，
        // 避免为了展示再引入一次序列化；kv 的值已在写入时脱敏）。
        const json::Value kv = root.member("kv");
        std::string joined;
        for (std::size_t i = 0; i < kv.size(); ++i) {
            const std::string key(kv.key_at(i));
            const json::Value value = kv.member_at(i);
            if (!joined.empty()) {
                joined += "; ";
            }
            joined += key;
            joined += '=';
            switch (value.kind()) {
            case json::Kind::number:
                joined += std::to_string(value.number());
                break;
            case json::Kind::boolean:
                joined += value.boolean() ? "true" : "false";
                break;
            case json::Kind::string:
                joined += std::string(value.string(""));
                break;
            default:
                joined += "(...)";
                break;
            }
        }
        record->kv_json = std::move(joined);
    }
    return true;
}

std::vector<std::string> discover_log_files(const std::string &logs_root)
{
    std::vector<std::string> files;
    if (logs_root.empty()) {
        return files;
    }
    // 两种布局都认：logs_root 下直接是 <session>/dva.log；或 logs_root 本身就是会话目录。
    if (is_directory(logs_root)) {
        const std::vector<std::string> names = list_entries(logs_root);
        bool is_session_dir = false;
        for (const std::string &name : names) {
            if (name == "dva.log") {
                is_session_dir = true;
                break;
            }
        }
        if (is_session_dir) {
            for (const std::string &name : names) {
                if (is_log_file_name(name)) {
                    files.push_back(join_path(logs_root, name));
                }
            }
        } else {
            for (const std::string &name : names) {
                const std::string child = join_path(logs_root, name);
                if (!is_directory(child)) {
                    continue;
                }
                for (const std::string &file : list_entries(child)) {
                    if (is_log_file_name(file)) {
                        files.push_back(join_path(child, file));
                    }
                }
            }
        }
    }
    std::sort(files.begin(), files.end(), [](const std::string &a, const std::string &b) {
        const std::size_t slash_a = a.find_last_of("/\\");
        const std::size_t slash_b = b.find_last_of("/\\");
        const std::string dir_a = a.substr(0, slash_a);
        const std::string dir_b = b.substr(0, slash_b);
        if (dir_a != dir_b)
            return dir_a < dir_b;
        const std::string name_a = a.substr(slash_a + 1);
        const std::string name_b = b.substr(slash_b + 1);
        const auto rotation = [](const std::string &name) -> unsigned long {
            const std::size_t dot = name.rfind('.');
            if (dot == std::string::npos || dot + 1 == name.size())
                return 0;
            char *end = nullptr;
            const unsigned long n = std::strtoul(name.c_str() + dot + 1, &end, 10);
            return (end != name.c_str() + dot + 1 && *end == '\0') ? n : 0;
        };
        return rotation(name_a) > rotation(name_b);
    });
    return files;
}

QueryResult query_file(const std::string &path, const Filter &filter)
{
    QueryResult result;
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        ++result.read_errors;
        return result;
    }
    std::string line;
    while (std::getline(in, line)) {
        Record record;
        const bool line_terminated = !in.eof();
        if (!parse_line(line, &record)) {
            continue; // 空行
        }
        record.truncated = !line_terminated;
        ++result.scanned;
        if (record.truncated)
            ++result.truncated;
        if (record.parse_error) {
            ++result.parse_errors;
            if (filter.include_parse_errors) {
                result.records.push_back(record);
            }
            continue;
        }
        if (matches(filter, record)) {
            ++result.matched;
            result.records.push_back(record);
        }
    }
    if (in.bad()) {
        ++result.read_errors;
    }
    return result;
}

QueryResult query_all(const std::string &logs_root, const Filter &filter)
{
    QueryResult total;
    for (const std::string &path : discover_log_files(logs_root)) {
        const QueryResult part = query_file(path, filter);
        total.scanned += part.scanned;
        total.matched += part.matched;
        total.truncated += part.truncated;
        total.parse_errors += part.parse_errors;
        total.read_errors += part.read_errors;
        total.records.insert(total.records.end(), part.records.begin(), part.records.end());
    }
    return total;
}

Facets scan_facets(const std::string &logs_root, const Filter &filter, std::size_t cap_per_field)
{
    Facets facets;
    // 六个维度各要一份"忽略本维度"的过滤器：一个维度被选中了，它的候选里
    // 仍然要能看到别的值（否则选完就没法再改）。
    Filter filters[6];
    for (int i = 0; i < 6; ++i) {
        filters[i] = without(filter, i);
    }
    Counts counts[6];

    const std::vector<std::string> files = discover_log_files(logs_root);
    facets.files = static_cast<std::uint64_t>(files.size());
    for (const std::string &path : files) {
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            continue;
        }
        std::string line;
        while (std::getline(in, line)) {
            Record record;
            const bool line_terminated = !in.eof();
            if (!parse_line(line, &record)) {
                continue; // 空行
            }
            ++facets.scanned;
            if (record.parse_error) {
                ++facets.parse_errors;
                continue;
            }
            (void)line_terminated; // 统计不关心 truncated：半个字段值进候选只会误导人
            if (matches(filters[0], record))
                bump(&counts[0], record.session);
            if (matches(filters[1], record))
                bump(&counts[1], record.category);
            if (matches(filters[2], record))
                bump(&counts[2], record.event);
            if (matches(filters[3], record))
                bump(&counts[3], record.task);
            if (matches(filters[4], record))
                bump(&counts[4], record.module_name);
            if (matches(filters[5], record))
                bump(&counts[5], record.span_id);
        }
    }

    facets.sessions = to_dim(counts[0], cap_per_field);
    facets.categories = to_dim(counts[1], cap_per_field);
    facets.events = to_dim(counts[2], cap_per_field);
    facets.tasks = to_dim(counts[3], cap_per_field);
    facets.modules = to_dim(counts[4], cap_per_field);
    facets.span_ids = to_dim(counts[5], cap_per_field);
    return facets;
}

QueryResult query_follow(const std::string &logs_root, Filter filter, Cursor *cursor)
{
    QueryResult total;
    if (cursor == nullptr) {
        return query_all(logs_root, filter);
    }

    const std::vector<std::string> files = discover_log_files(logs_root);
    for (const std::string &path : files) {
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            ++total.read_errors;
            continue;
        }

        FilePosition *position = nullptr;
        for (FilePosition &p : cursor->positions) {
            if (p.path == path) {
                position = &p;
                break;
            }
        }
        std::uint64_t device_id = 0;
        std::uint64_t file_id = 0;
        const bool identity_ok = file_identity(path, &device_id, &file_id);
        if (position == nullptr) {
            cursor->positions.push_back(FilePosition{ path, 0, 0, device_id, file_id });
            position = &cursor->positions.back();
        } else if (identity_ok
                   && (position->device_id != device_id || position->file_id != file_id)) {
            // dva.log 被轮转/新文件替换：同一路径不再沿用旧 byte offset。
            position->lines_read = 0;
            position->bytes_read = 0;
            position->device_id = device_id;
            position->file_id = file_id;
        }

        in.seekg(0, std::ios::end);
        const std::streamoff file_size = in.tellg();
        if (file_size >= 0 && static_cast<std::uint64_t>(file_size) < position->bytes_read) {
            position->lines_read = 0;
            position->bytes_read = 0;
        }
        in.clear();
        in.seekg(static_cast<std::streamoff>(position->bytes_read), std::ios::beg);

        std::string line;
        while (true) {
            const std::streamoff line_start = in.tellg();
            if (!std::getline(in, line)) {
                break;
            }
            const bool terminated = !in.eof();
            const std::streamoff after_line = in.tellg();
            const std::uint64_t consumed = after_line >= 0
                    ? static_cast<std::uint64_t>(after_line - line_start)
                    : static_cast<std::uint64_t>(line.size() + (terminated ? 1 : 0));

            Record record;
            if (terminated && parse_line(line, &record)) {
                ++total.scanned;
                if (record.parse_error) {
                    ++total.parse_errors;
                    if (filter.include_parse_errors)
                        total.records.push_back(record);
                } else {
                    if (record.seq > 0) {
                        SessionSequence *session_seq = nullptr;
                        for (SessionSequence &s : cursor->session_sequences) {
                            if (s.session == record.session) {
                                session_seq = &s;
                                break;
                            }
                        }
                        if (session_seq == nullptr) {
                            cursor->session_sequences.push_back(
                                    SessionSequence{ record.session, 0 });
                            session_seq = &cursor->session_sequences.back();
                        }
                        if (record.seq <= session_seq->seq) {
                            // 轮转文件是旧 active log 的 rename：按 seq 跳过重复行。
                            position->bytes_read += consumed;
                            ++position->lines_read;
                            continue;
                        }
                        session_seq->seq = record.seq;
                    }
                    if (matches(filter, record)) {
                        ++total.matched;
                        total.records.push_back(record);
                    }
                }
            }
            position->bytes_read += consumed;
            ++position->lines_read;
            if (!terminated) {
                // EOF 前没有换行：回退到该行起点，等待下一轮追加完整行。
                position->bytes_read = static_cast<std::uint64_t>(line_start);
                --position->lines_read;
                break;
            }
        }
    }

    if (!cursor->positions.empty()) {
        const FilePosition &last = cursor->positions.back();
        cursor->path = last.path;
        cursor->lines_read = last.lines_read;
        cursor->bytes_read = last.bytes_read;
    }
    return total;
}

} // namespace reader
} // namespace log
} // namespace dva
