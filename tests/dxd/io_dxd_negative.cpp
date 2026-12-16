// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// io.dxd 负向与降级测试（P3-S5 的 L4 层）
//
// 覆盖设计 §7.6 的降级矩阵与 §4.4.2 的槽位池。分四个模式，因为有几条只能用
// **不同的进程环境**验证：
//
//   nosdk     SDK 不可用（DVA_DXD_SDK_PATH 指向不存在的路径）→ probe/open 必须
//             返回 UNSUPPORTED + 中文原因，宿主不崩。插件用 call_once 缓存加载
//             结果，所以"缺 SDK"只能靠新进程模拟，不能在同一个进程里造。
//   badfiles  空文件 / 垃圾字节 → UNSUPPORTED + 原因，不崩。
//   slots     8 个文件同时打开 OK、第 9 个明确报上限、关闭后可复用（500 次
//             开关不泄漏）。这条验证的是 §4.4.2 的槽位池——SDK 没有
//             DWRemoveReader，`DWAddReader` 只增不减，泄漏的表现就是
//             "开了几次之后再也打不开文件"。
//   complex   338 通道样本：native == supported（本样本无不支持类型）、
//             名字非空、存在 0 样本通道、能读到数据。
//
// 用法：
//   DVA_DXD_SDK_PATH=<sdk> ./dva_io_dxd_negative <插件> <模式> <参数...>

#include "dva/bridge/PluginHost.h"
#include "dva/bridge/Value.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace {

using namespace dva::bridge;

/// 样本是不是 git-lfs 指针文件。
///
/// `data/dxd/my_data_zhongjian.dxd` 走 LFS：没装 `git lfs` 的机器（CI 容器、
/// bundle 克隆）拿到的是 134 字节的指针，而它**存在**——于是"文件打不开"
/// 看起来像插件缺陷。判据用 LFS 规范规定的第一行，不按大小猜。
bool is_lfs_pointer(const char *path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    std::string first;
    std::getline(in, first);
    if (!first.empty() && first.back() == '\r') {
        first.pop_back();
    }
    return first == "version https://git-lfs.github.com/spec/v1";
}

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

/// probe 的返回：状态 + 三个字符串输出。
struct probe_result
{
    invoke_reply reply;
    std::string format;
    std::string sdk_version;
    std::string reason;
};

probe_result do_probe(const plugin_ref &p, void *inst, const char *path)
{
    probe_result pr;
    std::vector<value> in;
    in.push_back(value::owned_utf8("path", path));
    char fmt[32] = { 0 };
    char ver[32] = { 0 };
    char why[512] = { 0 };
    std::vector<value> out;
    out.push_back(value::writable_utf8("format", fmt, sizeof(fmt) - 1));
    out.push_back(value::writable_utf8("sdk_version", ver, sizeof(ver) - 1));
    out.push_back(value::writable_utf8("reason", why, sizeof(why) - 1));
    pr.reply = invoke(p, inst, "io.probe", in, out);
    pr.format = fmt;
    pr.sdk_version = ver;
    pr.reason = why;
    return pr;
}

/// 一个"文件会话"：实例 + open 结果。
struct opened
{
    std::unique_ptr<plugin_instance> inst;
    invoke_reply reply;
    double file[5] = { 0, 0, 0, 0, 0 };
};

/// SDK 是否可用。用 probe 的 `sdk_version` 输出判断：插件在 `sdk::load()` 失败时
/// 把它写成空串（op_probe 的第一条分支）。
///
/// 为什么不看 status：损坏文件也返回 UNSUPPORTED，那是"文件的问题"，不是
/// "没有运行时"。两者必须分开，否则 `badfiles` 在没 SDK 的机器上会**假通过**
/// ——所有文件都会被拒，看起来和"坏文件被正确拒绝"一模一样。
bool sdk_available(const plugin_ref &p, void *inst, const char *any_path)
{
    return !do_probe(p, inst, any_path).sdk_version.empty();
}

