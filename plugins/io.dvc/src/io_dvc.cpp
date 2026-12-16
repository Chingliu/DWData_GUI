// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// io.dvc 插件：`.dvc` 容器（DVA 自描述二进制）的**只读**读取器（C5）。
//
// 格式冻结见 `docs/architecture/DVC-FORMAT.md`（v1）与设计 `PLOT-PANEL-XAXIS-DESIGN.md` §10.2。
// 这是**第二个独立实现**：Python 侧 `tools/dvc_format.py` 是写侧，本插件是读侧，
// 两边靠 K8（Python 写、C++ 读，逐点相等 + 5 类畸形全拒绝）互验。
//
// 只依赖 `abi` + `std` + `json`（plugins 层允许），**零外部库**——只解析一个头 +
// 一次 seek，攻击面只剩"一个头"。
//
// 5 条不变量（违反任一 → 拒绝，不给"尽力而为"）：
//   1. 16 + H + P == 文件长度
//   2. header_len <= 1 MiB
//   3. offset 8 字节对齐、offset+count*8 <= P、区间互不重叠
//   4. schema 不认识 → UNSUPPORTED
//   5. channels 非空、name 唯一、role/kind 在枚举内

#define DVA_ABI_BUILDING_PLUGIN 1

#include "dva/abi/dva_abi.h"
#include "dva/json/Json.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace dva {
namespace io_dvc {
namespace {

// op 集合的机器可读锚点（check_io_contract.py 解析）。
constexpr const char *kOps[] = {
    "io.probe", "io.open", "io.channels", "io.read", "io.close",
};

constexpr std::uint64_t kHeaderMax = 1u << 20; // 1 MiB（不变量 2）
constexpr std::uint32_t kSchema = 1u;
constexpr std::size_t kFixedHead = 16;

struct ChannelMeta
{
    std::string name; // 实例生命周期
    std::string unit;
    std::uint32_t kind = 0; // DVA_CH_SYNC / ASYNC / SCALAR
    double sample_rate = 0.0;
    std::uint64_t sample_count = 0;
    std::uint64_t offset = 0; // payload 相对偏移
};

enum class state { closed, open };

struct session
{
    state st = state::closed;
    std::string path;
    std::uint64_t payload_offset = 0; // 16 + H
    std::uint64_t payload_len = 0;
    std::vector<ChannelMeta> channels;
    std::vector<std::string> names; // desc.name 的稳定存储（c_str 指针有效期 = 实例）
    std::vector<std::string> units;
};

const dva_value *find_input(const dva_value *in, std::uint32_t n, const char *name)
{
    for (std::uint32_t i = 0; in != nullptr && i < n; ++i) {
        if (in[i].name != nullptr && std::strcmp(in[i].name, name) == 0) {
            return &in[i];
        }
    }
    return nullptr;
}

dva_value *find_output(dva_value *out, std::uint32_t n, const char *name)
{
    for (std::uint32_t i = 0; out != nullptr && i < n; ++i) {
        if (out[i].name != nullptr && std::strcmp(out[i].name, name) == 0) {
            return &out[i];
        }
    }
    return nullptr;
}

std::uint32_t diag(char *buf, std::uint64_t cap, std::uint64_t *req, const std::string &msg)
{
    if (req != nullptr) {
        *req = msg.size() + 1u;
    }
    if (buf != nullptr && cap > 0) {
        const std::size_t n = (msg.size() + 1u < cap) ? msg.size() : (cap - 1u);
        std::memcpy(buf, msg.data(), n);
        buf[n] = '\0';
    }
    return DVA_STATUS_INVALID_VALUE;
}

std::uint32_t diag_status(char *buf, std::uint64_t cap, std::uint64_t *req, const std::string &msg,
                          std::uint32_t status)
{
    diag(buf, cap, req, msg);
    return status;
}

std::uint32_t put_str(dva_value *v, const std::string &s, std::uint64_t *req)
{
    if (v == nullptr || v->type != DVA_VALUE_UTF8) {
        return DVA_STATUS_INVALID_VALUE;
    }
    const std::uint64_t need = s.size() + 1u;
    if (v->data == nullptr || v->byte_capacity < need) {
        if (req != nullptr) {
            *req = need;
        }
        return DVA_STATUS_BUFFER_TOO_SMALL;
    }
    std::memcpy(v->data, s.data(), s.size());
    static_cast<char *>(v->data)[s.size()] = '\0';
    v->element_count = s.size();
    v->byte_size = need;
    return DVA_STATUS_OK;
}

std::uint32_t put_f64(dva_value *v, const double *vals, std::uint64_t n)
{
    if (v == nullptr || v->type != DVA_VALUE_F64) {
        return DVA_STATUS_INVALID_VALUE;
    }
    if (v->data == nullptr || v->byte_capacity < n * sizeof(double)) {
        return DVA_STATUS_BUFFER_TOO_SMALL;
    }
    std::memcpy(v->data, vals, static_cast<std::size_t>(n) * sizeof(double));
    v->element_count = n;
    v->byte_size = n * sizeof(double);
    return DVA_STATUS_OK;
}

// 读小端 u32。
std::uint32_t rd_u32(const unsigned char *p)
{
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8)
            | (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

/// 读并校验整个 `.dvc` 头到 `s`；返回状态码 + 诊断。不读 payload。
std::uint32_t load_header(session *s, char *err, std::uint64_t cap, std::uint64_t *req)
{
    std::ifstream f(s->path, std::ios::binary);
    if (!f) {
        return diag_status(err, cap, req, "无法打开文件（路径或权限问题）",
                           DVA_STATUS_INVALID_VALUE);
    }
    f.seekg(0, std::ios::end);
    const std::uint64_t file_len = static_cast<std::uint64_t>(f.tellg());
    f.seekg(0, std::ios::beg);
    unsigned char head[kFixedHead] = { 0 };
    if (file_len < kFixedHead || !f.read(reinterpret_cast<char *>(head), kFixedHead)) {
        return diag_status(err, cap, req, "文件太短（< 16 字节头）", DVA_STATUS_UNSUPPORTED);
    }
    if (std::memcmp(head, "DVADATA1", 8) != 0) {
        return diag_status(err, cap, req, "magic 不是 DVADATA1", DVA_STATUS_UNSUPPORTED);
    }
    const std::uint32_t header_len = rd_u32(head + 8);
    const std::uint32_t flags = rd_u32(head + 12);
    if (header_len > kHeaderMax) {
        return diag_status(err, cap, req, "header_len 超 1 MiB（不变量 2）",
                           DVA_STATUS_INVALID_VALUE);
    }
    if ((flags & ~1u) != 0) {
        return diag_status(err, cap, req, "flags 有非预留位", DVA_STATUS_INVALID_VALUE);
    }
    if (kFixedHead + header_len > file_len) {
        return diag_status(err, cap, req, "header 越界（不变量 1）", DVA_STATUS_INVALID_VALUE);
    }
    const std::uint64_t payload_len = file_len - kFixedHead - header_len;
    if (kFixedHead + header_len + payload_len != file_len) {
        return diag_status(err, cap, req, "文件长度不等于 16+H+P（不变量 1）",
                           DVA_STATUS_INVALID_VALUE);
    }

    std::string body(header_len, '\0');
    if (header_len > 0 && !f.read(&body[0], static_cast<std::streamsize>(header_len))) {
        return diag_status(err, cap, req, "header 读取失败", DVA_STATUS_INVALID_VALUE);
    }
    json::Document doc;
    json::ParseError pe;
    if (!doc.parse(body, &pe)) {
        return diag_status(err, cap, req, "header JSON 解析失败：" + pe.message,
                           DVA_STATUS_UNSUPPORTED);
    }
    const json::Value root = doc.root();
    if (root.member("schema").number(-1.0) != static_cast<double>(kSchema)) {
        return diag_status(err, cap, req, "schema 不认识（不变量 4）", DVA_STATUS_UNSUPPORTED);
    }
    const json::Value chans = root.member("channels");
    if (!chans.is_array() || chans.size() == 0) {
        return diag_status(err, cap, req, "channels 为空（不变量 5）", DVA_STATUS_INVALID_VALUE);
    }

    s->payload_offset = kFixedHead + header_len;
    s->payload_len = payload_len;
    s->channels.clear();
    std::map<std::string, bool> seen;
    // 收集区间用于重叠检查。
    struct Span
    {
        std::uint64_t a, b;
    };
    std::vector<Span> spans;
    for (std::size_t i = 0; i < chans.size(); ++i) {
        const json::Value c = chans.at(i);
        ChannelMeta m;
        m.name = std::string(c.member("name").string());
        m.unit = std::string(c.member("unit").string());
        const std::string role = std::string(c.member("role").string());
        const std::string kind = std::string(c.member("kind").string());
        if (m.name.empty() || seen.count(m.name) != 0) {
            return diag_status(err, cap, req, "通道名空或重复（不变量 5）",
                               DVA_STATUS_INVALID_VALUE);
        }
        seen[m.name] = true;
        if (role != "vibration" && role != "speed" && role != "torque" && role != "other") {
            return diag_status(err, cap, req, "role 非法：" + role, DVA_STATUS_INVALID_VALUE);
        }
        if (kind == "sync") {
            m.kind = DVA_CH_SYNC;
        } else if (kind == "async") {
            m.kind = DVA_CH_ASYNC;
        } else {
            return diag_status(err, cap, req, "kind 非法：" + kind, DVA_STATUS_INVALID_VALUE);
        }
        m.sample_rate = c.member("fs_hz").number(0.0);
        m.sample_count = static_cast<std::uint64_t>(c.member("count").number(0.0));
        m.offset = static_cast<std::uint64_t>(c.member("offset").number(-1.0));
        if (m.offset % 8 != 0) {
            return diag_status(err, cap, req, m.name + " 的 offset 未 8 字节对齐（不变量 3）",
                               DVA_STATUS_INVALID_VALUE);
        }
        if (m.offset + m.sample_count * 8 > payload_len) {
            return diag_status(err, cap, req, m.name + " 越界（不变量 3）",
                               DVA_STATUS_INVALID_VALUE);
        }
        spans.push_back({ m.offset, m.offset + m.sample_count * 8 });
        s->channels.push_back(std::move(m));
    }
    // 区间互不重叠（不变量 3）。
    for (std::size_t i = 0; i < spans.size(); ++i) {
        for (std::size_t j = i + 1; j < spans.size(); ++j) {
            const auto &a = spans[i];
            const auto &b = spans[j];
            if (a.a < b.b && b.a < a.b) {
                return diag_status(err, cap, req, "通道区间重叠（不变量 3）",
                                   DVA_STATUS_INVALID_VALUE);
            }
        }
    }
    // 稳定 name/unit 存储（desc 指针有效期 = 实例）。
    s->names.clear();
    s->units.clear();
    for (const ChannelMeta &m : s->channels) {
        s->names.push_back(m.name);
        s->units.push_back(m.unit);
    }
    return DVA_STATUS_OK;
}

std::uint32_t op_probe(const dva_value *in, std::uint32_t in_n, dva_value *out, std::uint32_t out_n,
                       char *err, std::uint64_t cap, std::uint64_t *req)
{
    const dva_value *path = find_input(in, in_n, "path");
    if (path == nullptr || path->type != DVA_VALUE_UTF8 || path->data == nullptr) {
        return diag(err, cap, req, "缺少参数 path");
    }
    dva_value *fmt = find_output(out, out_n, "format");
    dva_value *ver = find_output(out, out_n, "sdk_version");
    dva_value *reason = find_output(out, out_n, "reason");
    if (fmt == nullptr || ver == nullptr) {
        return diag(err, cap, req, "io.probe 需要 format / sdk_version 输出（UTF8）");
    }
    session probe;
    probe.path.assign(static_cast<const char *>(path->data), path->byte_size);
    const std::uint32_t st = load_header(&probe, err, cap, req);
    if (st != DVA_STATUS_OK) {
        if (reason != nullptr) {
            put_str(reason, "不是合法的 .dvc 文件", nullptr);
        }
        return st;
    }
    put_str(fmt, "dvc", req);
    put_str(ver, "", req); // 无 SDK
    return DVA_STATUS_OK;
}

std::uint32_t op_open(session *s, const dva_value *in, std::uint32_t in_n, dva_value *out,
                      std::uint32_t out_n, char *err, std::uint64_t cap, std::uint64_t *req)
{
    if (s->st == state::open) {
        return diag(err, cap, req, "同一实例重复 io.open");
    }
    const dva_value *path = find_input(in, in_n, "path");
    if (path == nullptr || path->type != DVA_VALUE_UTF8 || path->data == nullptr) {
        return diag(err, cap, req, "缺少参数 path");
    }
    dva_value *file = find_output(out, out_n, "file");
    if (file == nullptr || file->type != DVA_VALUE_F64
        || file->byte_capacity < 5u * sizeof(double)) {
        return diag(err, cap, req, "io.open 需要 file 输出（F64[5]）");
    }
    s->path.assign(static_cast<const char *>(path->data), path->byte_size);
    const std::uint32_t st = load_header(s, err, cap, req);
    if (st != DVA_STATUS_OK) {
        return st;
    }
    s->st = state::open;
    // file = [sample_rate, duration_s, start_store_time_days, native_channel_count, flags]
    double meta[5] = { 0.0, 0.0, 0.0, static_cast<double>(s->channels.size()), 0.0 };
    for (const ChannelMeta &m : s->channels) {
        if (m.kind == DVA_CH_SYNC && m.sample_rate > 0.0) {
            meta[0] = m.sample_rate;
            meta[1] = static_cast<double>(m.sample_count) / m.sample_rate;
            break;
        }
    }
    put_f64(file, meta, 5);
    // sdk_version 输出（可选）。
    dva_value *ver = find_output(out, out_n, "sdk_version");
    if (ver != nullptr) {
        put_str(ver, "", req);
    }
    return DVA_STATUS_OK;
}

std::uint32_t op_channels(session *s, dva_value *out, std::uint32_t out_n, char *err,
                          std::uint64_t cap, std::uint64_t *req)
{
    if (s->st != state::open) {
        return diag(err, cap, req, "io.channels 需要先 io.open");
    }
    dva_value *o = find_output(out, out_n, "channels");
    if (o == nullptr || o->type != DVA_VALUE_BYTES) {
        return diag(err, cap, req, "io.channels 需要 channels 输出（BYTES）");
    }
    const std::uint64_t need_bytes =
            static_cast<std::uint64_t>(s->channels.size()) * sizeof(dva_channel_desc);
    if (o->data == nullptr || o->byte_capacity < need_bytes) {
        // 两段式：先回填**所需**（element_count 与 byte_size 都要——上层按
        // byte_size 分配缓冲，只填 element_count 会让它分到 0 字节）。
        o->element_count = s->channels.size();
        o->byte_size = need_bytes;
        if (req != nullptr) {
            *req = need_bytes;
        }
        return DVA_STATUS_BUFFER_TOO_SMALL;
    }
    auto *arr = static_cast<dva_channel_desc *>(o->data);
    for (std::size_t i = 0; i < s->channels.size(); ++i) {
        const ChannelMeta &m = s->channels[i];
        dva_channel_desc &d = arr[i];
        std::memset(&d, 0, sizeof(d));
        d.struct_size = sizeof(dva_channel_desc);
        d.kind = m.kind;
        d.sample_type = DVA_SAMPLE_F64;
        d.flags = DVA_CHANNEL_DESC_NAME_UTF8;
        d.name = s->names[i].c_str();
        d.unit = s->units[i].empty() ? nullptr : s->units[i].c_str();
        d.sample_rate = m.sample_rate;
        d.sample_count = m.sample_count;
        d.native_index = i;
    }
    o->element_count = s->channels.size();
    o->byte_size = need_bytes;
    return DVA_STATUS_OK;
}

std::uint32_t op_close(session *s, char * /*err*/, std::uint64_t /*cap*/, std::uint64_t *req)
{
    if (req != nullptr) {
        *req = 0;
    }
    s->st = state::closed;
    s->channels.clear();
    s->names.clear();
    s->units.clear();
    return DVA_STATUS_OK;
}

bool read_index(const dva_value *v, std::uint64_t *out)
{
    if (v == nullptr || v->type != DVA_VALUE_F64 || v->element_count < 1 || v->data == nullptr) {
        return false;
    }
    const double d = static_cast<const double *>(v->data)[0];
    if (!(d >= 0.0) || d != static_cast<double>(static_cast<std::uint64_t>(d))) {
        return false;
    }
    *out = static_cast<std::uint64_t>(d);
    return true;
}

std::uint32_t op_read(session *s, const dva_value *in, std::uint32_t in_n, dva_value *out,
                      std::uint32_t out_n, char *err, std::uint64_t cap, std::uint64_t *req)
{
    if (s->st != state::open) {
        return diag(err, cap, req, "io.read 需要先 io.open");
    }
    std::uint64_t ch = 0, start = 0, count = 0;
    if (!read_index(find_input(in, in_n, "channel"), &ch)
        || !read_index(find_input(in, in_n, "start"), &start)
        || !read_index(find_input(in, in_n, "count"), &count)) {
        return diag(err, cap, req, "channel/start/count 必须是整数值 F64[1]");
    }
    if (ch >= s->channels.size()) {
        return diag(err, cap, req, "channel 越界");
    }
    const ChannelMeta &m = s->channels[ch];
    if (start >= m.sample_count) {
        return diag(err, cap, req, "start 超出样本数");
    }
    if (count == 0) {
        return diag(err, cap, req, "count 必须 >= 1");
    }
    const std::uint64_t want = (count < m.sample_count - start) ? count : (m.sample_count - start);
    dva_value *samples = find_output(out, out_n, "samples");
    if (samples == nullptr || samples->type != DVA_VALUE_F64) {
        return diag(err, cap, req, "io.read 需要 samples 输出（F64）");
    }
    if (samples->data == nullptr || samples->byte_capacity < want * sizeof(double)) {
        samples->element_count = want; // 所需
        if (req != nullptr) {
            *req = want * sizeof(double);
        }
        return DVA_STATUS_BUFFER_TOO_SMALL;
    }
    std::ifstream f(s->path, std::ios::binary);
    if (!f) {
        return diag(err, cap, req, "无法重新打开文件");
    }
    const std::uint64_t byte_off = s->payload_offset + m.offset + start * 8;
    f.seekg(static_cast<std::streamoff>(byte_off), std::ios::beg);
    if (!f.read(static_cast<char *>(samples->data), static_cast<std::streamsize>(want * 8))) {
        return diag(err, cap, req, "读取失败（文件被截断？）");
    }
    samples->element_count = want;
    samples->byte_size = want * 8;
    // 只读格式：不提供时间戳（ASYNC 通道在 .dvc 里也按等间隔 fs 处理，首版无独立 ts）。
    dva_value *ts = find_output(out, out_n, "timestamps");
    if (ts != nullptr) {
        ts->element_count = 0;
        ts->byte_size = 0;
    }
    return (want < count) ? DVA_STATUS_PARTIAL : DVA_STATUS_OK;
}

std::uint32_t dispatch(void *instance, const char *op_id, const dva_value *in, std::uint32_t in_n,
                       dva_value *out, std::uint32_t out_n, char *err, std::uint64_t cap,
                       std::uint64_t *req)
{
    if (req != nullptr) {
        *req = 0;
    }
    const std::string op(op_id == nullptr ? "" : op_id);
    if (op == "io.probe") {
        return op_probe(in, in_n, out, out_n, err, cap, req);
    }
    auto *s = static_cast<session *>(instance);
    if (op == "io.open") {
        return op_open(s, in, in_n, out, out_n, err, cap, req);
    }
    if (op == "io.channels") {
        return op_channels(s, out, out_n, err, cap, req);
    }
    if (op == "io.read") {
        return op_read(s, in, in_n, out, out_n, err, cap, req);
    }
    if (op == "io.close") {
        return op_close(s, err, cap, req);
    }
    return DVA_STATUS_UNSUPPORTED;
}

std::uint32_t DVA_CALL create_instance(void *, void **out_instance, char *err, std::uint64_t cap,
                                       std::uint64_t *req)
{
    if (req != nullptr) {
        *req = 0;
    }
    if (out_instance == nullptr) {
        return DVA_STATUS_INVALID_ARGUMENT;
    }
    *out_instance = new (std::nothrow) session();
    if (*out_instance == nullptr) {
        return diag_status(err, cap, req, "无法分配会话对象", DVA_STATUS_INTERNAL_ERROR);
    }
    return DVA_STATUS_OK;
}

std::uint32_t DVA_CALL destroy_instance(void *instance, char *, std::uint64_t, std::uint64_t *req)
{
    if (req != nullptr) {
        *req = 0;
    }
    delete static_cast<session *>(instance);
    return DVA_STATUS_OK;
}

} // namespace
} // namespace io_dvc
} // namespace dva

