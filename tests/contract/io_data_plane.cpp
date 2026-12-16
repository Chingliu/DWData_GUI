// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// bridge 数据面契约测试（P3-S2，L2 层）
//
// 用 mock io 插件驱动，不需要真实 SDK 与大样本——这是 CI 上唯一能跑的
// "多入多出 / 命名参数 / 两段式 / PARTIAL" 证据（设计 §10.1 的证据分层）。
//
// 覆盖设计 §10.2 的 T-01…T-09、T-11…T-13。T-10/T-14（多实例交替、channels
// 幂等）与 T-15…T-19（真实 SDK 行为）在 L4/L5，见 §10.3 的边界说明。

#include "dva/bridge/PluginHost.h"
#include "dva/bridge/Value.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

using namespace dva::bridge;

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

// ---------------------------------------------------------------- 一个会话的辅助

struct session
{
    plugin_ref plugin;
    void *inst = nullptr;

    bool open(plugin_host &host, const std::string &lib)
    {
        load_result lr = host.load(lib);
        if (!lr.ok) {
            std::printf("  加载失败：%s\n", lr.error.c_str());
            return false;
        }
        // load 成功后刚加载的那个就是 plugins() 的最后一个（load 只追加）。
        const std::vector<plugin_ref> all = host.plugins();
        if (all.empty()) {
            std::printf("  加载成功但 plugins() 为空\n");
            return false;
        }
        plugin = all.back();
        instance_result ir = create_instance(plugin);
        if (!ir.ok) {
            std::printf("  create_instance 失败：%s\n", ir.error.c_str());
            return false;
        }
        inst = ir.instance->handle();
        // 故意让 instance 由 RAII 管；这里只借用 handle，寿命由 ir 保证。
        holder = std::move(ir.instance);
        return true;
    }

    std::unique_ptr<plugin_instance> holder;
};

/// 调 io.open，返回 reply。
invoke_reply do_open(const plugin_ref &p, void *inst, const char *path)
{
    std::vector<value> in;
    in.push_back(value::owned_utf8("path", path));

    std::vector<double> file(5, 0.0);
    std::vector<value> out;
    out.push_back(value::writable_f64("file", file.data(), file.size()));

    invoke_reply r = invoke(p, inst, "io.open", in, out);
    return r;
}

/// io.read 的三个整数入参。
///
/// 合成一个值对象而不是三个裸参数：三个整数相邻时写反了编译器不报错，
/// 测试却会静默测到另一个区间——那正是"边界用例看起来覆盖了、实际没覆盖"
/// 的典型来源（clang-tidy 的 bugprone-easily-swappable-parameters 也在拦这个）。
struct read_req
{
    int channel = 0;
    std::uint64_t start = 0;
    std::uint64_t count = 0;
};

/// 调 io.read，缓冲由调用方给（测试里能精确控制容量）。
invoke_reply do_read(const plugin_ref &p, void *inst, const read_req &req,
                     std::vector<double> &samples, std::vector<double> *ts = nullptr)
{
    const double ch = static_cast<double>(req.channel);
    const double st = static_cast<double>(req.start);
    const double ct = static_cast<double>(req.count);

    std::vector<value> in;
    in.push_back(value::from_f64("channel", &ch, 1));
    in.push_back(value::from_f64("start", &st, 1));
    in.push_back(value::from_f64("count", &ct, 1));

    std::vector<value> out;
    out.push_back(value::writable_f64("samples", samples.data(), samples.size()));
    if (ts != nullptr) {
        out.push_back(value::writable_f64("timestamps", ts->data(), ts->size()));
    }
    return invoke(p, inst, "io.read", in, out);
}

// ---------------------------------------------------------------- 测试