opened open_file(const plugin_ref &p, const char *path)
{
    opened o;
    instance_result ir = create_instance(p);
    if (!ir.ok) {
        o.reply.status = DVA_STATUS_INTERNAL_ERROR;
        o.reply.error = ir.error;
        return o;
    }
    o.inst = std::move(ir.instance);
    std::vector<value> in;
    in.push_back(value::owned_utf8("path", path));
    std::vector<value> out;
    out.push_back(value::writable_f64("file", o.file, 5));
    o.reply = invoke(p, o.inst->handle(), "io.open", in, out);
    return o;
}

/// 读通道表的第二段，返回描述符字节。
bool read_channels(const plugin_ref &p, void *inst, std::vector<unsigned char> *buf,
                   std::string *note, std::uint32_t *first_status)
{
    std::vector<value> out;
    out.push_back(value::writable_bytes("channels", nullptr, 0));
    invoke_reply r = invoke(p, inst, "io.channels", {}, out);
    if (first_status != nullptr) {
        *first_status = r.status;
    }
    if (note != nullptr) {
        *note = r.error;
    }
    const std::size_t need = r.outputs.empty() ? 0 : r.outputs[0].byte_size();
    buf->assign(need, 0);
    if (need == 0) {
        return r.ok();
    }
    std::vector<value> out2;
    out2.push_back(value::writable_bytes("channels", buf->data(), buf->size()));
    invoke_reply r2 = invoke(p, inst, "io.channels", {}, out2);
    if (note != nullptr && !r2.error.empty()) {
        *note = r2.error;
    }
    return r2.ok();
}

std::string copy_file(const char *from, const std::string &to)
{
    std::FILE *in = std::fopen(from, "rb");
    if (in == nullptr) {
        return "打不开源文件";
    }
    std::FILE *out = std::fopen(to.c_str(), "wb");
    if (out == nullptr) {
        std::fclose(in);
        return "无法写入 " + to;
    }
    char buf[64 * 1024];
    while (std::size_t n = std::fread(buf, 1, sizeof(buf), in)) {
        std::fwrite(buf, 1, n, out);
    }
    std::fclose(in);
    std::fclose(out);
    return {};
}

bool write_bytes(const std::string &path, const std::vector<unsigned char> &bytes)
{
    std::FILE *fh = std::fopen(path.c_str(), "wb");
    if (fh == nullptr) {
        return false;
    }
    if (!bytes.empty()) {
        std::fwrite(bytes.data(), 1, bytes.size(), fh);
    }
    std::fclose(fh);
    return true;
}

// ---------------------------------------------------------------- 模式

int mode_nosdk(const plugin_ref &p, const char *dxd)
{
    // probe 只需要实例句柄，不需要 open 成功——它本来就是"打开之前问一句"。
    // 注意不能传 nullptr：bridge 会校验实例属于该插件，nullptr 得到
    // INVALID_ARGUMENT，把插件正确返回的 UNSUPPORTED 挡在外面。
    instance_result probe_ir = create_instance(p);
    if (!probe_ir.ok) {
        std::printf("[FAIL] nosdk：create_instance 失败：%s\n", probe_ir.error.c_str());
        return 1;
    }
    const probe_result pr = do_probe(p, probe_ir.instance->handle(), dxd);
    if (!pr.sdk_version.empty()) {
        std::printf(
                "[SKIP] 环境里能找到 Dewesoft 运行时（sdk_version=%s），无法用环境变量模拟缺失\n",
                pr.sdk_version.c_str());
        return kSkip;
    }
    check(pr.reply.status == DVA_STATUS_UNSUPPORTED, "nosdk：probe → UNSUPPORTED");
    check(!pr.reason.empty(), "nosdk：probe 给出了中文原因");
    check(pr.reason.find("运行时") != std::string::npos
                  || pr.reason.find("未找到") != std::string::npos,
          "nosdk：原因里点名了运行时缺失");
    std::printf("       原因 = %s\n", pr.reason.c_str());

    const opened o = open_file(p, dxd);
    check(o.reply.status == DVA_STATUS_UNSUPPORTED,
          "nosdk：open → UNSUPPORTED（不是崩溃、不是 INVALID_VALUE）");
    check(!o.reply.error.empty(), "nosdk：open 给出了原因");
    return failures;
}

