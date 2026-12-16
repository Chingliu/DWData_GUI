// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// MATLAB worker（设计 §8.2 / T-MAT-002、T-MAT-012、T-MAT-015）。**独立进程**，
// 宿主通过匿名管道与它说话。
//
// 为什么是独立进程（§8.1 三条实测理由）：MCR 会崩（麒麟上 mclInitializeApplication
// 在 libmwcppmicroservices.so 里段错误）、会污染进程状态（266 个库 + 自己的线程池与
// 信号处理）、且不可取消（mclFeval 同步阻塞）。同进程 = 用户丢掉所有未保存的分析。
//
// 本文件的三种运行形态：
//   * 默认（`--stub`）：不链接 MCR，只实现协议与 `engine.echo`。
//     用途是让协议/生命周期测试在任何机器上都能跑（不需要 3.5 GB 运行时）。
//   * `DVA_WITH_DOTNET=ON`：编入 C++/CLI 桥，按 `ops/matlab-bindings.json` 派发 25 个算子。
//   * `--mcr-root=<dir>`（或环境变量 `DVA_MCR_ROOT`）：指定**拷来的** MCR 目录。
//     MCR 不要求在注册表里登记，只要 `runtime\win64\mclmcrrt9_9.dll` 能被加载——
//     这也是"用户自己选 MCR 目录"能成立的原因（2026-10-31 实测）。
//
// ## 能力声明与实现必须一致
//
// HELLO 里 `ops=N` 报的是**这个二进制真的能算的算子**：编入桥才报 25 个，否则只报
// `engine.echo`。"声明有、实现是 stub"是最难查的一类缺陷（`P4-s5-evidence.md` §6 记过）。

#include "worker_protocol.h"
#include "bindings_data.h"

#if DVA_WITH_BRIDGE
#  include "dotnet_bridge.h"
#endif

#include "dva/json/Json.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#  include <fcntl.h>
#  include <io.h>
#  include <windows.h>
#endif

