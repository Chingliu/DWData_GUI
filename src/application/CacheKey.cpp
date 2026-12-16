// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果缓存键的实现（S2）。规则见头文件；这里只写"为什么这么写"。

#include "dva/application/CacheKey.h"

#include <cstdio>
#include <string>

namespace dva {
namespace application {
namespace {

/// `%.17g`：17 位有效数字是 IEEE-754 double 的**可往返**精度。
///
/// 为什么不用 `std::to_chars`：它的浮点重载在 MSVC 19.29 与 GCC 9.3 上行为一致，
/// 但 `%g` 的输出格式更容易在日志里与既有记录对齐；两者都满足"同值同串"。
/// **绝不能用** `%f`（`1e-7` 变成 `0.000000`，两个不同参数撞键）或默认的
/// `ostream <<`（同样只有 6 位有效数字）。
std::string format_double(double value)
{
    char buffer[40];
    std::snprintf(buffer, sizeof(buffer), "%.17g", value);
    return std::string(buffer);
}

/// 文本参数里的分隔符必须转义，否则 `a|b` 与两个字段拼出来的键无法区分。
std::string escape_text(const std::string &text)
{
    std::string out;
    out.reserve(text.size());
    for (const char ch : text) {
        switch (ch) {
        case '%':
            out += "%25";
            break;
        case '|':
            out += "%7C";
            break;
        case ',':
            out += "%2C";
            break;
        case '=':
            out += "%3D";
            break;
        default:
            out += ch;
            break;
        }
    }
    return out;
}

} // namespace

std::string build_cache_key(const CacheKeyInput &in)
{
    if (in.identity_key.empty() || in.op_id.empty()) {
        return std::string(); // 不参与缓存：调用方据此跳过查键，也不要写这一列
    }

    std::string key = "v1|";
    key += in.identity_key; // 自带 `|`，占一整段
    key += "|ch=";
    key += std::to_string(in.channel_id);
    key += "|op=";
    key += in.op_id;
    key += "|opv=";
    key += in.op_version.empty() ? "0" : in.op_version;
    key += "|eng=";
    key += in.engine_id;
    key += "|engv=";
    key += in.engine_version.empty() ? "0" : in.engine_version;
    key += "|r=";
    key += std::to_string(in.start);
    key += ":";
    key += std::to_string(in.count);
    key += "|p=";

    if (in.parameters != nullptr) {
        bool first = true;
        // `ParameterSet` 是 `std::map`：遍历顺序即字典序，天然规范。
        for (const auto &kv : *in.parameters) {
            if (!first) {
                key += ",";
            }
            first = false;
            key += kv.first;
            key += "=";
            switch (kv.second.kind) {
            case domain::ParamValue::Kind::f64:
                key += format_double(kv.second.scalar);
                break;
            case domain::ParamValue::Kind::f64_vec: {
                key += "[";
                bool first_element = true;
                for (const double value : kv.second.vec) {
                    if (!first_element) {
                        key += ",";
                    }
                    first_element = false;
                    key += format_double(value);
                }
                key += "]";
                break;
            }
            case domain::ParamValue::Kind::utf8:
                key += escape_text(kv.second.text);
                break;
            }
        }
    }
    return key;
}

} // namespace application
} // namespace dva