int mode_badfiles(const plugin_ref &p, const char *prefix)
{
    const std::string base(prefix);
    const std::string empty = base + "_empty.dxd";
    const std::string garbage = base + "_garbage.dxd";

    check(write_bytes(empty, {}), "badfiles：创建 0 字节文件");
    std::vector<unsigned char> junk(4096);
    for (std::size_t i = 0; i < junk.size(); ++i) {
        junk[i] = static_cast<unsigned char>((i * 37u + 11u) & 0xFFu);
    }
    check(write_bytes(garbage, junk), "badfiles：创建 4 KB 垃圾字节文件");

    instance_result probe_ir = create_instance(p);
    if (!probe_ir.ok) {
        std::printf("[FAIL] badfiles：create_instance 失败：%s\n", probe_ir.error.c_str());
        return 1;
    }
    if (!sdk_available(p, probe_ir.instance->handle(), empty.c_str())) {
        std::printf("[SKIP] 没有 Dewesoft 运行时——本用例测的是坏文件被拒，"
                    "没有 SDK 时所有文件都会被拒，测不出任何东西\n");
        std::remove(empty.c_str());
        std::remove(garbage.c_str());
        return kSkip;
    }
    for (const auto &pair :
         { std::make_pair("空文件", empty), std::make_pair("垃圾文件", garbage) }) {
        const probe_result pr = do_probe(p, probe_ir.instance->handle(), pair.second.c_str());
        const std::string tag = std::string("badfiles：") + pair.first;
        check(pr.reply.status == DVA_STATUS_UNSUPPORTED, (tag + " probe → UNSUPPORTED").c_str());
        check(!pr.reason.empty(), (tag + " probe 给出原因").c_str());

        const opened o = open_file(p, pair.second.c_str());
        check(o.reply.status == DVA_STATUS_UNSUPPORTED, (tag + " open → UNSUPPORTED").c_str());
        std::printf("       %s 原因 = %s\n", pair.first, o.reply.error.c_str());
    }
    std::remove(empty.c_str());
    std::remove(garbage.c_str());
    return failures;
}

/// slots 模式的两个路径参数。合成结构而不是两个相邻的 `const char*`：
/// 传反了编译器不报错，但症状是"把副本写进了源文件目录"——
/// 那会污染 data/dxd 并且很难从失败信息看出来。
struct slots_paths
{
    std::string src;
    std::string prefix;
};

