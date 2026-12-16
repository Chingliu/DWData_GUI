// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// io.dvc 读回测试（C5，K8）：Python 写的合法 `.dvc` 逐点相等 + 5 类畸形全部拒绝。
//
// **为什么必须有这条**：`.dvc` 是"转换程序（Python）→ 产品（C++ 插件）"的唯一契约，
// 两边各写一遍。只测一边 = 自证。这里用 `tools/dvc_format.py` 写出的 `valid.dvc`
// 喂给 C++ 插件读，逐点比；再基于它的字节构造 5 类畸形，逐一证明读侧**拒绝**。
//
// 用法：`dva_io_dvc_read <dva_io_dvc 插件路径> <valid.dvc 路径>`
// 退出码：0 全过；1 有断言失败；2 用法错；77 插件缺失（ctest SKIP）。

#include "dva/bridge/PluginHost.h"
#include "dva/bridge/Value.h"
#include "dva/abi/dva_abi.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace {

using namespace dva::bridge;

constexpr int kSkip = 77;
int failures = 0;

void check(bool ok, const char *what)
{
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) {
        ++failures;
    }
}

std::vector<char> read_file(const std::string &path)
{
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) {
        return {};
    }
    const std::streamsize n = f.tellg();
    std::vector<char> buf(static_cast<std::size_t>(n));
    f.seekg(0);
    f.read(buf.data(), n);
    return buf;
}

void write_file(const std::string &path, const std::vector<char> &buf)
{
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(buf.data(), static_cast<std::streamsize>(buf.size()));
}

