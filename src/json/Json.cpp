// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// dva::json 的实现 —— **全仓唯一**允许 include 第三方 JSON 头的翻译单元（C-25）。
// 新增第二个 include 点会被 arch_check 的 C-25 拦住（path 级白名单只有本文件）。

#include "dva/json/Json.h"

#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <limits>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace dva {
namespace json {

namespace {

// 与 Manifest.cpp 的 kMaxDepth 保持一致：超限判错，不让递归把栈打穿。
constexpr int kMaxDepth = 32;

using Json = nlohmann::ordered_json;

const Json &as_json(const void *node) noexcept
{
    return *static_cast<const Json *>(node);
}

/// 跳过 UTF-8 BOM。Windows 编辑器默认会写它，为这个报"解析失败"没有意义。
std::string_view strip_bom(std::string_view text) noexcept
{
    if (text.size() >= 3u && static_cast<unsigned char>(text[0]) == 0xEFu
        && static_cast<unsigned char>(text[1]) == 0xBBu
        && static_cast<unsigned char>(text[2]) == 0xBFu) {
        return text.substr(3u);
    }
    return text;
}

/// 预扫嵌套深度。为什么不靠 parser_callback：回调在 *_start 事件上返回 false 的语义
/// 是"丢弃该值"，不是"中止解析"，拿它当深度限制会得到难以解释的结果。
/// 这里只做括号计数，字符串内的括号与转义字符要跳过。
bool depth_ok(std::string_view text, std::size_t *bad_offset)
{
    int depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                in_string = false;
            }
            continue;
        }
        switch (c) {
        case '"':
            in_string = true;
            break;
        case '{':
        case '[':
            ++depth;
            if (depth > kMaxDepth) {
                if (bad_offset != nullptr) {
                    *bad_offset = i;
                }
                return false;
            }
            break;
        case '}':
        case ']':
            if (depth > 0) {
                --depth;
            }
            break;
        default:
            break;
        }
    }
    return true;
}

/// 重复键守卫：nlohmann 默认"后者覆盖"，而 MANIFEST-SCHEMA-V0.md §3.2 要求判错。
/// 回调只**观察**（永远返回 true），解析结束后再看 duplicate 是否非空——
/// 这样不依赖"回调返回 false"的具体语义，行为可预测。
struct duplicate_guard
{
    std::vector<std::set<std::string>> seen;
    std::string duplicate;

    bool operator()(int depth, Json::parse_event_t event, Json &parsed)
    {
        (void)depth;
        switch (event) {
        case Json::parse_event_t::object_start:
            seen.emplace_back();
            break;
        case Json::parse_event_t::object_end:
            if (!seen.empty()) {
                seen.pop_back();
            }
            break;
        case Json::parse_event_t::key: {
            if (seen.empty()) {
                break;
            }
            const std::string name = parsed.get<std::string>();
            if (!seen.back().insert(name).second && duplicate.empty()) {
                duplicate = name;
            }
            break;
        }
        default:
            break;
        }
        return true;
    }
};

} // namespace

const char *kind_name(Kind kind) noexcept
{
    switch (kind) {
    case Kind::null_value:
        return "null";
    case Kind::boolean:
        return "boolean";
    case Kind::number:
        return "number";
    case Kind::string:
        return "string";
    case Kind::array:
        return "array";
    case Kind::object:
        return "object";
    }
    return "?";
}

// ---------------------------------------------------------------- Value

Kind Value::kind() const noexcept
{
    if (node_ == nullptr) {
        return Kind::null_value;
    }
    const Json &node = as_json(node_);
    switch (node.type()) {
    case Json::value_t::boolean:
        return Kind::boolean;
    case Json::value_t::number_integer:
    case Json::value_t::number_unsigned:
    case Json::value_t::number_float:
        return Kind::number;
    case Json::value_t::string:
        return Kind::string;
    case Json::value_t::array:
        return Kind::array;
    case Json::value_t::object:
        return Kind::object;
    default:
        return Kind::null_value;
    }
}

std::size_t Value::size() const noexcept
{
    if (node_ == nullptr) {
        return 0;
    }
    const Json &node = as_json(node_);
    if (!node.is_array() && !node.is_object()) {
        return 0;
    }
    return node.size();
}