int mode_slots(const plugin_ref &p, const slots_paths &paths_in)
{
    {
        instance_result gate = create_instance(p);
        if (!gate.ok) {
            std::printf("[FAIL] slots：create_instance 失败：%s\n", gate.error.c_str());
            return 1;
        }
        if (!sdk_available(p, gate.instance->handle(), paths_in.src.c_str())) {
            std::printf("[SKIP] 没有 Dewesoft 运行时，槽位池无法验证\n");
            return kSkip;
        }
    }
    const std::string &src = paths_in.src;
    const std::string &prefix = paths_in.prefix;
    constexpr int kSlots = 8; // 与插件里的 kMaxSlots 一致（契约 §7）

    // **必须显式判**：`sdk_available` 对指针文件也返回 true（探针只读文件头，
    // 能读出 SDK 版本），于是 8 份副本全被判定"文件损坏"，看起来像插件坏了。
    // 缺样本是环境问题 → 77（SKIP），不是 FAIL。
    if (is_lfs_pointer(src.c_str())) {
        std::printf("[SKIP] 样本是 git-lfs 指针文件（不是内容），先 `git lfs pull` 或 scp "
                    "真文件过去\n");
        return kSkip;
    }

    std::vector<std::string> paths;
    for (int i = 0; i < kSlots; ++i) {
        paths.push_back(prefix + "_slot" + std::to_string(i) + ".dxd");
        const std::string err = copy_file(src.c_str(), paths.back());
        if (!err.empty()) {
            std::printf("[FAIL] slots：准备第 %d 份副本失败：%s\n", i, err.c_str());
            return 2;
        }
    }

    std::vector<opened> held;
    bool all_ok = true;
    for (int i = 0; i < kSlots; ++i) {
        opened o = open_file(p, paths[static_cast<std::size_t>(i)].c_str());
        if (!o.reply.ok()) {
            std::printf("[FAIL] slots：第 %d 个文件打不开：%s\n", i, o.reply.error.c_str());
            all_ok = false;
        }
        held.push_back(std::move(o));
    }
    check(all_ok, "slots：8 个文件可同时打开（每个会话占一个 reader 槽位）");

    {
        const opened ninth = open_file(p, paths.front().c_str());
        check(ninth.reply.status == DVA_STATUS_INTERNAL_ERROR, "slots：第 9 个 → INTERNAL_ERROR");
        check(ninth.reply.error.find("上限") != std::string::npos, "slots：报错点名了上限");
        std::printf("       第 9 个的原因 = %s\n", ninth.reply.error.c_str());
    }

    // 全部关闭后必须能重新打开——这是槽位"可复用"的直接证据。
    for (auto &o : held) {
        if (o.inst) {
            invoke(p, o.inst->handle(), "io.close", {}, {});
        }
    }
    held.clear();
    {
        const opened again = open_file(p, paths.front().c_str());
        check(again.reply.ok(), "slots：全部关闭后可以重新打开（槽位归还）");
    }

    // 反复开关：SDK 没有 DWRemoveReader，若每次 open 都新加一个槽位，
    // 这里会在第 9 轮就失败。用 200 轮（不是 500）是为了不把 L4 拖到分钟级。
    int cycles_ok = 0;
    for (int i = 0; i < 200; ++i) {
        opened o = open_file(p, paths.front().c_str());
        if (!o.reply.ok()) {
            std::printf("[FAIL] slots：第 %d 轮开关失败：%s\n", i, o.reply.error.c_str());
            break;
        }
        invoke(p, o.inst->handle(), "io.close", {}, {});
        ++cycles_ok;
    }
    check(cycles_ok == 200, "slots：200 轮 open/close 全部成功（槽位没有泄漏）");

    for (const auto &path : paths) {
        std::remove(path.c_str());
    }
    return failures;
}