void test_open_and_channels(const plugin_ref &p, void *inst)
{
    // T-01 的前置：open 成功，5 元组有值
    invoke_reply r = do_open(p, inst, "dummy.dxd");
    check(r.ok(), "io.open：成功");
    check(r.outputs.size() == 1 && r.outputs[0].element_count() == 5,
          "io.open：回填 5 个 F64（sample_rate/duration/start_days/native_count/flags）");

    // T-09 两段式：第一次容量 0 → BUFFER_TOO_SMALL + 所需量；第二次按所需分配 → OK
    std::vector<value> out;
    out.push_back(value::writable_bytes("channels", nullptr, 0));
    invoke_reply r1 = invoke(p, inst, "io.channels", {}, out);
    check(r1.status == DVA_STATUS_BUFFER_TOO_SMALL, "io.channels：容量 0 → BUFFER_TOO_SMALL");
    const std::size_t need = r1.outputs.empty() ? 0 : r1.outputs[0].byte_size();
    check(need == 2 * sizeof(dva_channel_desc), "io.channels：回填所需 = 2 × sizeof(desc)");

    std::vector<unsigned char> buf(need, 0xAA); // 金丝雀：失败时不能被写
    std::vector<value> out2;
    out2.push_back(value::writable_bytes("channels", buf.data(), buf.size()));
    invoke_reply r2 = invoke(p, inst, "io.channels", {}, out2);
    check(r2.ok(), "io.channels：按所需分配后成功");
    check(!r2.outputs.empty() && r2.outputs[0].element_count() == 2,
          "io.channels：element_count = 2");

    const dva_channel_desc *d = reinterpret_cast<const dva_channel_desc *>(buf.data());
    check(d[0].kind == DVA_CH_SYNC && d[1].kind == DVA_CH_ASYNC, "io.channels：kind 正确");
    check(d[1].flags & DVA_CHANNEL_DESC_HAS_TIMESTAMPS, "io.channels：异步通道置 HAS_TIMESTAMPS");
    check(d[0].native_index == 7 && d[1].native_index == 9,
          "io.channels：native_index 与数组下标不同（验证二者不是一回事）");
    check(std::strcmp(d[0].name, "振动-水平") == 0, "io.channels：UTF-8 通道名往返正确");
}

void test_read(const plugin_ref &p, void *inst)
{
    // T-01 读满一块
    {
        std::vector<double> s(10, -1.0);
        invoke_reply r = do_read(p, inst, { 0, 0, 10 }, s);
        check(r.ok(), "io.read：读满一块 → OK");
        check(!r.outputs.empty() && r.outputs[0].element_count() == 10,
              "io.read：element_count = 10");
        check(s[0] != -1.0, "io.read：样本确实写进了调用方缓冲");
    }

    // T-02 请求超出末尾 → PARTIAL，count' = total - start
    {
        std::vector<double> s(50, -1.0);
        invoke_reply r = do_read(p, inst, { 0, 95, 50 }, s);
        check(r.status == DVA_STATUS_PARTIAL, "io.read：请求超出末尾 → PARTIAL");
        check(!r.outputs.empty() && r.outputs[0].element_count() == 5,
              "io.read：PARTIAL 时 element_count = 实际读到的 5（不是请求的 50）");
    }

    // T-03 start 越界
    {
        std::vector<double> s(10, -1.0);
        invoke_reply r = do_read(p, inst, { 0, 100, 10 }, s);
        check(r.status == DVA_STATUS_INVALID_VALUE, "io.read：start >= total → INVALID_VALUE");
    }

    // T-04 缓冲不足 → BUFFER_TOO_SMALL，回填所需，payload 零写入
    {
        std::vector<double> s(4, 0xDEADBEEF == 0 ? 0.0 : 12345.0); // 金丝雀
        invoke_reply r = do_read(p, inst, { 0, 0, 10 }, s);
        check(r.status == DVA_STATUS_BUFFER_TOO_SMALL, "io.read：缓冲不足 → BUFFER_TOO_SMALL");
        check(!r.outputs.empty() && r.outputs[0].element_count() == 10,
              "io.read：BUFFER_TOO_SMALL 时 element_count 是「所需」= 10");
        check(s[0] == 12345.0 && s[3] == 12345.0, "io.read：失败时 payload 一个字节不动");
    }

    // T-05 count = 0
    {
        std::vector<double> s(10, -1.0);
        invoke_reply r = do_read(p, inst, { 0, 0, 0 }, s);
        check(r.status == DVA_STATUS_INVALID_VALUE, "io.read：count=0 → INVALID_VALUE");
    }

    // 异步通道：样本 + 时间戳两路输出
    {
        std::vector<double> s(10, -1.0);
        std::vector<double> t(10, -1.0);
        invoke_reply r = do_read(p, inst, { 1, 0, 10 }, s, &t);
        check(r.ok(), "io.read：异步通道带时间戳 → OK");
        check(r.outputs.size() == 2 && r.outputs[1].element_count() == 10,
              "io.read：时间戳输出被回填（element_count = 10）");
        check(t[1] != t[0] && t[2] != t[1], "io.read：时间戳确实写进了缓冲（非等间隔）");
    }

    // 原子失败：时间戳缓冲不够 → 整体 BUFFER_TOO_SMALL（样本也不能写）
    {
        std::vector<double> s(10, 12345.0);
        std::vector<double> t(2, 12345.0); // 只够 2 个
        invoke_reply r = do_read(p, inst, { 1, 0, 10 }, s, &t);
        check(r.status == DVA_STATUS_BUFFER_TOO_SMALL,
              "io.read：时间戳缓冲不足 → 整体 BUFFER_TOO_SMALL（原子失败）");
        check(s[0] == 12345.0, "io.read：原子失败时样本缓冲也没被写");
    }
}