namespace {

using dva::worker::bindings_json;
using dva::worker::FrameHeader;
using dva::worker::FrameType;
using dva::worker::HeaderLines;
using dva::worker::PortDesc;

std::uint32_t g_generation = 0;

/// 协议专用输出句柄（见 main 里的 dup + freopen）。
/// 为什么不能直接用 stdout：MATLAB/MCR 会往标准输出打印（libsvm 的迭代日志之类），
/// 而标准输出就是帧管道——第三方的一行日志足以把协议流冲成乱码。
/// `[[maybe_unused]]`：该变量仅 Windows 分支（_dup / _write）使用，Linux 下未引用，
/// 但声明保留以维持跨平台语义对称，避免 -Werror=unused-variable 在 GCC 上失败。
[[maybe_unused]] int g_proto_out = -1;

// ---------------------------------------------------------------- 绑定表

/// 一个实参：`{"const":0.0}`、`"data"`、或 `{"name":"angle","transform":...}`。
struct ArgSpec
{
    bool is_const = false;
    double constant = 0.0;
    std::string name;
    std::string transform; ///< 目前只有 deg2rad_if_unit_is_deg
    std::string unit_from; ///< 单位来源端口（utf8）
};

/// 一个输出端口：值端口 / 矩阵拆分 / 诊断文本。
struct OutSpec
{
    std::string port;
    int from = -1;
    bool is_diag = false;
    bool split = false;
    std::string rows_port;
    std::string cols_port;
    /// 端口级换算：把 MATLAB 的原生量纲换成目录声明的量纲（默认 1 = 不换算）。
    /// 唯一用例是 `plot.polar.phases`：MATLAB `angle()` 给弧度，目录声明 deg。
    double scale = 1.0;
};

struct Binding
{
    std::string op_id;
    std::string func;
    int nargout = 0;
    std::vector<ArgSpec> args;
    std::vector<OutSpec> outs;
};

std::vector<Binding> g_bindings;

bool parse_bindings(std::string *why)
{
    dva::json::Document doc;
    dva::json::ParseError error;
    if (!doc.parse(bindings_json(), &error)) {
        *why = "内置绑定表解析失败：" + error.message;
        return false;
    }
    const dva::json::Value ops = doc.root().member("ops");
    for (std::size_t i = 0; i < ops.size(); ++i) {
        const dva::json::Value entry = ops.at(i);
        Binding binding;
        binding.op_id = std::string(entry.member("op_id").string());
        binding.func = std::string(entry.member("func").string());
        binding.nargout = static_cast<int>(entry.member("nargout").number(0));
        if (binding.op_id.empty() || binding.func.empty() || binding.nargout <= 0) {
            *why = "绑定表第 " + std::to_string(i) + " 条缺 op_id/func/nargout";
            return false;
        }
        const dva::json::Value args = entry.member("args");
        for (std::size_t j = 0; j < args.size(); ++j) {
            const dva::json::Value arg = args.at(j);
            ArgSpec spec;
            if (arg.kind() == dva::json::Kind::string) {
                spec.name = std::string(arg.string());
            } else if (arg.has("const")) {
                spec.is_const = true;
                spec.constant = arg.member("const").number(0.0);
            } else if (arg.has("name")) {
                spec.name = std::string(arg.member("name").string());
                spec.transform = std::string(arg.member("transform").string());
                spec.unit_from = std::string(arg.member("unit_from").string());
            } else {
                *why = binding.op_id + " 的 args[" + std::to_string(j) + "] 无法识别";
                return false;
            }
            binding.args.push_back(std::move(spec));
        }
        const dva::json::Value outs = entry.member("outputs");
        for (std::size_t j = 0; j < outs.size(); ++j) {
            const dva::json::Value out = outs.at(j);
            OutSpec spec;
            spec.port = std::string(out.member("port").string());
            spec.is_diag = out.member("diag").boolean(false);
            spec.from = static_cast<int>(out.member("from").number(-1));
            spec.scale = out.member("scale").number(1.0);
            if (out.member("split").string() == "rows_cols") {
                spec.split = true;
                spec.rows_port = std::string(out.member("rows").string());
                spec.cols_port = std::string(out.member("cols").string());
            }
            binding.outs.push_back(std::move(spec));
        }
        g_bindings.push_back(std::move(binding));
    }
    if (g_bindings.empty()) {
        *why = "绑定表里一个算子都没有";
        return false;
    }
    return true;
}

// 桥协议与 MCR 探活的实现只在 `DVA_WITH_BRIDGE` / `_WIN32` 的使用点被引用；
// 无头构建（CI 的 Linux job）把那些区域整个编掉，这几个定义就成了
// "defined but not used"。它们不是死代码，是平台条件代码——
// [[maybe_unused]] 表达的正是这个意思（GCC 9.3 对函数与变量都认）。
[[maybe_unused]] const Binding *find_binding(const std::string &op_id)
{
    for (const Binding &binding : g_bindings) {
        if (binding.op_id == op_id) {
            return &binding;
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------- MCR 目录

std::string g_mcr_root;
std::string g_mcr_version;
/// MCR 不可用的原因。**只能走 HELLO**，不能 fprintf(stderr)：
/// 插件把 stderr 也接到了协议管道上（si.hStdError = child_stdout_write），
/// 一行诊断就能把帧流冲成乱码（2026-10-31 实测：worker 一条 "MCR 不可用" 让
/// engine.echo 往返直接失败）。
std::string g_mcr_error;
[[maybe_unused]] bool g_mcr_ready = false;

[[maybe_unused]] bool file_exists(const std::string &path)
{
#ifdef _WIN32
    const DWORD attrs = GetFileAttributesA(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
#else
    (void)path;
    return false;
#endif
}

/// 从 `VersionInfo.xml` 里抠 `<version>` 的文本。找不到返回空串（**不编一个版本号**）。
[[maybe_unused]] std::string read_mcr_version(const std::string &root)
{
    const std::string path = root + "\\VersionInfo.xml";
    std::FILE *file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
        return {};
    }
    std::string text;
    char buffer[4096];
    std::size_t got = 0;
    while ((got = std::fread(buffer, 1, sizeof(buffer), file)) > 0) {
        text.append(buffer, got);
        if (text.size() > (1u << 20)) {
            break; // 一个版本文件不该有 1 MB
        }
    }
    std::fclose(file);
    const std::string open_tag = "<version>";
    const std::string close_tag = "</version>";
    const std::size_t begin = text.find(open_tag);
    if (begin == std::string::npos) {
        return {};
    }
    const std::size_t end = text.find(close_tag, begin);
    if (end == std::string::npos) {
        return {};
    }
    return text.substr(begin + open_tag.size(), end - (begin + open_tag.size()));
}

/// 让 `mclmcrrt9_9.dll` 能被加载，并把 MCR 的缓存目录指到进程可写的地方。
///
/// 实测（2026-10-31）：拷来的 MCR 只要 `runtime\win64` 可被 DLL 加载器搜到就能初始化，
/// **不需要注册表**。所以这里做两件事：`SetDllDirectoryA`（影响 LoadLibrary 搜索）
/// 与前置 `PATH`（CLR 的 DllImport 走的就是 LoadLibrary 语义）。两条都做是因为
/// 不同 Windows 版本上二者的生效面有差异，而"配了却没用上"会表现为 DllNotFound。
[[maybe_unused]] bool setup_mcr(std::string *why)
{
#ifdef _WIN32
    if (g_mcr_root.empty()) {
        *why = "没有指定 MCR 目录（--mcr-root 或 DVA_MCR_ROOT）";
        return false;
    }
    std::string root = g_mcr_root;
    while (!root.empty() && (root.back() == '\\' || root.back() == '/')) {
        root.pop_back();
    }
    const std::string runtime_dir = root + "\\runtime\\win64";
    const std::string bin_dir = root + "\\bin\\win64";
    const std::string shim = runtime_dir + "\\mclmcrrt9_9.dll";
    if (!file_exists(shim)) {
        *why = "MCR 目录下找不到 runtime\\win64\\mclmcrrt9_9.dll：" + root;
        return false;
    }
    g_mcr_version = read_mcr_version(root);
    // **两个目录都要**，这不是保守：
    //   * `runtime\win64` 有 `mclmcrrt9_9.dll`（MCR 的 shim，.NET 组件的入口依赖）；
    //   * `bin\win64` 有 `mkl.dll` 等数值库——EMD 里的 `norm` 会走 BLAS，
    //     只给前一个目录时 `featureAnalysis` 能跑、`emd_all_imf` 报
    //     "mkl.dll 找不到 / 使用 norm 时出错"（2026-10-31 实测）。
    // 两者都前置到 PATH；SetDllDirectory 指向 bin\win64（依赖最多的那个），
    // 因为 SetDllDirectory 会**替换**而不是追加搜索目录。
    if (!SetDllDirectoryA(bin_dir.c_str())) {
        *why = "SetDllDirectory 失败（" + bin_dir + "）";
        return false;
    }
    char old_path[32768] = {};
    const DWORD old_len = GetEnvironmentVariableA("PATH", old_path, sizeof(old_path));
    const std::string new_path = runtime_dir + ";" + bin_dir + ";" + std::string(old_path, old_len);
    SetEnvironmentVariableA("PATH", new_path.c_str());
    // MCR 解包 CTF 要写缓存；默认在 %TEMP% 下，某些现场 %TEMP% 不可写。
    char temp[1024] = {};
    const DWORD temp_len = GetEnvironmentVariableA("TEMP", temp, sizeof(temp));
    if (temp_len > 0 && temp_len < sizeof(temp)) {
        const std::string cache = std::string(temp, temp_len) + "\\dva-mcr-cache";
        CreateDirectoryA(cache.c_str(), nullptr);
        SetEnvironmentVariableA("MCR_CACHE_ROOT", cache.c_str());
    }
    return true;
#else
    *why = "本平台没有 MCR（T-MAT-001：MATLAB 引擎仅 Windows）";
    return false;
#endif
}

// ---------------------------------------------------------------- 协议 I/O

bool read_full(void *buffer, std::size_t bytes)
{
    auto *cursor = static_cast<unsigned char *>(buffer);
    std::size_t done = 0;
    while (done < bytes) {
        const std::size_t got = std::fread(cursor + done, 1, bytes - done, stdin);
        if (got == 0) {
            return false; // EOF 或读错误：对端已关闭
        }
        done += got;
    }
    return true;
}

bool write_full(const void *buffer, std::size_t bytes)
{
#ifdef _WIN32
    const auto *cursor = static_cast<const unsigned char *>(buffer);
    std::size_t done = 0;
    while (done < bytes) {
        const int put = _write(g_proto_out, cursor + done, static_cast<unsigned>(bytes - done));
        if (put <= 0) {
            return false;
        }
        done += static_cast<std::size_t>(put);
    }
    return true;
#else
    const auto *cursor = static_cast<const unsigned char *>(buffer);
    std::size_t done = 0;
    while (done < bytes) {
        const std::size_t put = std::fwrite(cursor + done, 1, bytes - done, stdout);
        if (put == 0) {
            return false;
        }
        done += put;
    }
    std::fflush(stdout);
    return true;
#endif
}

bool send_frame(FrameType type, std::uint64_t request_id, const std::string &payload)
{
    const std::vector<unsigned char> bytes = dva::worker::build_frame(type, request_id, payload);
    return write_full(bytes.data(), bytes.size());
}

bool send_error(std::uint64_t request_id, std::uint32_t status, const std::string &message)
{
    std::string lines = "status=" + std::to_string(status) + "\n";
    std::vector<unsigned char> body(message.begin(), message.end());
    return send_frame(FrameType::error, request_id, dva::worker::build_payload(lines, body));
}

std::string hello_payload()
{
    // worker 自报能力：宿主不猜"MATLAB 那边有哪些算子"（设计 §8.2.2 的 HELLO 说明）。
    std::string lines = "protocol=" + std::to_string(dva::worker::kProtocolVersion) + "\n";
    lines += "engine=0.1.0-p5\n";
    lines += "gen=" + std::to_string(g_generation) + "\n";
    lines += "mcr=";
#if DVA_WITH_BRIDGE
    lines += "linked\n";
    lines += "mcr_root=" + g_mcr_root + "\n";
    lines += "mcr_version=" + (g_mcr_version.empty() ? std::string("unknown") : g_mcr_version)
            + "\n";
    lines += "mcr_ready=" + std::string(g_mcr_ready ? "1" : "0") + "\n";
    if (!g_mcr_ready && !g_mcr_error.empty()) {
        // 原因也走 HELLO（见 g_mcr_error 的注释：stderr 是协议管道，不能写）。
        lines += "mcr_reason=" + g_mcr_error + "\n";
    }
    lines += "ops=" + std::to_string(g_bindings.size() + 1) + "\n"; // +1 = engine.echo
    lines += "op0=engine.echo\n";
    for (std::size_t i = 0; i < g_bindings.size(); ++i) {
        lines += "op" + std::to_string(i + 1) + "=" + g_bindings[i].op_id + "\n";
    }
#else
    lines += "absent\n";
    lines += "reason=本构建未编入 C++/CLI 桥（DVA_WITH_DOTNET=OFF），只有协议与 engine.echo\n";
    lines += "ops=1\n";
    lines += "op0=engine.echo\n";
#endif
    return dva::worker::build_payload(lines, {});
}

/// 一个待发出的输出端口。
struct OutPort
{
    std::string name;
    std::string type; ///< f64 / f64_vec / f64_mat / utf8
    std::uint64_t rows = 0;
    std::uint64_t cols = 0;
    const void *data = nullptr;
    std::uint64_t bytes = 0;
    std::uint64_t count = 0;
};

[[maybe_unused]] bool emit_result(std::uint64_t request_id, const std::string &op_id,
                                  const std::vector<OutPort> &ports)
{
    std::string lines = "op_id=" + op_id + "\nstatus=0\n";
    std::vector<unsigned char> body;
    for (std::size_t i = 0; i < ports.size(); ++i) {
        const OutPort &port = ports[i];
        const std::string base = "o" + std::to_string(i) + ".";
        lines += base + "name=" + port.name + "  " + base + "type=" + port.type + "  " + base
                + "count=" + std::to_string(port.count) + "  " + base + "rows="
                + std::to_string(port.rows) + "  " + base + "cols=" + std::to_string(port.cols)
                + "  " + base + "off=" + std::to_string(body.size()) + "\n";
        if (port.data != nullptr && port.bytes > 0) {
            const auto *bytes = static_cast<const unsigned char *>(port.data);
            body.insert(body.end(), bytes, bytes + port.bytes);
        }
    }
    lines += "outputs=" + std::to_string(ports.size()) + "\n";
    return send_frame(FrameType::result, request_id, dva::worker::build_payload(lines, body));
}

/// 取一个具名端口。找不到返回 nullptr。
[[maybe_unused]] const PortDesc *find_port(const std::vector<PortDesc> &ports,
                                           const std::string &name)
{
    for (const PortDesc &port : ports) {
        if (port.name == name) {
            return &port;
        }
    }
    return nullptr;
}

[[maybe_unused]] bool is_utf8_port(const PortDesc *port)
{
    return port != nullptr && port->type == "utf8";
}

[[maybe_unused]] std::string read_text_port(const std::string_view body, const PortDesc &port)
{
    if (port.offset > body.size() || port.count > body.size() - port.offset) {
        return {};
    }
    return std::string(body.data() + port.offset, static_cast<std::size_t>(port.count));
}

/// `engine.echo`：把 CALL 的二进制体原样回传。
/// 它不是业务算子，存在的理由是**证明二进制通路无损**：载荷里塞满 0x0A/0x0D/0x1A，
/// 若某一侧忘了 _setmode(_O_BINARY)，Windows 会把 0x0A 改写成 0x0D0A，字节数就对不上。
bool handle_echo(std::uint64_t request_id, const std::string &payload)
{
    std::string lines;
    std::string_view body;
    std::string why;
    if (!dva::worker::split_payload(payload, &lines, &body, &why)) {
        send_error(request_id, 1u, "payload 解析失败：" + why);
        return true;
    }
    // 端口键名必须是 `o<序号>.<字段>`：插件侧 parse_ports 按这个约定解析。
    std::string out = "op_id=engine.echo\nstatus=0\no0.name=echo\no0.type=f64_vec\n"
                      "o0.count="
            + std::to_string(body.size() / sizeof(double)) + "\no0.off=0\noutputs=1\n";
    std::vector<unsigned char> bytes(body.begin(), body.end());
    return send_frame(FrameType::result, request_id, dva::worker::build_payload(out, bytes));
}

#if DVA_WITH_BRIDGE

/// 把绑定表里的一条实参翻译成桥要的值。
///
/// 三个坑都在这里：
///   * `plotmod` 是常量 0（不出图）——位置各不相同（eemd/vmd 在 nstd/alpha 之前）；
///   * `angle_unit` 是 utf8 端口，`fixed_gear` 要**弧度**，目录默认 deg → 必须换算；
///   * 标量端口在 CALL 里是 f64（count=1），向量是 f64_vec。
struct PreparedArg
{
    bool is_scalar = false;
    double scalar = 0.0;
    std::vector<double> vector;
};

bool prepare_args(const Binding &binding, const std::vector<PortDesc> &ports,
                  const std::string_view body, std::vector<PreparedArg> *out, std::string *why)
{
    out->reserve(binding.args.size());
    for (const ArgSpec &spec : binding.args) {
        PreparedArg arg;
        if (spec.is_const) {
            arg.is_scalar = true;
            arg.scalar = spec.constant;
            out->push_back(std::move(arg));
            continue;
        }
        const PortDesc *port = find_port(ports, spec.name);
        if (port == nullptr) {
            *why = "缺少参数 " + spec.name;
            return false;
        }
        if (is_utf8_port(port)) {
            *why = "参数 " + spec.name + " 是文本，不能直接当数值传给 MATLAB";
            return false;
        }
        const std::uint64_t elements = port->count;
        if (port->offset > body.size()
            || elements > (body.size() - port->offset) / sizeof(double)) {
            *why = "参数 " + spec.name + " 的偏移越界";
            return false;
        }
        const auto *values = reinterpret_cast<const double *>(body.data() + port->offset);
        if (elements == 1 && port->type == "f64") {
            arg.is_scalar = true;
            arg.scalar = values[0];
        } else {
            arg.vector.assign(values, values + elements);
        }
        // deg→rad：`.m` 里直接 `cos(a)`，而目录的 `angle_unit` 默认是 deg。
        // 不做这一步**不会报错**，只会让轴承特征频率全错——最坏的一类错。
        if (spec.transform == "deg2rad_if_unit_is_deg") {
            bool degrees = true;
            if (!spec.unit_from.empty()) {
                const PortDesc *unit = find_port(ports, spec.unit_from);
                if (unit != nullptr && is_utf8_port(unit)) {
                    degrees = (read_text_port(body, *unit) != "rad");
                }
            }
            if (degrees) {
                constexpr double kPi = 3.14159265358979323846;
                if (arg.is_scalar) {
                    arg.scalar = arg.scalar * kPi / 180.0;
                } else {
                    for (double &value : arg.vector) {
                        value = value * kPi / 180.0;
                    }
                }
            }
        }
        out->push_back(std::move(arg));
    }
    return true;
}

/// 一次算子调用：参数翻译 → 桥 → 按绑定表装端口。
bool handle_matlab_call(std::uint64_t request_id, const Binding &binding,
                        const std::string &payload)
{
    std::string lines;
    std::string_view body;
    std::string why;
    if (!dva::worker::split_payload(payload, &lines, &body, &why)) {
        send_error(request_id, 1u, "payload 解析失败：" + why);
        return true;
    }
    HeaderLines header;
    if (!header.parse(lines, &why)) {
        send_error(request_id, 1u, "行式头解析失败：" + why);
        return true;
    }
    std::vector<PortDesc> ports;
    const std::uint32_t params = static_cast<std::uint32_t>(header.get_u64("params", 0));
    if (!dva::worker::parse_ports(header, "p", params, &ports, &why)) {
        send_error(request_id, 1u, "参数解析失败：" + why);
        return true;
    }
    std::vector<PreparedArg> args;
    if (!prepare_args(binding, ports, body, &args, &why)) {
        send_error(request_id, 1u, why);
        return true;
    }

    // 桥的入参
    std::vector<dva_bridge_arg> bridge_args(args.size());
    for (std::size_t i = 0; i < args.size(); ++i) {
        bridge_args[i].kind = args[i].is_scalar ? DVA_BRIDGE_ARG_SCALAR : DVA_BRIDGE_ARG_VECTOR;
        bridge_args[i].data = args[i].is_scalar ? &args[i].scalar : args[i].vector.data();
        bridge_args[i].count = args[i].is_scalar ? 1 : static_cast<int>(args[i].vector.size());
    }

    // 桥的出参：只登记"值端口"（矩阵拆分的 rows/cols 由本进程补，不从 MATLAB 取）
    std::vector<int> value_index; // binding.outs 下标 → bridge outs 下标
    std::vector<dva_bridge_out> outs;
    std::vector<std::vector<double>> buffers;
    for (std::size_t i = 0; i < binding.outs.size(); ++i) {
        const OutSpec &spec = binding.outs[i];
        if (spec.is_diag) {
            value_index.push_back(-1);
            continue;
        }
        // 初值给"输入点数"当容量提示：向量输出一次就够，矩阵输出会走一次扩容。
        std::size_t initial = 1;
        if (!args.empty() && !args[0].is_scalar) {
            initial = args[0].vector.size();
        }
        if (initial < 16) {
            initial = 16;
        }
        buffers.emplace_back(initial, 0.0);
        dva_bridge_out out{};
        out.from = spec.from;
        out.data = buffers.back().data();
        out.capacity = static_cast<int>(buffers.back().size());
        value_index.push_back(static_cast<int>(outs.size()));
        outs.push_back(out);
    }

    const auto started = std::chrono::steady_clock::now();
    char bridge_error[1024] = {};
    int produced = 0;
    int rc = DVA_BRIDGE_OK;
    // 最多三轮：第一轮用输入点数当容量，第二轮按桥报的"所需值"扩容（桥有结果缓存，
    // 第二轮不会重跑 MATLAB），第三轮只是兜底（真出现说明桥的尺寸报错了）。
    for (int attempt = 0; attempt < 3; ++attempt) {
        for (std::size_t k = 0; k < outs.size(); ++k) {
            outs[k].data = buffers[k].data();
            outs[k].capacity = static_cast<int>(buffers[k].size());
        }
        rc = dva_bridge_call(binding.func.c_str(), binding.nargout, bridge_args.data(),
                             static_cast<int>(bridge_args.size()), outs.data(),
                             static_cast<int>(outs.size()), &produced, bridge_error,
                             sizeof(bridge_error));
        if (rc != DVA_BRIDGE_BUFFER_TOO_SMALL) {
            break;
        }
        for (std::size_t k = 0; k < outs.size(); ++k) {
            const std::size_t need = static_cast<std::size_t>(outs[k].count);
            if (need > buffers[k].size()) {
                buffers[k].resize(need, 0.0);
            }
        }
    }
    if (rc != DVA_BRIDGE_OK) {
        send_error(request_id, 2u,
                   std::string("MATLAB 侧失败（") + binding.func + "）："
                           + (bridge_error[0] != '\0' ? bridge_error : "桥返回了未知错误"));
        return true;
    }
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - started)
                                    .count();

    // 按绑定表顺序装端口（与目录 outputs[] 逐个对齐，由 check_matlab_bindings.py 保证）
    std::vector<OutPort> ports_out;
    ports_out.reserve(binding.outs.size() + 4);
    std::string diag_text;
    double row_slots[8] = {};
    double col_slots[8] = {};
    std::size_t slot = 0;
    for (std::size_t i = 0; i < binding.outs.size(); ++i) {
        const OutSpec &spec = binding.outs[i];
        if (spec.is_diag) {
            // 诊断端口：与 m2c 的记账同源（§7.7），字段只写这个引擎确实知道的。
            diag_text = "{\"engine\":\"matlab\",\"mcr_version\":\"" + g_mcr_version
                    + "\",\"func\":\"" + binding.func
                    + "\",\"nargout\":" + std::to_string(binding.nargout) + ",\"elapsed_ms\":"
                    + std::to_string(elapsed_ms) + ",\"op_id\":\"" + binding.op_id + "\"}";
            OutPort port;
            port.name = spec.port;
            port.type = "utf8";
            port.rows = 1;
            port.cols = diag_text.size();
            port.data = diag_text.data();
            port.bytes = diag_text.size();
            port.count = diag_text.size();
            ports_out.push_back(port);
            continue;
        }
        const int index = value_index[i];
        if (index < 0) {
            continue;
        }
        const dva_bridge_out &out = outs[static_cast<std::size_t>(index)];
        std::vector<double> &values = buffers[static_cast<std::size_t>(index)];
        // 端口级换算（`scale`）：MATLAB 的原生量纲 → 目录声明的量纲。
        // 只改**本端口声明的那 count 个元素**（缓冲是按输入点数预分配的，后面可能有尾巴）。
        // 换算在装端口这一步做，而不是让插件侧再转一次——两个引擎必须交出同一量纲的值，
        // 否则"换引擎换一张图"（2026-11-11 的极坐标缺陷就是这么来的）。
        if (spec.scale != 1.0) {
            const std::size_t n = static_cast<std::size_t>(out.count);
            for (std::size_t k = 0; k < n && k < values.size(); ++k) {
                values[k] *= spec.scale;
            }
        }
        OutPort port;
        port.name = spec.port;
        port.type = out.is_matrix ? "f64_mat" : (out.count == 1 ? "f64" : "f64_vec");
        port.rows = static_cast<std::uint64_t>(out.rows);
        port.cols = static_cast<std::uint64_t>(out.cols);
        port.data = values.data();
        port.bytes = static_cast<std::uint64_t>(out.count) * sizeof(double);
        port.count = static_cast<std::uint64_t>(out.count);
        ports_out.push_back(port);
        if (spec.split) {
            if (slot >= 8) {
                send_error(request_id, 6u, "内部缺陷：矩阵拆分的标量槽位不够");
                return true;
            }
            row_slots[slot] = static_cast<double>(out.rows);
            col_slots[slot] = static_cast<double>(out.cols);
            OutPort rows_port;
            rows_port.name = spec.rows_port;
            rows_port.type = "f64";
            rows_port.rows = 1;
            rows_port.cols = 1;
            rows_port.data = &row_slots[slot];
            rows_port.bytes = sizeof(double);
            rows_port.count = 1;
            ports_out.push_back(rows_port);
            OutPort cols_port;
            cols_port.name = spec.cols_port;
            cols_port.type = "f64";
            cols_port.rows = 1;
            cols_port.cols = 1;
            cols_port.data = &col_slots[slot];
            cols_port.bytes = sizeof(double);
            cols_port.count = 1;
            ports_out.push_back(cols_port);
            ++slot;
        }
    }
    return emit_result(request_id, binding.op_id, ports_out);
}

#endif // DVA_WITH_BRIDGE

bool handle_call(std::uint64_t request_id, const std::string &payload)
{
    std::string lines;
    std::string_view body;
    std::string why;
    if (!dva::worker::split_payload(payload, &lines, &body, &why)) {
        send_error(request_id, 1u, "payload 解析失败：" + why);
        return true;
    }
    HeaderLines header;
    if (!header.parse(lines, &why)) {
        send_error(request_id, 1u, "行式头解析失败：" + why);
        return true;
    }
    const std::string op_id = header.get("op_id");
    if (op_id == "engine.echo") {
        return handle_echo(request_id, payload);
    }
#if DVA_WITH_BRIDGE
    if (const Binding *binding = find_binding(op_id)) {
        return handle_matlab_call(request_id, *binding, payload);
    }
#endif
    send_error(request_id, 3u /* UNSUPPORTED */,
               "worker 里没有算子 " + op_id
                       + "（本构建的能力见 HELLO 的 ops=N；绑定表在 ops/matlab-bindings.json）");
    return true;
}

} // namespace

int main(int argc, char **argv)
{
#ifdef _WIN32
    // 坑 1（§8.2）：文本模式会把 0x0A 改写成 0x0D0A，载荷逐字节损坏。第一件事就是切二进制。
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    // 把 stdout 复制成协议通道，再把真正的 stdout 接到 NUL：
    // 之后 MCR / MATLAB / libsvm 往标准输出打印什么都进不了帧管道。
    g_proto_out = _dup(_fileno(stdout));
    if (g_proto_out < 0) {
        return 1;
    }
    std::freopen("NUL", "w", stdout);
#endif
    bool exit_after_hello = false;
    bool crash_on_call = false;
    bool hang_on_call = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--exit-after-hello") == 0) {
            exit_after_hello = true;
        } else if (std::strcmp(argv[i], "--crash-on-call") == 0) {
            crash_on_call = true; // 测试用：模拟 worker 崩溃（§8.3 的重启路径）
        } else if (std::strcmp(argv[i], "--hang-on-call") == 0) {
            hang_on_call = true; // 测试用：模拟"MATLAB 侧卡住"（超时后必须杀进程）
        } else if (std::strncmp(argv[i], "--mcr-root=", 11) == 0) {
            g_mcr_root = argv[i] + 11;
        }
    }
    if (g_mcr_root.empty()) {
        const char *from_env = std::getenv("DVA_MCR_ROOT");
        if (from_env != nullptr) {
            g_mcr_root = from_env;
        }
    }
#ifdef _WIN32
    g_generation = static_cast<std::uint32_t>(GetTickCount64() & 0xffffffffull);
#else
    g_generation = static_cast<std::uint32_t>(std::rand());
#endif