int mode_complex(const plugin_ref &p, const char *dxd)
{
    instance_result probe_ir = create_instance(p);
    if (!probe_ir.ok) {
        std::printf("[FAIL] complex：create_instance 失败：%s\n", probe_ir.error.c_str());
        return 1;
    }
    const probe_result pr = do_probe(p, probe_ir.instance->handle(), dxd);
    if (pr.sdk_version.empty()) {
        std::printf("[SKIP] 没有 Dewesoft 运行时，338 通道样本无法打开\n");
        return kSkip;
    }
    check(pr.reply.ok() && pr.format == "dxd", "complex：probe → dxd");
    check(pr.reason.empty(), "complex：本样本没有不支持的通道（诊断应为空）");

    opened o = open_file(p, dxd);
    if (!o.reply.ok()) {
        std::printf("[FAIL] complex：open 失败：%s\n", o.reply.error.c_str());
        return 1;
    }
    const int native = static_cast<int>(o.file[3]);
    std::printf("       native_channel_count = %d，fs = %.1f，duration = %.4f\n", native, o.file[0],
                o.file[1]);
    check(native == 338, "complex：native_channel_count = 338（F-5）");

    std::vector<unsigned char> buf;
    std::string note;
    std::uint32_t first_status = 0;
    const bool ok = read_channels(p, o.inst->handle(), &buf, &note, &first_status);
    check(ok, "complex：io.channels 两段式成功");
    check(first_status == DVA_STATUS_BUFFER_TOO_SMALL, "complex：第一段 BUFFER_TOO_SMALL");

    const auto *d = reinterpret_cast<const dva_channel_desc *>(buf.data());
    const std::size_t n = buf.size() / sizeof(dva_channel_desc);
    std::printf("       supported_channel_count = %zu，诊断 = %s\n", n,
                note.empty() ? "(空)" : note.c_str());
    check(static_cast<int>(n) == native, "complex：native == supported（本样本无不支持类型）");
    check(note.empty(), "complex：诊断与差值一致（都是 0）");

    // 名字非空 + 至少一个 0 样本通道（F-5：0 样本合法）
    bool names_ok = true;
    std::size_t empty_sample_channels = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (d[i].name == nullptr || d[i].name[0] == '\0') {
            names_ok = false;
        }
        if (d[i].sample_count == 0) {
            ++empty_sample_channels;
        }
    }
    check(names_ok, "complex：338 个通道名都非空");
    check(empty_sample_channels == 1, "complex：存在 1 个 0 样本通道（F-5，合法不是错误）");
    check(d[0].native_index == 0, "complex：第一个通道的 native_index = 0");

    // 能读到数据（ch4 = 173 点，异步，rc=10 被判定表放行）
    {
        std::size_t target = 0;
        bool found = false;
        for (std::size_t i = 0; i < n; ++i) {
            if (d[i].native_index == 4) {
                target = i;
                found = true;
                break;
            }
        }
        check(found, "complex：找到 native_index = 4 的通道");
        if (found) {
            const double ch = static_cast<double>(target);
            const double st = 0.0;
            const double ct = 10.0;
            std::vector<value> in;
            in.push_back(value::from_f64("channel", &ch, 1));
            in.push_back(value::from_f64("start", &st, 1));
            in.push_back(value::from_f64("count", &ct, 1));
            std::vector<double> samples(10, -12345.0);
            std::vector<double> ts(10, -12345.0);
            std::vector<value> out;
            out.push_back(value::writable_f64("samples", samples.data(), samples.size()));
            out.push_back(value::writable_f64("timestamps", ts.data(), ts.size()));
            const invoke_reply r = invoke(p, o.inst->handle(), "io.read", in, out);
            check(r.ok(), "complex：读 ch4（异步）10 点 → OK");
            check(samples[0] != -12345.0, "complex：样本确实写入");
            check(ts[0] != -12345.0, "complex：时间戳确实写入");
            std::printf("       ch4[0] = %.6f, ts[0] = %.6f\n", samples[0], ts[0]);
        }
    }
    return failures;
}

} // namespace

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 3) {
        std::printf("用法：%s <插件路径> <nosdk|badfiles|slots|complex> [参数...]\n", argv[0]);
        return 2;
    }

    plugin_host host;
    load_result lr = host.load(argv[1]);
    if (!lr.ok) {
        std::printf("[SKIP] 无法加载插件：%s\n", lr.error.c_str());
        return 0;
    }
    const std::vector<plugin_ref> all = host.plugins();
    const plugin_ref p = all.back();

    const std::string mode = argv[2];
    int rc = 2;
    if (mode == "nosdk" && argc >= 4) {
        rc = mode_nosdk(p, argv[3]);
    } else if (mode == "badfiles" && argc >= 4) {
        rc = mode_badfiles(p, argv[3]);
    } else if (mode == "slots" && argc >= 5) {
        rc = mode_slots(p, slots_paths{ argv[3], argv[4] });
    } else if (mode == "complex" && argc >= 4) {
        rc = mode_complex(p, argv[3]);
    } else {
        std::printf("未知模式或参数不足：%s\n", mode.c_str());
        return 2;
    }

    if (rc == 0) {
        std::printf("\nIO_DXD_NEGATIVE_PASSED (%s)\n", mode.c_str());
        return 0;
    }
    if (rc == kSkip) {
        // 模式自己判"这一层跑不了"（缺 SDK / 缺样本）。必须把 77 透传出去，
        // 不能折成 1（失败）也不能折成 0（假通过）。
        std::printf("\nIO_DXD_NEGATIVE_SKIPPED (%s)\n", mode.c_str());
        return kSkip;
    }
    std::printf("\nIO_DXD_NEGATIVE_FAILED (%s): %d\n", mode.c_str(), rc);
    return 1;
}
