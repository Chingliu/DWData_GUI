// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// mock io 插件（P3-S2 的 L2 测试夹具）
//
// 为什么需要它：bridge 的 7 项数据面缺口（多入多出、命名参数、通道描述符翻译、
// 两段式、PARTIAL、实例绑定）必须有可证伪的测试，而真实 SDK 在 CI 上不可用
// （无 SDK、无大样本）。这个插件用固定数据实现同样的 5 个 op，让 bridge 的每条
// 规则都能被单独验证。
//
// 它**不是**产品插件：放在 tests/fixtures 下，不受 check_io_contract.py 的
// op 清单约束（那个只扫 plugins/io.dxd/src）。
//
// 数据形状故意与真实样本同构：
//   ch0  sync  100 点，fs=1000 Hz，时间戳可由 index/fs 重建
//   ch1  async  20 点，时间戳非等间隔

// 必须在 include 之前：Windows 上 DVA_ABI_EXPORT 只有定义了它才是 dllexport，
// 否则 CXX_VISIBILITY_PRESET hidden 会让 dva_module_entry 也隐藏，宿主找不到入口。
#define DVA_ABI_BUILDING_PLUGIN 1

#include "dva/abi/dva_abi.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

constexpr std::uint32_t kSyncCount = 100;
constexpr std::uint32_t kAsyncCount = 20;
constexpr double kSampleRate = 1000.0;

struct state_t
{
    bool opened = false;
    // 故意做成"上次读到的位置"，用于验证重复调用幂等
    std::uint64_t last_start = 0;
};

state_t g_state;

const char *const kSyncName = "振动-水平";
const char *const kSyncUnit = "g";
const char *const kAsyncName = "转速";
const char *const kAsyncUnit = "rpm";

double sync_value(std::uint32_t i)
{
    return 0.5 * std::sin(0.1 * static_cast<double>(i));
}

/// 异步通道时间戳：非等间隔（与真实转速通道同构）。
double async_ts(std::uint32_t i)
{
    return 0.05 * static_cast<double>(i) + 0.002 * static_cast<double>(i % 3);
}

double async_value(std::uint32_t i)
{
    return 1000.0 + 10.0 * static_cast<double>(i);
}

/// 按 name 找输入参数（契约 §4.2：命名参数，不依赖顺序）。
const dva_value *find_input(const dva_value *in, std::uint32_t n, const char *name)
{
    if (in == nullptr || name == nullptr) {
        return nullptr;
    }
    for (std::uint32_t i = 0; i < n; ++i) {
        if (in[i].name != nullptr && std::strcmp(in[i].name, name) == 0) {
            return &in[i];
        }
    }
    return nullptr;
}

std::uint32_t fail(char *buf, std::uint64_t cap, const char *msg)
{
    if (buf != nullptr && cap > 0) {
        std::snprintf(buf, static_cast<std::size_t>(cap), "%s", msg);
    }
    return DVA_STATUS_INVALID_VALUE;
}

bool read_u64(const dva_value *v, std::uint64_t *out)
{
    if (v == nullptr || v->type != DVA_VALUE_F64 || v->element_count < 1 || v->data == nullptr) {
        return false;
    }
    const double d = static_cast<const double *>(v->data)[0];
    // 契约 §5.4.1 第 1 步：必须是整数值。
    if (!std::isfinite(d) || d < 0.0 || std::floor(d) != d) {
        return false;
    }
    *out = static_cast<std::uint64_t>(d);
    return true;
}

std::uint32_t write_utf8(const dva_value &out, const char *text)
{
    const std::size_t n = std::strlen(text);
    if (out.data == nullptr || out.byte_capacity < n) {
        return DVA_STATUS_BUFFER_TOO_SMALL;
    }
    std::memcpy(out.data, text, n);
    return DVA_STATUS_OK;
}

// ---------------------------------------------------------------- ops

std::uint32_t op_probe(const dva_value *in, std::uint32_t in_n, dva_value *out, std::uint32_t out_n,
                       char *err, std::uint64_t err_cap)
{
    (void)in;
    (void)in_n;
    if (out_n < 3) {
        return fail(err, err_cap, "io.probe 需要 3 路输出");
    }
    if (write_utf8(out[0], "mock") != DVA_STATUS_OK) {
        return DVA_STATUS_BUFFER_TOO_SMALL;
    }
    if (write_utf8(out[1], "0.0.1") != DVA_STATUS_OK) {
        return DVA_STATUS_BUFFER_TOO_SMALL;
    }
    if (out[2].data != nullptr && out[2].byte_capacity > 0) {
        std::memcpy(out[2].data, "", 1);
    }
    return DVA_STATUS_OK;
}

