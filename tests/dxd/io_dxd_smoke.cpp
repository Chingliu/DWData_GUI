// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// io.dxd 真实数据冒烟测试（P3-S3 的 L4 层）
//
// 为什么单独一层：`.dxd` 是专有格式，**无法合成**（SDK 只读不写），所以这一层
// 只能跑在"有 SDK + 有真实样本"的机器上。CI 上没有，用 `dxd` 标签跳过
// （设计 §10.3 的边界）。
//
// 用法：
//   DVA_DXD_SDK_PATH=<sdk 目录> ./dva_io_dxd_smoke <插件路径> <样本路径>
//
// 验证的是 F-1/F-2/F-3 三条实测事实在**插件实现**里是否仍成立：
//   - 4 个通道（3 振动 + 1 转速），转速只有 1567 点
//   - 转速通道 rc=10 但数据有效（§4.7.1 的判定表放行）
//   - 同步通道不传时间戳（F-3：可由 index/fs 重建）

#include "dva/bridge/PluginHost.h"
#include "dva/bridge/Value.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

using namespace dva::bridge;

/// ctest 的 SKIP 返回码。**必须用真 SKIP 而不是"返回 0 + 打印 [SKIP]"**：
/// 后者在 ctest 眼里就是 Passed，于是"没有 SDK 的机器"会把 dxd 套件报成绿，
/// p3_gates.py 的"全 SKIP 即未执行"判定也永远不会触发（设计 §11.3 第 7 步）。
constexpr int kSkip = 77;

int failures = 0;

