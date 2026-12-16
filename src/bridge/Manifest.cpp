// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// Manifest v0 的解析与静态校验实现。REQ-BRG-002（覆盖链见 dva/docs/specs/REQ-BRG-002.md）。
//
// 解析走 `dva::json` facade（ADR-0008 / 宪法 C-25：全仓只有一个 JSON 实现）。
// 2026-10-26 之前这里是约 350 行手写解析器，理由（ADR-0004"不为元数据校验引入新依赖"）
// 在 nlohmann 落地后已经不成立；迁移时逐条核对了语义等价，见下面 load_json 的注释。
//
// 语义边界（由 facade 保证，写在这里便于对照）：
//   - **重复键直接判错**，不做"后者覆盖"——静默覆盖会让"文件里明明写着 platform=linux"
//     变成一句无法复现的辩词；
//   - 深度上限 32，防止构造深嵌套把栈打穿；
//   - 数字按 double 读（Manifest 里只有小整数），不做 bigint。

#include "dva/bridge/Manifest.h"

#include "dva/json/Json.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#if defined(DVA_OS_WINDOWS)
#  define WIN32_LEAN_AND_MEAN
#  define NOMINMAX
#  include <windows.h>
#else
#  include <limits.h>
#  include <stdlib.h>
#  include <unistd.h>
#endif

namespace dva {
namespace bridge {
namespace {

// ---------------------------------------------------------------- 极简 JSON

constexpr int kMaxDepth = 32;

struct json_value
{
    enum class kind { null_value, boolean, number, string, array, object } type = kind::null_value;
    bool boolean = false;
    double number = 0.0;
    std::string text;
    std::vector<json_value> items;
    std::vector<std::pair<std::string, json_value>> members;