std::string_view Value::key_at(std::size_t index) const noexcept
{
    if (node_ == nullptr || !as_json(node_).is_object()) {
        return {};
    }
    const Json &node = as_json(node_);
    if (index >= node.size()) {
        return {};
    }
    auto it = node.begin();
    std::advance(it, static_cast<std::ptrdiff_t>(index));
    return it.key();
}

Value Value::at(std::size_t index) const
{
    if (node_ == nullptr || !as_json(node_).is_array()) {
        return Value(root_, nullptr);
    }
    const Json &node = as_json(node_);
    if (index >= node.size()) {
        return Value(root_, nullptr);
    }
    return Value(root_, &node[index]);
}

Value Value::member_at(std::size_t index) const
{
    if (node_ == nullptr || !as_json(node_).is_object()) {
        return Value(root_, nullptr);
    }
    const Json &node = as_json(node_);
    if (index >= node.size()) {
        return Value(root_, nullptr);
    }
    auto it = node.begin();
    std::advance(it, static_cast<std::ptrdiff_t>(index));
    return Value(root_, &(*it));
}

Value Value::member(std::string_view key) const
{
    if (node_ == nullptr || !as_json(node_).is_object()) {
        return Value(root_, nullptr);
    }
    const Json &node = as_json(node_);
    auto it = node.find(std::string(key));
    if (it == node.end()) {
        return Value(root_, nullptr);
    }
    return Value(root_, &(*it));
}

bool Value::has(std::string_view key) const
{
    return !member(key).is_null();
}

// 下面三个访问器声明为 `noexcept`（见 Json.h），语义是"取不到就返回 fallback"。
// 但 `get<T>()` 不是 noexcept：类型转换失败时它 `throw json::type_error`，
// 在 noexcept 函数里逃逸就是 `std::terminate`——**进程直接死，且日志里看不到原因**。
// 所以必须就地兜住并返回 fallback，这才是 `noexcept` + fallback 参数应有的行为。
// （clang-tidy 的 bugprone-exception-escape 报的就是这一条，2026-10-27 修。）
bool Value::boolean(bool fallback) const noexcept
{
    if (node_ == nullptr || !as_json(node_).is_boolean()) {
        return fallback;
    }
    try {
        return as_json(node_).get<bool>();
    } catch (...) {
        return fallback;
    }
}

double Value::number(double fallback) const noexcept
{
    if (node_ == nullptr || !as_json(node_).is_number()) {
        return fallback;
    }
    try {
        return as_json(node_).get<double>();
    } catch (...) {
        return fallback;
    }
}

long long Value::integer(long long fallback) const noexcept
{
    if (node_ == nullptr) {
        return fallback;
    }
    const Json &node = as_json(node_);
    try {
        if (node.is_number_integer()) {
            return node.get<long long>();
        }
        if (node.is_number_unsigned()) {
            const auto value = node.get<unsigned long long>();
            if (value > static_cast<unsigned long long>(std::numeric_limits<long long>::max())) {
                return fallback;
            }
            return static_cast<long long>(value);
        }
        if (node.is_number_float()) {
            const double value = node.get<double>();
            // 只接受"数学上是整数"的浮点（如 1.0）；不静默截断 1.5。
            if (std::isfinite(value) && std::floor(value) == value && value >= -9.2e18
                && value <= 9.2e18) {
                return static_cast<long long>(value);
            }
        }
    } catch (...) {
        return fallback;
    }
    return fallback;
}

std::string_view Value::string(std::string_view fallback) const noexcept
{
    if (node_ == nullptr || !as_json(node_).is_string()) {
        return fallback;
    }
    return as_json(node_).get_ref<const std::string &>();
}

// ---------------------------------------------------------------- Document

struct Document::Impl
{
    std::shared_ptr<const Json> tree;
};

Document::Document() : impl_(new Impl()) { }
Document::~Document() = default;

Document::Document(Document &&other) noexcept : impl_(std::move(other.impl_)) { }

Document &Document::operator=(Document &&other) noexcept
{
    if (this != &other) {
        impl_ = std::move(other.impl_);
    }
    return *this;
}