void check(bool ok, const char *what)
{
    if (!ok) {
        std::printf("[FAIL] %s\n", what);
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

/// io.read 的三个整数入参。与 tests/contract/io_data_plane.cpp 的同名结构同理：
/// 三个裸整数相邻时"传反"编译期不成立，测试却会静默测到别的区间。
struct read_req
{
    int channel = 0;
    std::uint64_t start = 0;
    std::uint64_t count = 0;
};

std::vector<double> read_samples(const plugin_ref &p, void *inst, const read_req &req,
                                 std::vector<double> *ts, invoke_reply *out_reply)
{
    const double ch = static_cast<double>(req.channel);
    const double st = static_cast<double>(req.start);
    const double ct = static_cast<double>(req.count);
    std::vector<value> in;
    in.push_back(value::from_f64("channel", &ch, 1));
    in.push_back(value::from_f64("start", &st, 1));
    in.push_back(value::from_f64("count", &ct, 1));

    std::vector<double> samples(static_cast<std::size_t>(req.count), -12345.0);
    std::vector<value> out;
    out.push_back(value::writable_f64("samples", samples.data(), samples.size()));
    if (ts != nullptr) {
        ts->assign(static_cast<std::size_t>(req.count), -12345.0);
        out.push_back(value::writable_f64("timestamps", ts->data(), ts->size()));
    }
    *out_reply = invoke(p, inst, "io.read", in, out);
    return samples;
}

} // namespace

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 3) {
        std::printf("用法：%s <io.dxd 插件路径> <样本.dxd 路径>\n", argv[0]);
        return 2;
    }

    plugin_host host;
    load_result lr = host.load(argv[1]);
    if (!lr.ok) {
        std::printf("[SKIP] 无法加载插件：%s\n", lr.error.c_str());
        return kSkip; // 插件缺失不算失败（CI 上正常）
    }
    const std::vector<plugin_ref> all = host.plugins();
    const plugin_ref p = all.back();
    instance_result ir = create_instance(p);
    if (!ir.ok) {
        std::printf("[FAIL] create_instance：%s\n", ir.error.c_str());
        return 1;
    }
    void *inst = ir.instance->handle();

    // ---- probe ----
    {
        std::vector<value> in;
        in.push_back(value::owned_utf8("path", argv[2]));
        char fmt_buf[32] = { 0 };
        char ver_buf[32] = { 0 };
        char why_buf[256] = { 0 };
        std::vector<value> out;
        out.push_back(value::writable_utf8("format", fmt_buf, sizeof(fmt_buf) - 1));
        out.push_back(value::writable_utf8("sdk_version", ver_buf, sizeof(ver_buf) - 1));
        out.push_back(value::writable_utf8("reason", why_buf, sizeof(why_buf) - 1));
        invoke_reply r = invoke(p, inst, "io.probe", in, out);
        if (r.status == DVA_STATUS_UNSUPPORTED) {
            std::printf("[SKIP] SDK 不可用：%s\n", why_buf);
            return kSkip;
        }
        check(r.ok(), "probe：OK");
        check(std::strcmp(fmt_buf, "dxd") == 0, "probe：format = dxd");
        std::printf("       sdk_version = %s\n", ver_buf);
    }

    // ---- open ----
    std::vector<double> file(5, 0.0);
    {
        std::vector<value> in;
        in.push_back(value::owned_utf8("path", argv[2]));
        std::vector<value> out;
        out.push_back(value::writable_f64("file", file.data(), file.size()));
        invoke_reply r = invoke(p, inst, "io.open", in, out);
        if (!r.ok()) {
            std::printf("[FAIL] open：%s\n", r.error.c_str());
            return 1;
        }
        std::printf("       fs=%.1f duration=%.3f start_days=%.6f\n", file[0], file[1], file[2]);
        check(std::fabs(file[0] - 25600.0) < 1e-6, "open：文件采样率 25600 Hz（F-1）");
    }

    // ---- channels 两段式 ----
    std::vector<unsigned char> desc_buf;
    {
        std::vector<value> out;
        out.push_back(value::writable_bytes("channels", nullptr, 0));
        invoke_reply r1 = invoke(p, inst, "io.channels", {}, out);
        check(r1.status == DVA_STATUS_BUFFER_TOO_SMALL, "channels：第一段 BUFFER_TOO_SMALL");
        const std::size_t need = r1.outputs.empty() ? 0 : r1.outputs[0].byte_size();
        desc_buf.assign(need, 0);
        std::vector<value> out2;
        out2.push_back(value::writable_bytes("channels", desc_buf.data(), desc_buf.size()));
        invoke_reply r2 = invoke(p, inst, "io.channels", {}, out2);
        check(r2.ok(), "channels：第二段 OK");
    }

    const auto *d = reinterpret_cast<const dva_channel_desc *>(desc_buf.data());
    const std::size_t n = desc_buf.size() / sizeof(dva_channel_desc);
    std::printf("       通道数 = %zu\n", n);
    check(n == 4, "channels：4 个通道（F-1：3 振动 + 1 转速）");

    if (n == 4) {
        check(std::strcmp(d[0].name, "中减输入水平") == 0, "channels：ch0 名字 UTF-8 正确");
        check(d[0].kind == DVA_CH_SYNC, "channels：ch0 是 SYNC");
        check(d[0].sample_count == 7680000, "channels：ch0 7,680,000 点（F-1）");
        check((d[0].flags & DVA_CHANNEL_DESC_HAS_TIMESTAMPS) == 0,
              "channels：同步通道不置 HAS_TIMESTAMPS（F-3）");

        check(d[3].kind == DVA_CH_ASYNC, "channels：ch3（转速）是 ASYNC");
        check(d[3].sample_count == 1567, "channels：ch3 只有 1,567 点（F-1：多速率混合）");
        check((d[3].flags & DVA_CHANNEL_DESC_HAS_TIMESTAMPS) != 0,
              "channels：异步通道置 HAS_TIMESTAMPS");
    }

    // ---- read 同步通道：不传时间戳 ----
    {
        invoke_reply r;
        std::vector<double> s = read_samples(p, inst, { 0, 0, 10 }, nullptr, &r);
        check(r.ok(), "read：ch0 读 10 点 → OK");
        check(s[0] == -12345.0 ? false : true, "read：样本确实写入");
        std::printf("       ch0[0..2] = %.6f %.6f %.6f\n", s[0], s[1], s[2]);
    }

    // ---- read 尾部 → PARTIAL ----
    {
        invoke_reply r;
        std::vector<double> s = read_samples(p, inst, { 0, 7679995, 10 }, nullptr, &r);
        check(r.status == DVA_STATUS_PARTIAL, "read：ch0 尾部请求 → PARTIAL");
        check(!r.outputs.empty() && r.outputs[0].element_count() == 5,
              "read：PARTIAL 时 element_count = 5（实际读到的）");
    }

    // ---- read 异步通道：rc=10 被接受，带时间戳 ----
    {
        invoke_reply r;
        std::vector<double> ts;
        std::vector<double> s = read_samples(p, inst, { 3, 0, 10 }, &ts, &r);
        check(r.ok(), "read：ch3（异步）读 10 点 → OK（rc=10 被判定表放行）");
        check(r.outputs.size() == 2 && r.outputs[1].element_count() == 10,
              "read：ch3 回填了 10 个时间戳");
        if (r.outputs.size() == 2) {
            const double dt1 = ts[1] - ts[0];
            const double dt2 = ts[2] - ts[1];
            check(std::fabs(dt1 - dt2) > 1e-9, "read：ch3 时间戳非等间隔（F-1）");
            std::printf("       ch3 ts[0..2] = %.6f %.6f %.6f\n", ts[0], ts[1], ts[2]);
        }
    }

    // ---- read 越界 → INVALID_VALUE ----
    {
        invoke_reply r;
        std::vector<double> s = read_samples(p, inst, { 0, 7680000, 10 }, nullptr, &r);
        check(r.status == DVA_STATUS_INVALID_VALUE, "read：start == sample_count → INVALID_VALUE");
    }

    if (failures == 0) {
        std::printf("\nIO_DXD_SMOKE_PASSED\n");
        return 0;
    }
    std::printf("\nIO_DXD_SMOKE_FAILED: %d\n", failures);
    return 1;
}