/// probe 一个路径，返回状态码（用插件）。valid=false 时 plugin 会 load_header 失败。
std::uint32_t probe(plugin_ref p, void *inst, const std::string &path)
{
    std::vector<value> in;
    in.push_back(value::owned_utf8("path", path));
    char fmt[32] = { 0 };
    char ver[32] = { 0 };
    char why[256] = { 0 };
    std::vector<value> out;
    out.push_back(value::writable_utf8("format", fmt, sizeof(fmt) - 1));
    out.push_back(value::writable_utf8("sdk_version", ver, sizeof(ver) - 1));
    out.push_back(value::writable_utf8("reason", why, sizeof(why) - 1));
    return invoke(p, inst, "io.probe", in, out).status;
}

} // namespace

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 3) {
        std::printf("用法：%s <io.dvc 插件路径> <valid.dvc>\n", argv[0]);
        return 2;
    }
    plugin_host host;
    load_result lr = host.load(argv[1]);
    if (!lr.ok) {
        std::printf("[SKIP] 无法加载插件：%s\n", lr.error.c_str());
        return kSkip;
    }
    const plugin_ref p = host.plugins().back();
    instance_result ir = create_instance(p);
    if (!ir.ok) {
        std::printf("[FAIL] create_instance：%s\n", ir.error.c_str());
        return 1;
    }
    void *inst = ir.instance->handle();

    // ---- 合法文件：probe + open + channels + read，逐点相等 ----
    check(probe(p, inst, argv[2]) == DVA_STATUS_OK, "K8：合法 .dvc probe OK");

    std::vector<double> file(5, 0.0);
    {
        std::vector<value> in;
        in.push_back(value::owned_utf8("path", argv[2]));
        std::vector<value> out;
        out.push_back(value::writable_f64("file", file.data(), file.size()));
        char ver[32] = { 0 };
        out.push_back(value::writable_utf8("sdk_version", ver, sizeof(ver) - 1));
        invoke_reply r = invoke(p, inst, "io.open", in, out);
        check(r.ok(), "K8：open OK");
        check(std::fabs(file[0] - 1000.0) < 1e-9, "K8：首个 SYNC 通道采样率 1000 Hz");
        check(static_cast<int>(file[3]) == 2, "K8：native_channel_count = 2");
    }

    // channels：两段式，先要容量再读。
    {
        std::vector<value> out;
        out.push_back(value::writable_bytes("channels", nullptr, 0));
        invoke_reply r = invoke(p, inst, "io.channels", {}, out);
        check(r.status == DVA_STATUS_BUFFER_TOO_SMALL,
              "K8：channels 两段式第一段 BUFFER_TOO_SMALL");
        const std::size_t need = r.outputs.empty() ? 0 : r.outputs[0].byte_size();
        check(need == 2 * sizeof(dva_channel_desc), "K8：channels 报告 2 个通道（按字节）");
        std::vector<unsigned char> buf(need);
        std::vector<value> out2;
        out2.push_back(value::writable_bytes("channels", buf.data(), buf.size()));
        invoke_reply r2 = invoke(p, inst, "io.channels", {}, out2);
        check(r2.ok(), "K8：channels 第二段 OK");
        const auto *d = reinterpret_cast<const dva_channel_desc *>(buf.data());
        check(std::strcmp(d[0].name, "sig") == 0 && d[0].kind == DVA_CH_SYNC,
              "K8：ch0 名字 sig / SYNC");
        check(std::strcmp(d[1].name, "rpm") == 0 && d[1].kind == DVA_CH_ASYNC,
              "K8：ch1 名字 rpm / ASYNC");
    }

    // read sig：前 4 点应为 i*0.5。
    {
        const double ch = 0, st = 0, ct = 4;
        std::vector<value> in;
        in.push_back(value::from_f64("channel", &ch, 1));
        in.push_back(value::from_f64("start", &st, 1));
        in.push_back(value::from_f64("count", &ct, 1));
        std::vector<double> samples(4, -1.0);
        std::vector<value> out;
        out.push_back(value::writable_f64("samples", samples.data(), samples.size()));
        invoke_reply r = invoke(p, inst, "io.read", in, out);
        check(r.ok(), "K8：read sig OK");
        bool eq = true;
        for (std::size_t i = 0; i < samples.size(); ++i) {
            if (std::fabs(samples[i] - static_cast<double>(i) * 0.5) > 1e-12) {
                eq = false;
            }
        }
        check(eq, "K8：Python 写的 sig 前 4 点逐点相等（0,0.5,1,1.5）");
    }
    // read rpm：应 600..609。
    {
        const double ch = 1, st = 0, ct = 10;
        std::vector<value> in;
        in.push_back(value::from_f64("channel", &ch, 1));
        in.push_back(value::from_f64("start", &st, 1));
        in.push_back(value::from_f64("count", &ct, 1));
        std::vector<double> samples(10, -1.0);
        std::vector<value> out;
        out.push_back(value::writable_f64("samples", samples.data(), samples.size()));
        invoke_reply r = invoke(p, inst, "io.read", in, out);
        check(r.ok() && std::fabs(samples[9] - 609.0) < 1e-9, "K8：rpm 第 10 点 = 609");
    }
    {
        std::vector<value> out;
        invoke_reply r = invoke(p, inst, "io.close", {}, out);
        check(r.ok(), "K8：close OK");
    }

    // ---- 5 类畸形：全部拒绝（probe 返回非 OK）----
    const std::vector<char> valid = read_file(argv[2]);
    check(!valid.empty(), "K8：读到 valid.dvc 字节");
    const std::string tmp = std::string(argv[2]) + ".bad.dvc";
    struct Case
    {
        const char *name;
        std::vector<char> bytes;
    };
    std::vector<Case> cases;

    // 1) 截断 1 字节（不变量 1）
    cases.push_back({ "截断 1 字节", std::vector<char>(valid.begin(), valid.end() - 1) });
    // 2) schema=2：把 header JSON 里的 "schema":1 改成 2（等长替换）
    {
        std::vector<char> b = valid;
        std::string body(b.begin() + 16, b.end());
        const std::size_t pos = body.find("\"schema\":1");
        if (pos != std::string::npos) {
            b[16 + pos + 9] = '2';
        }
        cases.push_back({ "schema=2", b });
    }
    // 3) magic 损坏
    {
        std::vector<char> b = valid;
        b[0] = 'X';
        cases.push_back({ "magic 损坏", b });
    }
    // 4) header_len 超 1 MiB（不变量 2）：把偏移 8 的 u32 改成 0x200000
    {
        std::vector<char> b = valid;
        b[8] = 0x00;
        b[9] = 0x00;
        b[10] = 0x20;
        b[11] = 0x00; // 0x00200000 = 2 MiB
        cases.push_back({ "header_len 超 1MiB", b });
    }
    // 5) 空 channels：用新 header（schema 合法但 channels=[]），长度自洽
    {
        const std::string hdr = "{\"schema\":1,\"channels\":[]}";
        std::vector<char> b;
        const char magic[8] = { 'D', 'V', 'A', 'D', 'A', 'T', 'A', '1' };
        b.insert(b.end(), magic, magic + 8);
        const std::uint32_t h = static_cast<std::uint32_t>(hdr.size());
        const char *hp = reinterpret_cast<const char *>(&h);
        b.insert(b.end(), hp, hp + 4); // 小端
        const std::uint32_t fl = 0;
        const char *fp = reinterpret_cast<const char *>(&fl);
        b.insert(b.end(), fp, fp + 4);
        b.insert(b.end(), hdr.begin(), hdr.end());
        cases.push_back({ "空 channels", b });
    }

    int rejected = 0;
    for (const Case &c : cases) {
        write_file(tmp, c.bytes);
        const std::uint32_t st = probe(p, inst, tmp);
        const bool ok = (st != DVA_STATUS_OK);
        check(ok, (std::string("K8：畸形被拒——") + c.name).c_str());
        if (ok) {
            ++rejected;
        }
    }
    check(rejected == 5, "K8：5 类畸形全部被拒");
    std::remove(tmp.c_str());

    if (failures != 0) {
        std::printf("\n%d 条断言失败\n", failures);
        return 1;
    }
    std::printf("io.dvc.read: PASS\n");
    return 0;
}
