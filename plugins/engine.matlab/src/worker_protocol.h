// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// MATLAB worker 的私有帧协议（设计 §8.2.2 / T-MAT-002）。
//
// 为什么自研而不是引库：对端是**我们自己发布的两个二进制、同版本**，格式是 10 个字段的
// 扁平结构、值域受限（§8.2 的判据表）。这与"面对第三方插件作者手写的通用 JSON"是两件事——
// 后者必须用成熟库（C-25），前者用最小自研。把两者混为一谈会得出"要么全引库要么全自研"。
//
// 四个必须在代码里防的坑（§8.2）：
//   1. Windows 文本模式会改写二进制（0x0A <-> 0x0D0A）→ worker 启动先 _setmode(_O_BINARY)；
//   2. POSIX 写已关闭的管道触发 SIGPIPE → 宿主侧忽略 SIGPIPE，把 EPIPE 当"worker 已死"；
//   3. 64 KB 管道缓冲 → 双向大包会死锁 → 协议约束"每个 worker 同时只有 1 个在飞请求"；
//   4. read() 可能只读到半个头 → 读写都必须循环到凑满（read_full / write_full）。

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace dva {
namespace worker {

/// 帧类型（§8.2.2 的表）。数值是协议的一部分，不许改。
enum class FrameType : std::uint32_t {
    hello = 1,
    hello_ack = 2,
    call = 3,
    result = 4,
    error = 5,
    cancel = 6,
    ping = 7,
    pong = 8,
    shutdown = 9,
};

const char *frame_type_name(FrameType type) noexcept;

constexpr std::uint32_t kMagic = 0x57564144u; ///< 'DVAW'（小端字节序写入）
constexpr std::uint32_t kProtocolVersion = 1u;
constexpr std::size_t kHeaderBytes = 24u; ///< magic4 + type4 + request_id8 + payload_len8

/// 四个上限（§8.2.2）：写进协议常量，测试逐条覆盖。
constexpr std::uint64_t kMaxPayload = 256ull * 1024ull * 1024ull;
constexpr std::uint32_t kMaxParams = 32u;
constexpr std::uint32_t kMaxOutputs = 32u;
constexpr std::uint64_t kMaxDim = 100000000ull;

struct FrameHeader
{
    std::uint32_t magic = kMagic;
    FrameType type = FrameType::hello;
    std::uint64_t request_id = 0;
    std::uint64_t payload_len = 0;
};

/// 编码 24 字节帧头（小端、定长）。
void encode_header(const FrameHeader &header, unsigned char out[kHeaderBytes]);

/// 解码帧头。magic 不符 / type 未知 / payload 超上限 都返回 false 并给中文原因。
bool decode_header(const unsigned char in[kHeaderBytes], FrameHeader *out, std::string *why);

/// 行式头（`key=value\n`）的解析结果。
class HeaderLines
{
public:
    bool parse(std::string_view text, std::string *why);
    bool has(std::string_view key) const;
    std::string get(std::string_view key, std::string_view fallback = {}) const;
    std::uint64_t get_u64(std::string_view key, std::uint64_t fallback) const;
    /// 按前缀枚举（`op0` / `op1` …），返回按序号排序的值。
    std::vector<std::string> prefix_values(std::string_view prefix) const;

private:
    std::vector<std::pair<std::string, std::string>> items_;
};

/// 参数/输出描述（行式头里的一条 `pN.*` / `oN.*`）。
struct PortDesc
{
    std::string name;
    std::string type; ///< f64 / f64_vec / f64_mat / utf8
    std::uint64_t count = 0;
    std::uint64_t rows = 0;
    std::uint64_t cols = 0;
    std::uint64_t offset = 0; ///< 相对 body 起点
};

bool parse_ports(const HeaderLines &header, const char *prefix, std::uint32_t expected,
                 std::vector<PortDesc> *out, std::string *why);

/// 把一段字节写成帧（帧头 + payload）。
std::vector<unsigned char> build_frame(FrameType type, std::uint64_t request_id,
                                       std::string_view payload);

/// 把"行式头 + 二进制体"拼成 payload。header_len 由本函数算好并写进头里。
std::string build_payload(const std::string &lines, const std::vector<unsigned char> &body);

/// 从 payload 里切出 (行式头文本, body 起点)。失败返回 false。
bool split_payload(std::string_view payload, std::string *lines, std::string_view *body,
                   std::string *why);

} // namespace worker
} // namespace dva