bool Document::parse(std::string_view text, ParseError *error)
{
    if (!impl_) {
        impl_.reset(new Impl());
    }
    impl_->tree.reset();

    if (error != nullptr) {
        error->offset = 0;
        error->message.clear();
    }

    const std::string_view body = strip_bom(text);

    std::size_t bad_offset = 0;
    if (!depth_ok(body, &bad_offset)) {
        if (error != nullptr) {
            error->offset = bad_offset;
            error->message = "嵌套层级超过上限 32";
        }
        return false;
    }

    duplicate_guard guard;
    // 注意：parser_callback_t 是 std::function，会把可调用对象**拷贝**进去。
    // 直接传 guard 的话，duplicate 写在副本里，这里永远读到空串——
    // 2026-10-25 实测踩过（语料里的"重复键"用例抓到的）。
    Json::parser_callback_t callback = [&guard](int depth, Json::parse_event_t event,
                                                Json &parsed) {
        return guard(depth, event, parsed);
    };
    try {
        Json parsed = Json::parse(body.begin(), body.end(), callback);
        if (!guard.duplicate.empty()) {
            if (error != nullptr) {
                error->message = "重复的键 \"" + guard.duplicate + "\"";
            }
            return false;
        }
        impl_->tree = std::make_shared<const Json>(std::move(parsed));
    } catch (const Json::parse_error &e) {
        if (error != nullptr) {
            error->offset = static_cast<std::size_t>(e.byte);
            error->message = std::string("JSON 语法错误：") + e.what();
        }
        return false;
    } catch (const Json::exception &e) {
        if (error != nullptr) {
            error->message = std::string("JSON 解析失败：") + e.what();
        }
        return false;
    } catch (const std::exception &e) {
        if (error != nullptr) {
            error->message = std::string("JSON 解析失败：") + e.what();
        }
        return false;
    }
    return true;
}

Value Document::root() const
{
    if (!impl_ || !impl_->tree) {
        return Value();
    }
    return Value(impl_->tree, impl_->tree.get());
}

bool Document::valid() const noexcept
{
    return impl_ && impl_->tree != nullptr;
}

// ---------------------------------------------------------------- 转义与写出

void append_escaped(std::string &out, std::string_view text)
{
    for (const char c : text) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\b':
            out += "\\b";
            break;
        case '\f':
            out += "\\f";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (static_cast<unsigned char>(c) < 0x20u) {
                // 其余控制字符走 \u00XX。非 ASCII 的 UTF-8 字节原样输出：
                // 我们的契约是 UTF-8，重新编码成 \u 只会让中文日志更难读。
                static const char *hex = "0123456789abcdef";
                const auto byte = static_cast<unsigned char>(c);
                out += "\\u00";
                out += hex[(byte >> 4) & 0x0Fu];
                out += hex[byte & 0x0Fu];
            } else {
                out += c;
            }
            break;
        }
    }
}

void Writer::separate()
{
    if (after_key_) {
        after_key_ = false;
        return;
    }
    if (!first_) {
        out_ += ',';
    }
    first_ = false;
}

void Writer::begin_object()
{
    separate();
    out_ += '{';
    ++depth_;
    first_ = true;
}

void Writer::end_object()
{
    out_ += '}';
    if (depth_ > 0) {
        --depth_;
    }
    first_ = false;
}

void Writer::begin_array()
{
    separate();
    out_ += '[';
    ++depth_;
    first_ = true;
}

void Writer::end_array()
{
    out_ += ']';
    if (depth_ > 0) {
        --depth_;
    }
    first_ = false;
}

void Writer::key(std::string_view name)
{
    separate();
    out_ += '"';
    append_escaped(out_, name);
    out_ += "\":";
    after_key_ = true;
    first_ = false;
}

void Writer::value(std::string_view text)
{
    separate();
    out_ += '"';
    append_escaped(out_, text);
    out_ += '"';
}

void Writer::value(double number)
{
    separate();
    if (!std::isfinite(number)) {
        // JSON 没有 NaN/Inf。写成 null 而不是编一个假数字——调用方要能看出来。
        out_ += "null";
        return;
    }
    char buffer[32] = {};
    const int written = std::snprintf(buffer, sizeof(buffer), "%.17g", number);
    if (written > 0) {
        out_.append(buffer, static_cast<std::size_t>(written));
    }
}

void Writer::value(long long number)
{
    separate();
    out_ += std::to_string(number);
}

void Writer::value(bool flag)
{
    separate();
    out_ += flag ? "true" : "false";
}

void Writer::null_value()
{
    separate();
    out_ += "null";
}

} // namespace json
} // namespace dva
