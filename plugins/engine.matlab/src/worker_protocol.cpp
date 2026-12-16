// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu

#ifdef _MSC_VER
// C4819 = "源文件含当前代码页表示不了的字符"。本 TU 已经由 cmake/DvaOptions.cmake 统一
// 加了 /utf-8，但 MSVC 在查不到系统代码页（报"代码页(0)"）时仍会对含中文的窄字符串
// 字面量报一次；同目录其它 TU 不报，无法稳定复现。中文诊断是产品要求（ABI-SPEC §5.4
// 要求失败路径的诊断可直接上屏），不为了消警告把消息改成英文，因此就地关闭这一条。
#  pragma warning(disable : 4819)
#endif

#include "worker_protocol.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace dva {
namespace worker {

namespace {

void put_u32(unsigned char *out, std::uint32_t value)
{
    out[0] = static_cast<unsigned char>(value & 0xffu);
    out[1] = static_cast<unsigned char>((value >> 8) & 0xffu);
    out[2] = static_cast<unsigned char>((value >> 16) & 0xffu);
    out[3] = static_cast<unsigned char>((value >> 24) & 0xffu);
}

void put_u64(unsigned char *out, std::uint64_t value)
{
    for (int i = 0; i < 8; ++i) {
        out[i] = static_cast<unsigned char>((value >> (8 * i)) & 0xffull);
    }
}

std::uint32_t get_u32(const unsigned char *in)
{
    return static_cast<std::uint32_t>(in[0]) | (static_cast<std::uint32_t>(in[1]) << 8)
           | (static_cast<std::uint32_t>(in[2]) << 16) | (static_cast<std::uint32_t>(in[3]) << 24);
}

std::uint64_t get_u64(const unsigned char *in)
{
    std::uint64_t value = 0;
    for (int i = 7; i >= 0; --i) {
        value = (value << 8) | static_cast<std::uint64_t>(in[i]);
    }
    return value;
}

std::string_view trim(std::string_view text)
{
    while (!text.empty() && (text.back() == '\r' || text.back() == ' ')) {
        text.remove_suffix(1);
    }
    while (!text.empty() && text.front() == ' ') {
        text.remove_prefix(1);
    }
    return text;
}

bool is_known_type(std::uint32_t raw)
{
    return raw >= static_cast<std::uint32_t>(FrameType::hello)
           && raw <= static_cast<std::uint32_t>(FrameType::shutdown);
}

} // namespace

const char *frame_type_name(FrameType type) noexcept
{
    switch (type) {
    case FrameType::hello: return "HELLO";
    case FrameType::hello_ack: return "HELLO_ACK";
    case FrameType::call: return "CALL";
    case FrameType::result: return "RESULT";
    case FrameType::error: return "ERROR";
    case FrameType::cancel: return "CANCEL";
    case FrameType::ping: return "PING";
    case FrameType::pong: return "PONG";
    case FrameType::shutdown: return "SHUTDOWN";
    }
    return "UNKNOWN";
}

void encode_header(const FrameHeader &header, unsigned char out[kHeaderBytes])
{
    put_u32(out, header.magic);
    put_u32(out + 4, static_cast<std::uint32_t>(header.type));
    put_u64(out + 8, header.request_id);
    put_u64(out + 16, header.payload_len);
}

bool decode_header(const unsigned char in[kHeaderBytes], FrameHeader *out, std::string *why)
{
    if (out == nullptr) {
        if (why != nullptr) {
            *why = "decode_header: out 为空";
        }
        return false;
    }
    const std::uint32_t magic = get_u32(in);
    if (magic != kMagic) {
        if (why != nullptr) {
            char text[96] = {};
            std::snprintf(text, sizeof(text), "帧头 magic 不符（收到 0x%08x，期望 0x%08x）", magic,
                          kMagic);
            *why = text;
        }
        return false;
    }
    const std::uint32_t type = get_u32(in + 4);
    if (!is_known_type(type)) {
        if (why != nullptr) {
            *why = "帧类型未知（" + std::to_string(type) + "）";
        }
        return false;
    }
    const std::uint64_t length = get_u64(in + 16);
    if (length > kMaxPayload) {
        // 先检查上界再分配：先分配再判断就是给 2 GiB 的声明送内存。
        if (why != nullptr) {
            *why = "payload_len 超过上限（" + std::to_string(length) + " > "
                   + std::to_string(kMaxPayload) + "）";
        }
        return false;
    }
    out->magic = magic;
    out->type = static_cast<FrameType>(type);
    out->request_id = get_u64(in + 8);
    out->payload_len = length;
    return true;
}

bool HeaderLines::parse(std::string_view text, std::string *why)
{
    items_.clear();
    std::size_t start = 0;
    while (start < text.size()) {
        std::size_t end = text.find('\n', start);
        if (end == std::string_view::npos) {
            end = text.size();
        }
        const std::string_view line = trim(text.substr(start, end - start));
        start = end + 1;
        if (line.empty()) {
            continue;
        }
        const std::size_t eq = line.find('=');
        if (eq == std::string_view::npos) {
            if (why != nullptr) {
                *why = "行式头里有不带 '=' 的行：" + std::string(line.substr(0, 40));
            }
            return false;
        }
        std::string key(line.substr(0, eq));
        std::string value(line.substr(eq + 1));
        // 参数行是 `p0.name=data  p0.type=f64 ...`：同一行里有多个键值，用空白分隔。
        std::size_t pos = 0;
        std::string current_key = key;
        std::string current_value;
        bool first = true;
        while (pos <= value.size()) {
            std::size_t space = value.find("  ", pos);
            const std::string chunk = value.substr(pos, (space == std::string::npos)
                                                           ? std::string::npos
                                                           : space - pos);
            const std::size_t inner = chunk.find('=');
            if (first) {
                current_value = chunk;
                items_.emplace_back(current_key, current_value);
                first = false;
            } else if (inner != std::string::npos) {
                items_.emplace_back(trim(chunk.substr(0, inner)), trim(chunk.substr(inner + 1)));
            }
            if (space == std::string::npos) {
                break;
            }
            pos = space + 2;
        }
    }
    return true;
}

bool HeaderLines::has(std::string_view key) const
{
    for (const auto &item : items_) {
        if (item.first == key) {
            return true;
        }
    }
    return false;
}

std::string HeaderLines::get(std::string_view key, std::string_view fallback) const
{
    for (const auto &item : items_) {
        if (item.first == key) {
            return item.second;
        }
    }
    return std::string(fallback);
}

std::uint64_t HeaderLines::get_u64(std::string_view key, std::uint64_t fallback) const
{
    const std::string text = get(key);
    if (text.empty()) {
        return fallback;
    }
    char *end = nullptr;
    const unsigned long long value = std::strtoull(text.c_str(), &end, 10);
    if (end == text.c_str() || (end != nullptr && *end != '\0')) {
        return fallback;
    }
    return static_cast<std::uint64_t>(value);
}

std::vector<std::string> HeaderLines::prefix_values(std::string_view prefix) const
{
    std::vector<std::pair<unsigned, std::string>> found;
    for (const auto &item : items_) {
        if (item.first.size() <= prefix.size()
            || item.first.compare(0, prefix.size(), prefix) != 0) {
            continue;
        }
        const std::string index = item.first.substr(prefix.size());
        if (index.empty()) {
            continue;
        }
        found.emplace_back(static_cast<unsigned>(std::strtoul(index.c_str(), nullptr, 10)),
                           item.second);
    }
    std::sort(found.begin(), found.end(),
              [](const auto &a, const auto &b) { return a.first < b.first; });
    std::vector<std::string> values;
    values.reserve(found.size());
    for (const auto &item : found) {
        values.push_back(item.second);
    }
    return values;
}

bool parse_ports(const HeaderLines &header, const char *prefix, std::uint32_t expected,
                 std::vector<PortDesc> *out, std::string *why)
{
    if (out == nullptr) {
        return false;
    }
    out->clear();
    const std::uint32_t limit = (prefix[0] == 'p') ? kMaxParams : kMaxOutputs;
    if (expected > limit) {
        if (why != nullptr) {
            *why = std::string("端口数超过上限（") + std::to_string(expected) + " > "
                   + std::to_string(limit) + "）";
        }
        return false;
    }
    for (std::uint32_t i = 0; i < expected; ++i) {
        const std::string base = std::string(prefix) + std::to_string(i) + ".";
        PortDesc desc;
        desc.name = header.get(base + "name");
        desc.type = header.get(base + "type");
        desc.count = header.get_u64(base + "count", 0);
        desc.rows = header.get_u64(base + "rows", 0);
        desc.cols = header.get_u64(base + "cols", 0);
        desc.offset = header.get_u64(base + "off", 0);
        if (desc.name.empty() || desc.type.empty()) {
            if (why != nullptr) {
                *why = "端口 " + std::string(prefix) + std::to_string(i) + " 缺 name 或 type";
            }
            return false;
        }
        if (desc.type != "f64" && desc.type != "f64_vec" && desc.type != "f64_mat"
            && desc.type != "utf8") {
            if (why != nullptr) {
                *why = "端口 " + desc.name + " 的类型非法：" + desc.type;
            }
            return false;
        }
        out->push_back(std::move(desc));
    }
    return true;
}

std::vector<unsigned char> build_frame(FrameType type, std::uint64_t request_id,
                                       std::string_view payload)
{
    std::vector<unsigned char> bytes(kHeaderBytes + payload.size());
    FrameHeader header;
    header.type = type;
    header.request_id = request_id;
    header.payload_len = payload.size();
    encode_header(header, bytes.data());
    if (!payload.empty()) {
        std::memcpy(bytes.data() + kHeaderBytes, payload.data(), payload.size());
    }
    return bytes;
}

std::string build_payload(const std::string &lines, const std::vector<unsigned char> &body)
{
    std::string head = lines;
    if (head.empty() || head.back() != '\n') {
        head.push_back('\n');
    }
    head += "header_len=" + std::to_string(head.size()) + "\n";
    head += "body_len=" + std::to_string(body.size()) + "\n"; // 必须是头区最后一行
    std::string payload = head;
    payload.append(reinterpret_cast<const char *>(body.data()), body.size());
    return payload;
}

bool split_payload(std::string_view payload, std::string *lines, std::string_view *body,
                   std::string *why)
{
    // body 的起点由**头区最后一行** `body_len=` 定位，再校验剩余字节数正好相等。
    // 为什么不用 header_len 做偏移：header_len 是"头区长度"，它自己的位数会改变这个长度，
    // 先有鸡还是先有蛋。body_len 在最后一行，位置与内容无关，没有这个问题。
    const std::size_t marker = payload.rfind("body_len=");
    if (marker == std::string_view::npos) {
        if (why != nullptr) {
            *why = "payload 里没有 body_len";
        }
        return false;
    }
    const std::size_t line_end = payload.find('\n', marker);
    if (line_end == std::string_view::npos) {
        if (why != nullptr) {
            *why = "body_len 行没有结束";
        }
        return false;
    }
    const std::string number(payload.substr(marker + 9, line_end - marker - 9));
    char *end_ptr = nullptr;
    const unsigned long long declared = std::strtoull(number.c_str(), &end_ptr, 10);
    if (end_ptr == number.c_str() || (end_ptr != nullptr && *end_ptr != '\0')) {
        if (why != nullptr) {
            *why = "body_len 不是整数：" + number;
        }
        return false;
    }
    const std::size_t body_start = line_end + 1;
    // 先检查上界再减法：body_start 一定 <= payload.size()，这里的减法不会下溢。
    if (declared > payload.size() - body_start) {
        if (why != nullptr) {
            *why = "body_len 超过实际剩余字节（声明 " + number + "，实际 "
                   + std::to_string(payload.size() - body_start) + "）";
        }
        return false;
    }
    *lines = std::string(payload.substr(0, body_start));
    *body = payload.substr(body_start, static_cast<std::size_t>(declared));
    return true;
}

} // namespace worker
} // namespace dva