extern "C" DVA_ABI_EXPORT std::uint32_t DVA_CALL dva_module_entry(std::uint32_t host_major,
                                                                  std::uint32_t host_minor,
                                                                  dva_module_api *out_api)
{
    if (out_api == nullptr || out_api->struct_size < DVA_ABI_API_V1_0_SIZE) {
        return DVA_STATUS_INVALID_ARGUMENT;
    }
    if (host_major != DVA_ABI_MAJOR || !DVA_ABI_HOST_MINOR_ACCEPTED(host_minor)) {
        return DVA_STATUS_ABI_MISMATCH;
    }
    const std::uint32_t capacity = out_api->struct_size;
    std::memset(out_api, 0, sizeof(dva_module_api));
    out_api->struct_size = (capacity < static_cast<std::uint32_t>(sizeof(dva_module_api)))
            ? capacity
            : static_cast<std::uint32_t>(sizeof(dva_module_api));
    out_api->abi_major = DVA_ABI_MAJOR;
    out_api->abi_minor = DVA_ABI_MINOR;
    out_api->module_id = "io.dvc";
    out_api->module_version = "0.1.0-c5";
    out_api->invoke = &dva::io_dvc::dispatch;
    if (capacity >= DVA_ABI_API_V1_2_SIZE) {
        out_api->create_instance = &dva::io_dvc::create_instance;
        out_api->destroy_instance = &dva::io_dvc::destroy_instance;
    }
    return DVA_STATUS_OK;
}