void test_named_params(const plugin_ref &p, void *inst)
{
    // T-08 参数顺序打乱：结果与顺序无关
    {
        const double ch = 0.0, st = 0.0, ct = 5.0;
        std::vector<value> in;
        in.push_back(value::from_f64("count", &ct, 1)); // 故意倒序
        in.push_back(value::from_f64("start", &st, 1));
        in.push_back(value::from_f64("channel", &ch, 1));
        std::vector<double> s(5, -1.0);
        std::vector<value> out;
        out.push_back(value::writable_f64("samples", s.data(), s.size()));
        invoke_reply r = invoke(p, inst, "io.read", in, out);
        check(r.ok() && !r.outputs.empty() && r.outputs[0].element_count() == 5,
              "named_params：参数顺序打乱后结果不变（按 name 匹配）");
    }

    // T-06 参数名拼错 → 插件拒绝并点名
    {
        const double v = 5.0;
        std::vector<value> in;
        in.push_back(value::from_f64("chnnel", &v, 1)); // 拼错
        in.push_back(value::from_f64("start", &v, 1));
        in.push_back(value::from_f64("count", &v, 1));
        std::vector<double> s(5, -1.0);
        std::vector<value> out;
        out.push_back(value::writable_f64("samples", s.data(), s.size()));
        invoke_reply r = invoke(p, inst, "io.read", in, out);
        check(r.status == DVA_STATUS_INVALID_VALUE, "named_params：参数名拼错 → INVALID_VALUE");
        check(r.error.find("channel") != std::string::npos,
              "named_params：诊断点名缺的是 channel（不是泛泛的「参数错误」）");
    }

    // T-07 缺必需参数
    {
        const double v = 5.0;
        std::vector<value> in;
        in.push_back(value::from_f64("channel", &v, 1));
        in.push_back(value::from_f64("count", &v, 1)); // 缺 start
        std::vector<double> s(5, -1.0);
        std::vector<value> out;
        out.push_back(value::writable_f64("samples", s.data(), s.size()));
        invoke_reply r = invoke(p, inst, "io.read", in, out);
        check(r.status == DVA_STATUS_INVALID_VALUE && r.error.find("start") != std::string::npos,
              "named_params：缺 start → INVALID_VALUE 且点名");
    }
}

void test_state_machine(const plugin_ref &p, void *inst, plugin_host &host)
{
    // T-13 同实例重复 open
    {
        invoke_reply r = do_open(p, inst, "again.dxd");
        check(r.status == DVA_STATUS_INVALID_VALUE, "state：同实例重复 io.open → INVALID_VALUE");
    }

    // T-11 close 幂等
    {
        invoke_reply r1 = invoke(p, inst, "io.close", {}, {});
        invoke_reply r2 = invoke(p, inst, "io.close", {}, {});
        check(r1.ok() && r2.ok(), "state：io.close 幂等（两次都 OK）");
    }

    // T-12 close 之后 read 失败
    {
        std::vector<double> s(5, -1.0);
        invoke_reply r = do_read(p, inst, { 0, 0, 5 }, s);
        check(r.status == DVA_STATUS_INVALID_VALUE, "state：close 之后 io.read → INVALID_VALUE");
    }

    // 未知 op → UNSUPPORTED
    {
        invoke_reply r = invoke(p, inst, "io.nonexistent", {}, {});
        check(r.status == DVA_STATUS_UNSUPPORTED, "state：未知 op_id → UNSUPPORTED");
    }
    (void)host;
}

} // namespace

int main(int argc, char **argv)
{
    // 关掉 stdout 缓冲：崩溃时缓冲里的内容会丢，ctest 就只剩一个 SEGFAULT，
    // 看不出走到哪一步。定位崩溃必须先解决这个。
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    if (argc < 2) {
        std::printf("用法：%s <mock_io_plugin 路径>\n", argv[0]);
        return 2;
    }

    plugin_host host;
    session s;
    if (!s.open(host, argv[1])) {
        std::printf("MOCK_IO_TEST_FAILED: 无法加载 mock 插件\n");
        return 1;
    }

    test_open_and_channels(s.plugin, s.inst);
    test_read(s.plugin, s.inst);
    test_named_params(s.plugin, s.inst);
    test_state_machine(s.plugin, s.inst, host);

    if (failures == 0) {
        std::printf("\nMOCK_IO_TEST_PASSED\n");
        return 0;
    }
    std::printf("\nMOCK_IO_TEST_FAILED: %d\n", failures);
    return 1;
}