    // 绑定表先解析：HELLO 的 ops 数来自它，解析失败就没有能力可报。
    std::string bindings_why;
    const bool bindings_ok = parse_bindings(&bindings_why);
    if (!bindings_ok) {
        g_mcr_error = bindings_why;
    }
#if DVA_WITH_BRIDGE
    if (bindings_ok) {
        std::string mcr_why;
        if (!setup_mcr(&mcr_why)) {
            // 不退出：HELLO 里如实写 mcr_ready=0 + mcr_reason，让宿主能上屏。
            // 退出会让宿主看到"worker 起不来"，分不清"没配 MCR"和"程序坏了"。
            g_mcr_error = mcr_why;
        } else {
            g_mcr_ready = true;
        }
    }
#endif

    if (!send_frame(FrameType::hello, 0, hello_payload())) {
        return 1;
    }
    if (exit_after_hello) {
        return 0;
    }

    for (;;) {
        unsigned char head[dva::worker::kHeaderBytes] = {};
        if (!read_full(head, sizeof(head))) {
            return 0; // 宿主关闭写端：正常退出路径
        }
        FrameHeader header;
        std::string why;
        if (!dva::worker::decode_header(head, &header, &why)) {
            send_error(0, 1u, "帧头非法：" + why);
            return 2; // 协议已不可信，不再尝试同步
        }
        std::string payload(static_cast<std::size_t>(header.payload_len), '\0');
        if (!payload.empty() && !read_full(&payload[0], payload.size())) {
            return 0;
        }
        switch (header.type) {
        case FrameType::hello_ack:
            break;
        case FrameType::call:
            if (crash_on_call) {
                // 故意崩溃：宿主必须能靠管道 EOF 发现，并重启一个新 generation。
                std::abort();
            }
            if (hang_on_call) {
                // 卡住不回：MATLAB 侧没有取消钩子（§8.1），宿主的唯一手段是超时后杀进程。
                for (;;) {
#ifdef _WIN32
                    Sleep(1000);
#else
                    std::this_thread::sleep_for(std::chrono::seconds(1));
#endif
                }
            }
            if (!handle_call(header.request_id, payload)) {
                return 0;
            }
            break;
        case FrameType::ping:
            if (!send_frame(FrameType::pong, header.request_id, std::string())) {
                return 0;
            }
            break;
        case FrameType::shutdown:
            return 0;
        default:
            send_error(header.request_id, 1u,
                       std::string("worker 不接受 ") + dva::worker::frame_type_name(header.type));
            break;
        }
    }
}