std::uint32_t op_open(const dva_value *in, std::uint32_t in_n, dva_value *out, std::uint32_t out_n,
                      char *err, std::uint64_t err_cap)
{
    if (g_state.opened) {
        return fail(err, err_cap, "同一实例重复 io.open");
    }
    if (find_input(in, in_n, "path") == nullptr) {
        return fail(err, err_cap, "缺少参数 path");
    }
    // 查**容量**不是 element_count：输出侧的 element_count 由插件回填，
    // 调用方给的是 byte_capacity（writable_f64 里 element_count 初始为 0）。
    if (out_n < 1 || out[0].type != DVA_VALUE_F64 || out[0].data == nullptr
        || out[0].byte_capacity < 5u * sizeof(double)) {
        return fail(err, err_cap, "io.open 需要 1 路 F64[5] 输出");
    }
    double *f = static_cast<double *>(out[0].data);
    f[0] = kSampleRate;
    f[1] = 0.1; // duration_s
    f[2] = 45000.0; // start_store_time_days（不透明值）
    f[3] = 2.0; // native_channel_count
    f[4] = 0.0; // flags
    // 必须回填实际写入量：宿主读的是 element_count / byte_size，不是你的容量。
    out[0].element_count = 5;
    out[0].byte_size = 5u * sizeof(double);
    g_state.opened = true;
    return DVA_STATUS_OK;
}

std::uint32_t op_channels(dva_value *out, std::uint32_t out_n, char *err, std::uint64_t err_cap)
{
    if (!g_state.opened) {
        return fail(err, err_cap, "io.channels 需要先 io.open");
    }
    if (out_n < 1) {
        return fail(err, err_cap, "io.channels 需要 1 路输出");
    }

    dva_value &o = out[0];
    const std::size_t need = 2u * sizeof(dva_channel_desc);
    if (o.data == nullptr || o.byte_capacity < need) {
        // 两段式：回填所需量，载荷不动（ABI-SPEC §5.5）
        o.element_count = 2;
        o.byte_size = need;
        return DVA_STATUS_BUFFER_TOO_SMALL;
    }

    dva_channel_desc *d = static_cast<dva_channel_desc *>(o.data);
    std::memset(d, 0, need);

    d[0].struct_size = static_cast<std::uint32_t>(sizeof(dva_channel_desc));
    d[0].kind = DVA_CH_SYNC;
    d[0].sample_type = DVA_SAMPLE_F64;
    d[0].flags = DVA_CHANNEL_DESC_NAME_UTF8;
    d[0].name = kSyncName;
    d[0].unit = kSyncUnit;
    d[0].sample_rate = kSampleRate;
    d[0].sample_count = kSyncCount;
    d[0].native_index = 7; // 故意不等于 id：验证 native_index 不是数组下标

    d[1].struct_size = static_cast<std::uint32_t>(sizeof(dva_channel_desc));
    d[1].kind = DVA_CH_ASYNC;
    d[1].sample_type = DVA_SAMPLE_F64;
    d[1].flags = DVA_CHANNEL_DESC_NAME_UTF8 | DVA_CHANNEL_DESC_HAS_TIMESTAMPS;
    d[1].name = kAsyncName;
    d[1].unit = kAsyncUnit;
    d[1].sample_rate = 0.0; // 异步通道不给平均值，避免被误用
    d[1].sample_count = kAsyncCount;
    d[1].native_index = 9;

    o.element_count = 2;
    o.byte_size = need;
    return DVA_STATUS_OK;
}

std::uint32_t op_read(const dva_value *in, std::uint32_t in_n, dva_value *out, std::uint32_t out_n,
                      char *err, std::uint64_t err_cap)
{
    if (!g_state.opened) {
        return fail(err, err_cap, "io.read 需要先 io.open");
    }

    std::uint64_t channel = 0;
    std::uint64_t start = 0;
    std::uint64_t count = 0;
    if (!read_u64(find_input(in, in_n, "channel"), &channel)) {
        return fail(err, err_cap, "参数 channel 缺失或不是整数");
    }
    if (!read_u64(find_input(in, in_n, "start"), &start)) {
        return fail(err, err_cap, "参数 start 缺失或不是整数");
    }
    if (!read_u64(find_input(in, in_n, "count"), &count) || count == 0) {
        return fail(err, err_cap, "参数 count 缺失、不是整数或为 0");
    }

    const std::uint64_t total = (channel == 0) ? kSyncCount : (channel == 1) ? kAsyncCount : 0;
    if (channel > 1) {
        return fail(err, err_cap, "channel 越界");
    }
    if (start >= total) {
        return fail(err, err_cap, "start 越界");
    }

    // 契约 §5.4.1 第 3 步：want 是唯一决定"读多少"的地方
    const std::uint64_t want = (count < total - start) ? count : (total - start);
    const bool needs_ts = (channel == 1);

    if (out_n < 1 || out[0].data == nullptr) {
        return fail(err, err_cap, "io.read 需要 1 路 samples 输出");
    }
    if (out[0].byte_capacity < want * sizeof(double)) {
        out[0].element_count = want;
        out[0].byte_size = want * sizeof(double);
        return DVA_STATUS_BUFFER_TOO_SMALL;
    }
    if (needs_ts) {
        // 样本与时间戳**原子失败**：任一容量不足就整体 BUFFER_TOO_SMALL
        if (out_n < 2 || out[1].data == nullptr || out[1].byte_capacity < want * sizeof(double)) {
            out[0].element_count = want;
            out[0].byte_size = want * sizeof(double);
            if (out_n >= 2) {
                out[1].element_count = want;
                out[1].byte_size = want * sizeof(double);
            }
            return DVA_STATUS_BUFFER_TOO_SMALL;
        }
    }

    double *samples = static_cast<double *>(out[0].data);
    for (std::uint64_t i = 0; i < want; ++i) {
        const std::uint32_t idx = static_cast<std::uint32_t>(start + i);
        samples[i] = (channel == 0) ? sync_value(idx) : async_value(idx);
    }
    out[0].element_count = want;
    out[0].byte_size = want * sizeof(double);

    if (needs_ts) {
        double *ts = static_cast<double *>(out[1].data);
        for (std::uint64_t i = 0; i < want; ++i) {
            ts[i] = async_ts(static_cast<std::uint32_t>(start + i));
        }
        out[1].element_count = want;
        out[1].byte_size = want * sizeof(double);
    } else if (out_n >= 2) {
        // 同步通道不传时间戳（F-3：可由 index/fs 逐位重建）
        out[1].element_count = 0;
        out[1].byte_size = 0;
    }

    g_state.last_start = start;
    // want < count → PARTIAL（读了但没读全），不是 BUFFER_TOO_SMALL
    return (want < count) ? DVA_STATUS_PARTIAL : DVA_STATUS_OK;
}