    const json_value *find(const char *key) const
    {
        for (const auto &member : members) {
            if (member.first == key) {
                return &member.second;
            }
        }
        return nullptr;
    }
};

// ---------------------------------------------------------------- JSON → json_value
//
// 2026-10-26（T-ENG-052 / S8b）：这里原来有约 350 行手写递归下降解析器，
// 理由是"不为元数据校验引入新依赖"（ADR-0004）。ADR-0008 之后那个理由消失了——
// 项目已经有 `dva::json`（nlohmann facade），且宪法 C-25 规定**全仓只允许一个 JSON 实现**。
//
// 两份实现并存的真实代价不是代码行数，而是**两套错误语义**：同一个坏文件
// 在两个入口可能得到两种结论。迁移前逐条核对过 `dva::json` 是否覆盖原来刻意做的三件事：
//   * 重复键判错（MANIFEST-SCHEMA-V0 §3.2）→ facade 的 `duplicate_guard` 已有；
//   * 嵌套深度上限 32 → facade 的 `depth_ok` 已有（同一个常量）；
//   * BOM 剥离 → facade 的 `strip_bom` 已有。
// 所以这次是"换实现、不换语义"，`json_value` 保留是因为消费方（校验代码）都在用它。
bool json_to_value(const json::Value &node, json_value *out)
{
    switch (node.kind()) {
    case json::Kind::null_value:
        out->type = json_value::kind::null_value;
        return true;
    case json::Kind::boolean:
        out->type = json_value::kind::boolean;
        out->boolean = node.boolean();
        return true;
    case json::Kind::number:
        out->type = json_value::kind::number;
        out->number = node.number();
        return true;
    case json::Kind::string:
        out->type = json_value::kind::string;
        out->text.assign(node.string());
        return true;
    case json::Kind::array: {
        out->type = json_value::kind::array;
        out->items.clear();
        out->items.resize(node.size());
        for (std::size_t i = 0; i < node.size(); ++i) {
            if (!json_to_value(node.at(i), &out->items[i])) {
                return false;
            }
        }
        return true;
    }
    case json::Kind::object: {
        out->type = json_value::kind::object;
        out->members.clear();
        out->members.reserve(node.size());
        for (std::size_t i = 0; i < node.size(); ++i) {
            json_value child;
            if (!json_to_value(node.member_at(i), &child)) {
                return false;
            }
            out->members.emplace_back(std::string(node.key_at(i)), std::move(child));
        }
        return true;
    }
    }
    return false;
}

bool load_json(const std::string &text, json_value *out, std::string *error)
{
    json::Document document;
    json::ParseError parse_error;
    if (!document.parse(text, &parse_error)) {
        *error = parse_error.message;
        return false;
    }
    if (!json_to_value(document.root(), out)) {
        *error = "JSON 结构转换失败（未知节点类型）";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- 字段规则

bool is_lower_alnum(char c) noexcept
{
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

// 反向域名：至少两段，每段以小写字母开头、只含小写字母/数字/连字符。
// 不要求真的拥有该域名——ID 的用途是"稳定且不撞名"，不是"可解析"。
bool is_valid_id(const std::string &id)
{
    if (id.empty() || id.size() > 128u) {
        return false;
    }
    int segments = 0;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= id.size(); ++i) {
        if (i == id.size() || id[i] == '.') {
            const std::size_t length = i - start;
            if (length == 0u) {
                return false;
            }
            if (!(id[start] >= 'a' && id[start] <= 'z')) {
                return false;
            }
            for (std::size_t k = start + 1u; k < i; ++k) {
                if (!is_lower_alnum(id[k]) && id[k] != '-') {
                    return false;
                }
            }
            ++segments;
            start = i + 1u;
        }
    }
    return segments >= 2;
}

bool is_valid_version(const std::string &version)
{
    if (version.empty() || version.size() > 64u) {
        return false;
    }
    for (const char c : version) {
        const bool ok = is_lower_alnum(c) || (c >= 'A' && c <= 'Z') || c == '.' || c == '+'
                || c == '-' || c == '_';
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool is_valid_platform(const std::string &platform)
{
    return platform == "windows" || platform == "linux" || platform == "any";
}

bool is_valid_arch(const std::string &arch)
{
    return arch == "x86_64" || arch == "arm64" || arch == "any";
}

manifest_result make_error(manifest_error code, const std::string &field,
                           const std::string &message)
{
    manifest_result result;
    result.ok = false;
    result.code = code;
    result.field = field;
    result.message = message;
    return result;
}

manifest_result make_ok()
{
    manifest_result result;
    result.ok = true;
    result.code = manifest_error::none;
    return result;
}

// 值域检查（与宿主环境无关）。parse 与 validate 共用，避免两条路径各判一套。
manifest_result check_formats(const manifest &decl)
{
    if (decl.schema_version != kManifestSchemaVersion) {
        return make_error(manifest_error::unsupported_schema, "schema_version",
                          "不支持的 schema_version " + std::to_string(decl.schema_version)
                                  + "（本宿主只认 " + std::to_string(kManifestSchemaVersion)
                                  + "）");
    }
    if (!is_valid_id(decl.id)) {
        return make_error(manifest_error::invalid_id, "id",
                          "id 必须是反向域名形式（如 org.dva.io.dxd），实际为 \"" + decl.id + "\"");
    }
    if (!is_valid_version(decl.version)) {
        return make_error(manifest_error::invalid_version, "version",
                          "version 只允许字母/数字/./+/-/_，实际为 \"" + decl.version + "\"");
    }
    if (!is_valid_platform(decl.platform)) {
        return make_error(manifest_error::invalid_platform, "platform",
                          "platform 只能是 windows/linux/any，实际为 \"" + decl.platform + "\"");
    }
    if (!is_valid_arch(decl.arch)) {
        return make_error(manifest_error::invalid_platform, "arch",
                          "arch 只能是 x86_64/arm64/any，实际为 \"" + decl.arch + "\"");
    }
    if (decl.entry_symbol.empty()) {
        return make_error(manifest_error::missing_field, "entry_symbol",
                          "entry_symbol 不得为空字符串（缺省时请直接省略该字段）");
    }
    return make_ok();
}

// 读一个必需字符串字段。
bool read_required_string(const json_value &root, const char *key, std::string &out,
                          manifest_result &failure)
{
    const json_value *node = root.find(key);
    if (node == nullptr) {
        failure = make_error(manifest_error::missing_field, key,
                             std::string("缺少必需字段 \"") + key + "\"");
        return false;
    }
    if (node->type != json_value::kind::string) {
        failure = make_error(manifest_error::wrong_type, key,
                             std::string("字段 \"") + key + "\" 必须是字符串");
        return false;
    }
    out = node->text;
    return true;
}

bool read_required_uint(const json_value &root, const char *key, std::uint32_t &out,
                        manifest_result &failure)
{
    const json_value *node = root.find(key);
    if (node == nullptr) {
        failure = make_error(manifest_error::missing_field, key,
                             std::string("缺少必需字段 \"") + key + "\"");
        return false;
    }
    if (node->type != json_value::kind::number) {
        failure = make_error(manifest_error::wrong_type, key,
                             std::string("字段 \"") + key + "\" 必须是整数");
        return false;
    }
    if (node->number < 0.0 || node->number > 4294967295.0
        || std::floor(node->number) != node->number) {
        failure = make_error(manifest_error::wrong_type, key,
                             std::string("字段 \"") + key + "\" 必须是 0..2^32-1 的整数");
        return false;
    }
    out = static_cast<std::uint32_t>(node->number);
    return true;
}

} // namespace

// ---------------------------------------------------------------- 错误码名字

const char *manifest_error_name(manifest_error code) noexcept
{
    switch (code) {
    case manifest_error::none:
        return "NONE";
    case manifest_error::file_missing:
        return "FILE_MISSING";
    case manifest_error::parse_error:
        return "PARSE_ERROR";
    case manifest_error::missing_field:
        return "MISSING_FIELD";
    case manifest_error::wrong_type:
        return "WRONG_TYPE";
    case manifest_error::unsupported_schema:
        return "UNSUPPORTED_SCHEMA";
    case manifest_error::invalid_id:
        return "INVALID_ID";
    case manifest_error::invalid_version:
        return "INVALID_VERSION";
    case manifest_error::invalid_platform:
        return "INVALID_PLATFORM";
    case manifest_error::platform_mismatch:
        return "PLATFORM_MISMATCH";
    case manifest_error::arch_mismatch:
        return "ARCH_MISMATCH";
    case manifest_error::abi_incompatible:
        return "ABI_INCOMPATIBLE";
    case manifest_error::path_rejected:
        return "PATH_REJECTED";
    case manifest_error::duplicate_id:
        return "DUPLICATE_ID";
    }
    return "<未知 Manifest 错误码>";
}

// ---------------------------------------------------------------- 环境

std::string current_platform()
{
#if defined(DVA_OS_WINDOWS)
    return "windows";
#elif defined(__linux__)
    return "linux";
#else
    return "other";
#endif
}

std::string current_arch()
{
#if defined(_M_X64) || defined(__x86_64__)
    return "x86_64";
#elif defined(_M_ARM64) || defined(__aarch64__)
    return "arm64";
#else
    return "other";
#endif
}

host_env default_host_env()
{
    host_env env;
    env.platform = current_platform();
    env.arch = current_arch();
    return env;
}

// ---------------------------------------------------------------- 解析

// 两个参数都是 std::string，但语义完全不同（JSON 正文 / 来源路径）。调用点只有
// load_manifest 一处、且按 (text, path) 顺序传入常量；为消告警引入包装类型只会
// 增加一层没有读者的间接。风险由 bridge.manifest 的用例覆盖（path 错误会立刻
// 表现为"文件不存在"或路径断言失败）。
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
manifest_result parse_manifest(const std::string &text, const std::string &source_path)
{
    json_value root;
    std::string parse_error_text;
    if (!load_json(text, &root, &parse_error_text)) {
        manifest_result result =
                make_error(manifest_error::parse_error, "", "JSON 解析失败：" + parse_error_text);
        result.value.manifest_path = normalize_path(source_path);
        return result;
    }
    if (root.type != json_value::kind::object) {
        return make_error(manifest_error::parse_error, "", "Manifest 顶层必须是 JSON 对象");
    }

    manifest decl;
    decl.manifest_path = normalize_path(source_path);
    // 库路径按部署约定推导（同名同目录），这样单独给一个 manifest 也能加载，
    // 不要求调用方额外补路径字段——补字段等于让"声明"和"产物"可以各指一处。
    decl.library_path = library_path_for_manifest(decl.manifest_path);
    manifest_result failure;

    // schema_version 在结构体里是 int32：先按 uint32 读，再窄化，避免类型双关。
    {
        std::uint32_t raw_schema = 0u;
        if (!read_required_uint(root, "schema_version", raw_schema, failure)) {
            failure.value.manifest_path = decl.manifest_path;
            return failure;
        }
        if (raw_schema > 2147483647u) {
            return make_error(manifest_error::unsupported_schema, "schema_version",
                              "schema_version 超出 int32 范围");
        }
        decl.schema_version = static_cast<std::int32_t>(raw_schema);
    }
    if (!read_required_string(root, "id", decl.id, failure)
        || !read_required_string(root, "version", decl.version, failure)
        || !read_required_uint(root, "abi_major", decl.abi_major, failure)
        || !read_required_uint(root, "abi_minor_min", decl.abi_minor_min, failure)
        || !read_required_string(root, "platform", decl.platform, failure)
        || !read_required_string(root, "arch", decl.arch, failure)) {
        failure.value.manifest_path = decl.manifest_path;
        return failure;
    }

    if (const json_value *entry = root.find("entry_symbol")) {
        if (entry->type != json_value::kind::string) {
            manifest_result bad = make_error(manifest_error::wrong_type, "entry_symbol",
                                             "entry_symbol 必须是字符串");
            bad.value.manifest_path = decl.manifest_path;
            return bad;
        }
        decl.entry_symbol = entry->text;
    }
    if (const json_value *depends = root.find("depends")) {
        if (depends->type != json_value::kind::array) {
            manifest_result bad =
                    make_error(manifest_error::wrong_type, "depends", "depends 必须是字符串数组");
            bad.value.manifest_path = decl.manifest_path;
            return bad;
        }
        for (const json_value &item : depends->items) {
            if (item.type != json_value::kind::string) {
                manifest_result bad = make_error(manifest_error::wrong_type, "depends",
                                                 "depends 的元素必须是字符串");
                bad.value.manifest_path = decl.manifest_path;
                return bad;
            }
            decl.depends.push_back(item.text);
        }
    }

    // reserved：只记录"出现过"，不校验语义（§19.7）。
    decl.has_reserved_capabilities = root.find("capabilities") != nullptr;
    decl.has_reserved_validation = root.find("validation") != nullptr;
    decl.has_reserved_requirements = root.find("requirements") != nullptr;

    manifest_result formats = check_formats(decl);
    if (!formats.ok) {
        formats.value.manifest_path = decl.manifest_path;
        return formats;
    }

    manifest_result ok;
    ok.ok = true;
    ok.value = std::move(decl);
    return ok;
}

manifest_result load_manifest(const std::string &path)
{
    const std::string normalized = normalize_path(path);
    std::FILE *file = std::fopen(normalized.c_str(), "rb");
    if (file == nullptr) {
        manifest_result result =
                make_error(manifest_error::file_missing, "", "无法打开 Manifest 文件");
        result.value.manifest_path = normalized;
        return result;
    }
    std::string text;
    char buffer[4096];
    std::size_t read = 0;
    while ((read = std::fread(buffer, 1u, sizeof(buffer), file)) > 0u) {
        text.append(buffer, read);
    }
    std::fclose(file);
    // 容忍 UTF-8 BOM：Windows 编辑器默认会写它，为这个报"解析失败"没有意义。
    if (text.size() >= 3u && static_cast<unsigned char>(text[0]) == 0xEFu
        && static_cast<unsigned char>(text[1]) == 0xBBu
        && static_cast<unsigned char>(text[2]) == 0xBFu) {
        text.erase(0u, 3u);
    }
    return parse_manifest(text, normalized);
}

manifest_result validate_manifest(const manifest &decl, const host_env &env)
{
    manifest_result formats = check_formats(decl);
    if (!formats.ok) {
        return formats;
    }
    if (decl.abi_major != env.abi_major) {
        return make_error(manifest_error::abi_incompatible, "abi_major",
                          "插件 ABI major " + std::to_string(decl.abi_major) + " 与宿主 "
                                  + std::to_string(env.abi_major) + " 不等");
    }
    if (decl.abi_minor_min > env.abi_minor) {
        return make_error(manifest_error::abi_incompatible, "abi_minor_min",
                          "插件要求宿主 ABI minor >= " + std::to_string(decl.abi_minor_min)
                                  + "，宿主只支持到 " + std::to_string(env.abi_minor));
    }
    if (decl.platform != "any" && !env.platform.empty() && decl.platform != env.platform) {
        return make_error(manifest_error::platform_mismatch, "platform",
                          "插件声明的平台是 " + decl.platform + "，当前是 " + env.platform);
    }
    if (decl.arch != "any" && !env.arch.empty() && decl.arch != env.arch) {
        return make_error(manifest_error::arch_mismatch, "arch",
                          "插件声明的架构是 " + decl.arch + "，当前是 " + env.arch);
    }
    manifest_result ok;
    ok.ok = true;
    ok.value = decl;
    return ok;
}

// ---------------------------------------------------------------- 路径

bool path_is_absolute(const std::string &path)
{
    if (path.empty()) {
        return false;
    }
#if defined(DVA_OS_WINDOWS)
    if (path.size() >= 2u && path[1] == ':') {
        return true;
    }
    if (path.size() >= 2u && path[0] == '\\' && path[1] == '\\') {
        return true; // UNC
    }
    return false;
#else
    return path[0] == '/';
#endif
}

std::string normalize_path(const std::string &path)
{
    if (path.empty()) {
        return {};
    }
#if defined(DVA_OS_WINDOWS)
    constexpr char kSep = '\\';
    const auto is_sep = [](char c) { return c == '/' || c == '\\'; };
#else
    constexpr char kSep = '/';
    const auto is_sep = [](char c) { return c == '/'; };
#endif
    const bool absolute = path_is_absolute(path);
    std::string rest = path;
#if defined(DVA_OS_WINDOWS)
    // prefix 只在 Windows 分支里存在：Linux 上声明它会让 clang-tidy 报
    // "unused local variable"（bugprone 是 warnings-as-errors，CI 会红）。
    // 这行注释就是那次 CI 失败的记录。
    std::string prefix;
    if (absolute) {
        if (path.size() >= 2u && path[1] == ':') {
            prefix = path.substr(0u, 2u); // "C:"
            rest = path.substr(2u);
        } else {
            prefix = "\\\\"; // UNC：保留前导双反斜杠
            rest = path.substr(2u);
        }
    }
#endif

    std::vector<std::string> segments;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= rest.size(); ++i) {
        if (i == rest.size() || is_sep(rest[i])) {
            const std::string segment = rest.substr(start, i - start);
            start = i + 1u;
            if (segment.empty() || segment == ".") {
                continue;
            }
            if (segment == "..") {
                if (!segments.empty() && segments.back() != "..") {
                    segments.pop_back();
                } else if (!absolute) {
                    segments.push_back("..");
                }
                // 绝对路径上的 ".." 越过根：直接丢弃。越界判定由 path_within
                // 负责，这里不制造 "/.." 这种在文件系统上不存在的形态。
                continue;
            }
            segments.push_back(segment);
        }
    }

    std::string joined;
    for (std::size_t i = 0; i < segments.size(); ++i) {
        if (i > 0u) {
            joined.push_back(kSep);
        }
        joined += segments[i];
    }

    if (!absolute) {
        return joined.empty() ? std::string(".") : joined;
    }
#if defined(DVA_OS_WINDOWS)
    if (prefix.size() >= 2u && prefix[1] == ':') {
        return joined.empty() ? prefix + kSep : prefix + kSep + joined;
    }
    return prefix + joined; // UNC：prefix 已含前导 "\\\\"
#else
    return "/" + joined;
#endif
}

bool path_within(const std::string &root, const std::string &path)
{
    if (root.empty() || path.empty()) {
        return false;
    }
    std::string normalized_root = normalize_path(root);
    std::string normalized_path = normalize_path(path);
#if defined(DVA_OS_WINDOWS)
    auto lower = [](std::string text) {
        std::transform(text.begin(), text.end(), text.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return text;
    };
    normalized_root = lower(normalized_root);
    normalized_path = lower(normalized_path);
    constexpr char kSep = '\\';
#else
    constexpr char kSep = '/';
#endif
    if (normalized_path == normalized_root) {
        return true;
    }
    if (normalized_path.size() <= normalized_root.size()) {
        return false;
    }
    if (normalized_path.compare(0u, normalized_root.size(), normalized_root) != 0) {
        return false;
    }
    return normalized_path[normalized_root.size()] == kSep;
}

std::string resolve_real_path(const std::string &path)
{
#if defined(DVA_OS_WINDOWS)
    // GetFullPathNameW 只做规范化（相对 → 绝对、消解 . 与 ..），**不解析**
    // symlink/junction。Windows 侧的该限制写在 PLUGIN-TRUST-BOUNDARY.md。
    const std::wstring wide = [&path]() {
        const int size = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
        std::wstring buffer(static_cast<std::size_t>(size), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, buffer.data(), size);
        if (!buffer.empty() && buffer.back() == L'\0') {
            buffer.pop_back();
        }
        return buffer;
    }();
    std::vector<wchar_t> out(MAX_PATH);
    for (;;) {
        const DWORD written =
                GetFullPathNameW(wide.c_str(), static_cast<DWORD>(out.size()), out.data(), nullptr);
        if (written == 0u) {
            return normalize_path(path);
        }
        if (written < out.size()) {
            const std::wstring full(out.data(), written);
            const int utf8_size =
                    WideCharToMultiByte(CP_UTF8, 0, full.c_str(), static_cast<int>(full.size()),
                                        nullptr, 0, nullptr, nullptr);
            std::string utf8(static_cast<std::size_t>(utf8_size), '\0');
            WideCharToMultiByte(CP_UTF8, 0, full.c_str(), static_cast<int>(full.size()),
                                utf8.data(), utf8_size, nullptr, nullptr);
            return normalize_path(utf8);
        }
        out.resize(written + 1u);
    }
#else
    char *resolved = realpath(path.c_str(), nullptr);
    if (resolved == nullptr) {
        return normalize_path(path);
    }
    std::string result(resolved);
    std::free(resolved);
    return result;
#endif
}

std::string manifest_path_for_library(const std::string &library_path)
{
    const std::string normalized = normalize_path(library_path);
    const std::size_t slash = normalized.find_last_of("/\\");
    const std::size_t name_begin = (slash == std::string::npos) ? 0u : slash + 1u;
    std::string directory =
            (slash == std::string::npos) ? std::string() : normalized.substr(0u, name_begin);
    std::string stem = normalized.substr(name_begin);
    const std::size_t dot = stem.find_last_of('.');
    if (dot != std::string::npos) {
        stem = stem.substr(0u, dot);
    }
    return directory + stem + ".manifest.json";
}

std::string library_path_for_manifest(const std::string &manifest_path)
{
    constexpr const char *kSuffix = ".manifest.json";
#if defined(DVA_OS_WINDOWS)
    constexpr const char *kLibrarySuffix = ".dll";
#else
    constexpr const char *kLibrarySuffix = ".so";
#endif
    std::string path = normalize_path(manifest_path);
    const std::size_t suffix_length = std::char_traits<char>::length(kSuffix);
    if (path.size() > suffix_length
        && path.compare(path.size() - suffix_length, suffix_length, kSuffix) == 0) {
        path.resize(path.size() - suffix_length);
    }
    path += kLibrarySuffix;
    return normalize_path(path);
}

} // namespace bridge
} // namespace dva