std::uint32_t op_close(char *err, std::uint64_t err_cap)
{
    (void)err;
    (void)err_cap;
    g_state.opened = false; // 幂等：重复 close 也返回 OK
    return DVA_STATUS_OK;
}

std::uint32_t dispatch(void *instance, const char *op_id, const dva_value *in, std::uint32_t in_n,
                       dva_value *out, std::uint32_t out_n, char *err, std::uint64_t err_cap,
                       std::uint64_t *err_req)
{
    (void)instance;
    if (err_req != nullptr) {
        *err_req = 0;
    }
    if (op_id == nullptr) {
        return fail(err, err_cap, "op_id 为空");
    }
    if (std::strcmp(op_id, "io.probe") == 0) {
        return op_probe(in, in_n, out, out_n, err, err_cap);
    }
    if (std::strcmp(op_id, "io.open") == 0) {
        return op_open(in, in_n, out, out_n, err, err_cap);
    }
    if (std::strcmp(op_id, "io.channels") == 0) {
        return op_channels(out, out_n, err, err_cap);
    }
    if (std::strcmp(op_id, "io.read") == 0) {
        return op_read(in, in_n, out, out_n, err, err_cap);
    }
    if (std::strcmp(op_id, "io.close") == 0) {
        return op_close(err, err_cap);
    }
    return DVA_STATUS_UNSUPPORTED;
}

std::uint32_t DVA_CALL mock_create(void *host_context, void **out_instance, char *err,
                                   std::uint64_t err_cap, std::uint64_t *err_req)
{
    (void)host_context;
    (void)err;
    (void)err_cap;
    if (err_req != nullptr) {
        *err_req = 0;
    }
    if (out_instance == nullptr) {
        return DVA_STATUS_INVALID_ARGUMENT;
    }
    *out_instance = &g_state;
    return DVA_STATUS_OK;
}

std::uint32_t DVA_CALL mock_destroy(void *instance, char *err, std::uint64_t err_cap,
                                    std::uint64_t *err_req)
{
    (void)err;
    (void)err_cap;
    if (err_req != nullptr) {
        *err_req = 0;
    }
    if (instance != nullptr) {
        g_state.opened = false;
    }
    return DVA_STATUS_OK;
}

} // namespace

extern "C" DVA_ABI_EXPORT std::uint32_t DVA_CALL dva_module_entry(std::uint32_t host_major,
                                                                  std::uint32_t host_minor,
                                                                  dva_module_api *out_api)
{
    if (out_api == nullptr || out_api->struct_size < DVA_ABI_API_V1_0_SIZE) {
        return DVA_STATUS_INVALID_ARGUMENT;
    }
    if (host_major != DVA_ABI_MAJOR) {
        return DVA_STATUS_ABI_MISMATCH;
    }
    if (!DVA_ABI_HOST_MINOR_ACCEPTED(host_minor)) {
        return DVA_STATUS_ABI_MISMATCH;
    }

    const std::uint32_t capacity = out_api->struct_size;
    std::memset(out_api, 0, sizeof(dva_module_api));
    out_api->struct_size = (capacity < static_cast<std::uint32_t>(sizeof(dva_module_api)))
            ? capacity
            : static_cast<std::uint32_t>(sizeof(dva_module_api));
    out_api->abi_major = DVA_ABI_MAJOR;
    out_api->abi_minor = DVA_ABI_MINOR;
    out_api->module_id = "test.io.mock";
    out_api->module_version = "0.1.0";
    out_api->invoke = &dispatch;
    if (capacity >= DVA_ABI_API_V1_1_SIZE) {
        out_api->invoke_ex = nullptr; // mock 不支持取消：能力声明要诚实
    }
    if (capacity >= DVA_ABI_API_V1_2_SIZE) {
        out_api->create_instance = &mock_create;
        out_api->destroy_instance = &mock_destroy;
    }
    return DVA_STATUS_OK;
}
