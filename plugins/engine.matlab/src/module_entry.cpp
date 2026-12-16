// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// engine.matlab 插件（设计 §8 / T-MAT-001…003、007、011…013）。**Windows 专属能力线**：
// 麒麟上 MCR 初始化会在 libmwcppmicroservices.so 里段错误（实测），所以本插件在非 Windows
// 平台只导出入口并返回 UNSUPPORTED——"不向麒麟宣称可用"是声明，不是保守。
//
// 本插件**不链接 MCR**：它只负责拉起 `mcr_worker.exe` 并用匿名管道说话。
// 这个分工让插件在没装 MCR 的机器上也能编译、加载、报错（错误要能说清原因）。
//
// ## MCR 目录从哪来
//
// `DVA_MCR_ROOT`（进程环境变量）。为什么不走 `engine.configure`：`engine.configure` 的
// 参数是**目录声明的**（`catalog.json` 里只有 `fft_backend`），而 `BridgeEngineLease`
// 只转发目录声明过的参数——要塞一个 `mcr_root` 进去就得改目录，而目录是**跨引擎契约**，
// 不该为了一个引擎的配置项改动（§18 的变更门槛）。环境变量是这个进程里唯一"跨引擎中立"
// 的配置通道，`DVA_MCR_WORKER` 早已是同样的做法。
//
// 配置变更即重建会话：`ensure_session` 同时比较 worker 路径与 MCR 目录。只比路径的话，
// "换了 MCR 目录但还在用老 worker"会表现为配置静默失效——比报错难查得多。

#include "dva/abi/dva_abi.h"
#include "catalog_data.h"
#include "dva/json/Json.h"
#include "worker_protocol.h"

#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#ifdef _WIN32
#  include <windows.h>
#endif

namespace dva {
namespace engine {

namespace {

const char *const kModuleId = "org.dva.engine.matlab";
/// v0.2：从"只有 featureAnalysis"扩到 25 个算子（绑定表驱动）。
const char *const kModuleVersion = "0.1.0-p5";
/// 单次调用默认超时（设计 §8.3）：EMD 这类分钟级算子由调用方按算子调大。
/// 可用环境变量 `DVA_MCR_TIMEOUT_MS` 覆盖——测试要把 30 s 压到几百毫秒，
/// 否则"超时后杀进程"这条路径永远测不到。
constexpr std::uint64_t kDefaultTimeoutMs = 30000;

#ifdef _WIN32
std::uint64_t call_timeout_ms()
{
    char buffer[32] = {};
    const DWORD length = GetEnvironmentVariableA("DVA_MCR_TIMEOUT_MS", buffer, sizeof(buffer));
    if (length == 0 || length >= sizeof(buffer)) {
        return kDefaultTimeoutMs;
    }
    const unsigned long long value = std::strtoull(buffer, nullptr, 10);
    return (value >= 50ull && value <= 600000ull) ? static_cast<std::uint64_t>(value)
                                                  : kDefaultTimeoutMs;
}
#endif
constexpr std::uint32_t kMaxRestarts = 3;

uint32_t fail(uint32_t status, char *error, std::uint64_t capacity, std::uint64_t *required,
              const std::string &message)
{
    const std::size_t length = message.size();
    if (required != nullptr) {
        *required = length + 1;
    }
    if (error != nullptr && capacity > 0) {
        const std::size_t copy = (length + 1 < capacity) ? length
                                                        : static_cast<std::size_t>(capacity - 1);
        if (copy > 0) {
            std::memcpy(error, message.c_str(), copy);
        }
        error[copy] = '\0';
    }
    return status;
}

/// 并发闸门。
///
/// `bridge::invoke` 的租约**不是互斥**（`PluginHost::acquire_lease` 只 `++active_calls_`
/// 并查状态），而本插件的 `g_session` 是进程级单例、worker 协议也约定"同时只有一个在飞
/// 请求"。离线页是同步调用所以一直没暴露；在线分析接线后就是两个消费者打同一个引擎。
/// 所以串行化放在这里（阻塞排队，不是失败返回）——失败会让用户看到"引擎忙"，
/// 而他真正需要的是"等一会儿"。
std::mutex g_mutex;

#ifdef _WIN32

/// 一次 worker 会话。generation 每次拉起新进程都变，用来丢弃**过期响应**（T-MAT-007）。
struct Session
{
    HANDLE to_worker = nullptr;   ///< 写端（worker 的 stdin）
    HANDLE from_worker = nullptr; ///< 读端（worker 的 stdout）
    HANDLE process = nullptr;
    std::uint32_t generation = 0;
    std::string engine_version;
    std::string mcr_version;             ///< worker 自报（读 VersionInfo.xml，读不到就是 unknown）
    bool mcr_ready = false;              ///< worker 是否成功把 runtime\win64 加进搜索路径
    std::vector<std::string> worker_ops; ///< worker 在 HELLO 里自报的算子（不猜 MATLAB 有什么）
    std::uint64_t next_request = 1;
    std::uint32_t restarts = 0;
    bool alive = false;
    std::string spawned_path; ///< 拉起时用的 worker 路径；变了就重建会话
    std::string spawned_root; ///< 拉起时用的 MCR 目录；变了也重建
    /// 上一次**尝试**拉起时用的路径。与 `spawned_path` 不同：失败时 `spawned_path`
    /// 不会更新，于是"路径写错 3 次"会把 `restarts` 卡在上限，改对了也不再尝试。
    std::string attempted_path;
};

Session g_session;

std::string worker_path()
{
    char buffer[MAX_PATH] = {};
    const DWORD length = GetEnvironmentVariableA("DVA_MCR_WORKER", buffer, MAX_PATH);
    if (length > 0 && length < MAX_PATH) {
        return std::string(buffer, length);
    }
    return "mcr_worker.exe"; // 找不到就交给 CreateProcess 按 PATH 找，失败时报清楚
}

/// 当前配置的 MCR 目录（空串 = 没配）。
std::string mcr_root()
{
    char buffer[1024] = {};
    const DWORD length = GetEnvironmentVariableA("DVA_MCR_ROOT", buffer, sizeof(buffer));
    if (length > 0 && length < sizeof(buffer)) {
        return std::string(buffer, length);
    }
    return {};
}

bool read_exact(HANDLE handle, void *buffer, std::size_t bytes, std::uint64_t timeout_ms,
                std::string *why)
{
    auto *cursor = static_cast<unsigned char *>(buffer);
    std::size_t done = 0;
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    while (done < bytes) {
        DWORD available = 0;
        if (!PeekNamedPipe(handle, nullptr, 0, nullptr, &available, nullptr)) {
            *why = "管道已断开（worker 已退出）";
            return false;
        }
        if (available == 0) {
            if (GetTickCount64() >= deadline) {
                *why = "等待 worker 响应超时";
                return false;
            }
            Sleep(2);
            continue;
        }
        DWORD want = static_cast<DWORD>(bytes - done);
        if (available < want) {
            want = available;
        }
        DWORD got = 0;
        if (!ReadFile(handle, cursor + done, want, &got, nullptr) || got == 0) {
            *why = "读管道失败";
            return false;
        }
        done += got;
    }
    return true;
}

bool write_exact(HANDLE handle, const void *buffer, std::size_t bytes, std::string *why)
{
    const auto *cursor = static_cast<const unsigned char *>(buffer);
    std::size_t done = 0;
    while (done < bytes) {
        DWORD put = 0;
        if (!WriteFile(handle, cursor + done, static_cast<DWORD>(bytes - done), &put, nullptr)) {
            *why = "写管道失败（worker 可能已退出）";
            return false;
        }
        done += put;
    }
    return true;
}

void close_session()
{
    // 固定顺序（§8.2.2 的线程生命周期）：先让 generation 失效（alive=false），
    // 再关写端让 worker 读到 EOF 自行退出，最后才杀进程与回收句柄。
    g_session.alive = false;
    g_session.mcr_ready = false;
    if (g_session.to_worker != nullptr) {
        CloseHandle(g_session.to_worker);
        g_session.to_worker = nullptr;
    }
    if (g_session.from_worker != nullptr) {
        CloseHandle(g_session.from_worker);
        g_session.from_worker = nullptr;
    }
    if (g_session.process != nullptr) {
        if (WaitForSingleObject(g_session.process, 200) == WAIT_TIMEOUT) {
            TerminateProcess(g_session.process, 1);
            WaitForSingleObject(g_session.process, 1000);
        }
        CloseHandle(g_session.process);
        g_session.process = nullptr;
    }
}

/// 把 `--mcr-root=<dir>` 拼进命令行。含空格的路径必须带引号，否则 CreateProcess 会把
/// 空格后的部分当新参数（症状是 worker 收到半截路径 → "找不到 mclmcrrt9_9.dll"）。
std::string mcr_root_arg(const std::string &root)
{
    if (root.empty()) {
        return {};
    }
    std::string trimmed = root;
    while (!trimmed.empty() && (trimmed.back() == '\\' || trimmed.back() == '/')) {
        trimmed.pop_back();
    }
    if (trimmed.find(' ') != std::string::npos) {
        return " --mcr-root=\"" + trimmed + "\"";
    }
    return " --mcr-root=" + trimmed;
}

bool start_session(std::string *why)
{
    close_session();
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE child_stdin_read = nullptr;
    HANDLE parent_write = nullptr;
    HANDLE child_stdout_write = nullptr;
    HANDLE parent_read = nullptr;
    if (!CreatePipe(&child_stdin_read, &parent_write, &sa, 0)
        || !CreatePipe(&parent_read, &child_stdout_write, &sa, 0)) {
        *why = "CreatePipe 失败";
        return false;
    }
    // 宿主侧的两个句柄不能被继承，否则孙进程会一直持有管道，EOF 永远等不到。
    SetHandleInformation(parent_write, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(parent_read, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = child_stdin_read;
    si.hStdOutput = child_stdout_write;
    si.hStdError = child_stdout_write;

    // 环境变量里可能带参数（`...\mcr_worker.exe --hang-on-call`）：只给**exe 部分**
    // 加引号，参数原样接在后面。整串加引号会让 CreateProcess 把参数当成文件名的一部分，
    // 报"找不到程序"——而"找不到程序"恰好是几条负向测试期望的结果，会藏住假绿。
    const std::string path = worker_path();
    const std::string root = mcr_root();
    std::string exe = path;
    std::string args;
    const std::size_t space = path.find(' ');
    if (space != std::string::npos) {
        exe = path.substr(0, space);
        args = path.substr(space);
    }
    std::string command =
            "\"" + exe + "\"" + args + mcr_root_arg(root); // CreateProcessA 要可写缓冲
    PROCESS_INFORMATION pi{};
    const BOOL created = CreateProcessA(nullptr, command.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(child_stdin_read);
    CloseHandle(child_stdout_write);
    if (!created) {
        CloseHandle(parent_write);
        CloseHandle(parent_read);
        *why = "CreateProcess 失败（找不到 " + path + "？用 DVA_MCR_WORKER 指定）";
        return false;
    }
    CloseHandle(pi.hThread);
    g_session.spawned_path = path;
    g_session.spawned_root = root;
    g_session.to_worker = parent_write;
    g_session.from_worker = parent_read;
    g_session.process = pi.hProcess;
    g_session.next_request = 1;

    // HELLO 握手：generation 与 worker 自报的能力都从这里来。
    unsigned char head[dva::worker::kHeaderBytes] = {};
    std::string read_why;
    if (!read_exact(g_session.from_worker, head, sizeof(head), 5000, &read_why)) {
        *why = "worker 没有发 HELLO：" + read_why;
        close_session();
        return false;
    }
    dva::worker::FrameHeader header;
    if (!dva::worker::decode_header(head, &header, &read_why)) {
        *why = "HELLO 帧头非法：" + read_why;
        close_session();
        return false;
    }
    std::string payload(static_cast<std::size_t>(header.payload_len), '\0');
    if (!payload.empty()
        && !read_exact(g_session.from_worker, &payload[0], payload.size(), 5000, &read_why)) {
        *why = "HELLO 载荷读取失败：" + read_why;
        close_session();
        return false;
    }
    std::string lines;
    std::string_view body;
    if (!dva::worker::split_payload(payload, &lines, &body, &read_why)) {
        *why = "HELLO 载荷格式非法：" + read_why;
        close_session();
        return false;
    }
    dva::worker::HeaderLines hello;
    if (!hello.parse(lines, &read_why)) {
        *why = "HELLO 行式头非法：" + read_why;
        close_session();
        return false;
    }
    if (hello.get_u64("protocol", 0) != dva::worker::kProtocolVersion) {
        *why = "协议版本不匹配（worker " + hello.get("protocol") + "，宿主 "
               + std::to_string(dva::worker::kProtocolVersion) + "）";
        close_session();
        return false;
    }
    g_session.generation = static_cast<std::uint32_t>(hello.get_u64("gen", 0));
    g_session.engine_version = hello.get("engine");
    g_session.mcr_version = hello.get("mcr_version", "unknown");
    g_session.mcr_ready = hello.get_u64("mcr_ready", 0) != 0;
    // worker 自报的能力。目录里声明什么、MATLAB 侧能不能算，是两件事——
    // 拿 HELLO 的清单去过滤目录，才不会"目录里有、实际算不了"。
    g_session.worker_ops = hello.prefix_values("op");
    g_session.alive = true;
    return true;
}

bool ensure_session(char *error, std::uint64_t capacity, std::uint64_t *required, uint32_t *status)
{
    // worker 路径/参数变了就重建：否则"改了配置但还在用老进程"，
    // 表现为配置不生效——这种沉默的失效比报错难查得多。
    const std::string path = worker_path();
    const std::string root = mcr_root();
    if (g_session.alive && (g_session.spawned_path != path || g_session.spawned_root != root)) {
        close_session();
    }
    // 配置变了就重新给足重启预算。否则 `DVA_MCR_WORKER` 写错 3 次之后插件永久报废：
    // 即使把路径改对，`restarts` 已经在上限上，`ensure_session` 直接返回"不再重启"，
    // 一次都不会再试（R14 失败矩阵发现的——"改对配置能不能自愈"是矩阵里必问的一格）。
    if (g_session.attempted_path != path) {
        g_session.attempted_path = path;
        g_session.restarts = 0;
    }
    if (g_session.alive) {
        return true;
    }
    if (g_session.restarts >= kMaxRestarts) {
        *status = fail(DVA_STATUS_INTERNAL_ERROR, error, capacity, required,
                       "MATLAB worker 连续崩溃 " + std::to_string(g_session.restarts)
                           + " 次，不再重启（上限 " + std::to_string(kMaxRestarts)
                           + "）；检查 MCR 安装与 plotAnalysis 组件");
        return false;
    }
    std::string why;
    if (!start_session(&why)) {
        ++g_session.restarts;
        *status = fail(DVA_STATUS_UNSUPPORTED, error, capacity, required,
                       "MATLAB worker 起不来：" + why);
        return false;
    }
    g_session.restarts = 0;
    return true;
}

uint32_t write_text(const std::string &text, dva_value *outputs, uint32_t output_count)
{
    if (output_count < 1) {
        return DVA_STATUS_INVALID_ARGUMENT;
    }
    dva_value *out = &outputs[0];
    out->type = DVA_VALUE_UTF8;
    out->element_count = text.size();
    out->byte_size = text.size();
    if (out->data == nullptr || out->byte_capacity < text.size()) {
        return DVA_STATUS_BUFFER_TOO_SMALL;
    }
    std::memcpy(out->data, text.data(), text.size());
    return DVA_STATUS_OK;
}

uint32_t do_catalog(dva_value *outputs, uint32_t output_count, char *error, std::uint64_t capacity,
                    std::uint64_t *required)
{
    if (output_count < 1) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, capacity, required,
                    "engine.catalog 需要 1 个输出");
    }
    // 必须先拉起 worker：MATLAB 侧有哪些算子，**只有 worker 自己知道**（HELLO 自报）。
    // 不 spawn 就返回一个猜出来的目录，等于把"目录里声明过"当成"实际能算"。
    std::uint32_t status = DVA_STATUS_OK;
    if (!ensure_session(error, capacity, required, &status)) {
        return status;
    }
    std::set<std::string> supported(g_session.worker_ops.begin(), g_session.worker_ops.end());
    // engine.echo 是协议自测用的，不是分析算子，不进目录。
    supported.erase("engine.echo");

    json::Document doc;
    json::ParseError parse_error;
    if (!doc.parse(catalog_json(), &parse_error)) {
        return fail(DVA_STATUS_INTERNAL_ERROR, error, capacity, required,
                    "内置目录解析失败：" + parse_error.message);
    }
    const json::Value ops = doc.root().member("ops");

    std::string text;
    json::Writer writer(text);
    writer.begin_object();
    writer.key("schema_version");
    writer.value(static_cast<long long>(1));
    writer.key("engine_version");
    writer.value(g_session.engine_version.empty() ? std::string(kModuleVersion)
                                                 : g_session.engine_version);
    writer.key("mcr_version");
    writer.value(g_session.mcr_version);
    writer.key("mcr_ready");
    writer.value(g_session.mcr_ready);
    writer.key("mcr_root");
    writer.value(mcr_root());
    writer.key("note");
    writer.value("engine.matlab 的能力 = 仓库目录 ∩ worker 自报。worker 未上报的算子一律不声明，"
                 "宿主不应据此认为 MATLAB 侧能算它们（m2c 才是默认引擎）");
    writer.key("backends");
    writer.begin_array();
    writer.value("matlab");
    writer.end_array();
    writer.key("ops");
    writer.begin_array();
    for (std::size_t i = 0; i < ops.size(); ++i) {
        const json::Value op = ops.at(i);
        const std::string op_id(op.member("op_id").string());
        if (supported.find(op_id) == supported.end()) {
            continue;
        }
        // **只报 op_id**（+ 质量等级）。
        //
        // 这份 JSON 的职责是"能力声明"，不是"目录副本"：参数/输出/单位以仓库的
        // `ops/catalog.json` 为准（那是跨引擎契约），引擎再把它们抄一遍只会制造
        // 第二份事实源。而且抄一遍的代价是体积——25 个算子带上 params/outputs 后
        // 远超目录给 `engine.catalog` 声明的 8192 字节，宿主直接 BUFFER_TOO_SMALL
        // （2026-10-31 实测：worker 协议测试 9a 就是这么红的）。
        writer.begin_object();
        writer.key("op_id");
        writer.value(op_id);
        writer.key("quality");
        writer.value(op.member("quality").member("quality").string());
        writer.end_object();
    }
    writer.end_array();
    writer.end_object();

    return write_text(text, outputs, output_count);
}

/// `engine.configure`：本引擎没有可调参数（配置走 `DVA_MCR_ROOT` / `DVA_MCR_WORKER`
/// 环境变量，理由见文件头），所以它的语义是"**重读配置并重建会话**"——
/// 这正是设置页"检测"按钮需要的动作：改完环境变量后强制探一次。
uint32_t do_configure(dva_value *outputs, uint32_t output_count, char *error,
                      std::uint64_t capacity, std::uint64_t *required)
{
    if (output_count < 2) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, capacity, required,
                    "engine.configure 需要 2 个输出");
    }
    close_session();
    g_session.restarts = 0;
    g_session.attempted_path.clear();
    std::uint32_t status = DVA_STATUS_OK;
    const bool ok = ensure_session(error, capacity, required, &status);
    outputs[0].type = DVA_VALUE_F64;
    outputs[0].element_count = 1;
    outputs[0].byte_size = sizeof(double);
    if (outputs[0].data == nullptr || outputs[0].byte_capacity < sizeof(double)) {
        return DVA_STATUS_BUFFER_TOO_SMALL;
    }
    const double applied = ok ? 1.0 : 0.0;
    std::memcpy(outputs[0].data, &applied, sizeof(double));

    const std::string backend = ok ? std::string("matlab") : std::string("matlab(unavailable)");
    outputs[1].type = DVA_VALUE_UTF8;
    outputs[1].element_count = backend.size();
    outputs[1].byte_size = backend.size();
    if (outputs[1].data == nullptr || outputs[1].byte_capacity < backend.size()) {
        return DVA_STATUS_BUFFER_TOO_SMALL;
    }
    std::memcpy(outputs[1].data, backend.data(), backend.size());
    return ok ? DVA_STATUS_OK : status;
}

uint32_t do_call(const char *op_id, const dva_value *inputs, uint32_t input_count,
                 dva_value *outputs, uint32_t output_count, char *error, std::uint64_t capacity,
                 std::uint64_t *required)
{
    uint32_t status = DVA_STATUS_OK;
    if (!ensure_session(error, capacity, required, &status)) {
        return status;
    }
    if (input_count > dva::worker::kMaxParams) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, capacity, required, "参数个数超过协议上限");
    }

    // 组装 CALL：行式头 + 二进制体（所有 f64 载荷首尾相接，偏移写进头里）。
    std::string lines = std::string("op_id=") + op_id + "\n";
    lines += "req=" + std::to_string(g_session.next_request) + "\n";
    lines += "gen=" + std::to_string(g_session.generation) + "\n";
    lines += "params=" + std::to_string(input_count) + "\n";
    std::vector<unsigned char> body;
    for (uint32_t i = 0; i < input_count; ++i) {
        const dva_value &value = inputs[i];
        const std::string name = (value.name != nullptr) ? value.name : "";
        std::string type = "f64_vec";
        uint64_t count = value.element_count;
        if (value.type == DVA_VALUE_UTF8) {
            type = "utf8";
            count = value.byte_size;
        } else if (value.element_count == 1 && value.byte_size == sizeof(double)) {
            type = "f64";
            count = 1;
        }
        const std::string base = "p" + std::to_string(i) + ".";
        lines += base + "name=" + name + "  " + base + "type=" + type + "  " + base
                 + "count=" + std::to_string(count) + "  " + base
                 + "off=" + std::to_string(body.size()) + "\n";
        if (value.data != nullptr && value.byte_size > 0) {
            const auto *bytes = static_cast<const unsigned char *>(value.data);
            body.insert(body.end(), bytes, bytes + value.byte_size);
        }
    }
    const std::vector<unsigned char> frame = dva::worker::build_frame(
        dva::worker::FrameType::call, g_session.next_request,
        dva::worker::build_payload(lines, body));
    ++g_session.next_request;

    std::string why;
    if (!write_exact(g_session.to_worker, frame.data(), frame.size(), &why)) {
        close_session();
        return fail(DVA_STATUS_INTERNAL_ERROR, error, capacity, required,
                    "向 worker 写 CALL 失败：" + why + "（下次调用会重启 worker）");
    }

    unsigned char head[dva::worker::kHeaderBytes] = {};
    if (!read_exact(g_session.from_worker, head, sizeof(head), call_timeout_ms(), &why)) {
        // 超时的唯一处理是**杀进程**：MATLAB 侧没有取消钩子（§8.1）。
        close_session();
        return fail(DVA_STATUS_INTERNAL_ERROR, error, capacity, required,
                    "等待 worker 结果失败：" + why + "（worker 已终止，下次调用重启）");
    }
    dva::worker::FrameHeader header;
    if (!dva::worker::decode_header(head, &header, &why)) {
        close_session();
        return fail(DVA_STATUS_INTERNAL_ERROR, error, capacity, required, "结果帧头非法：" + why);
    }
    std::string payload(static_cast<std::size_t>(header.payload_len), '\0');
    if (!payload.empty() && !read_exact(g_session.from_worker, &payload[0], payload.size(),
                                        call_timeout_ms(), &why)) {
        close_session();
        return fail(DVA_STATUS_INTERNAL_ERROR, error, capacity, required, "结果载荷读取失败：" + why);
    }

    std::string result_lines;
    std::string_view result_body;
    if (!dva::worker::split_payload(payload, &result_lines, &result_body, &why)) {
        return fail(DVA_STATUS_INTERNAL_ERROR, error, capacity, required, "结果载荷格式非法：" + why);
    }
    dva::worker::HeaderLines result;
    if (!result.parse(result_lines, &why)) {
        return fail(DVA_STATUS_INTERNAL_ERROR, error, capacity, required, "结果行式头非法：" + why);
    }
    if (header.type == dva::worker::FrameType::error) {
        const std::uint32_t worker_status = static_cast<std::uint32_t>(result.get_u64("status", 1));
        const std::string message(result_body);
        const uint32_t mapped = (worker_status == 3u) ? DVA_STATUS_UNSUPPORTED
                                                      : DVA_STATUS_INVALID_VALUE;
        return fail(mapped, error, capacity, required,
                    message.empty() ? "worker 返回错误但没有消息" : message);
    }
    if (header.type != dva::worker::FrameType::result) {
        return fail(DVA_STATUS_INTERNAL_ERROR, error, capacity, required,
                    std::string("期望 RESULT，收到 ") + dva::worker::frame_type_name(header.type));
    }

    const uint32_t declared = static_cast<uint32_t>(result.get_u64("outputs", 0));
    std::vector<dva::worker::PortDesc> ports;
    if (!dva::worker::parse_ports(result, "o", declared, &ports, &why)) {
        return fail(DVA_STATUS_INTERNAL_ERROR, error, capacity, required, "结果端口非法：" + why);
    }
    if (declared > output_count) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, capacity, required,
                    "worker 返回 " + std::to_string(declared) + " 个输出，宿主只给了 "
                        + std::to_string(output_count));
    }
    // **先把所有端口的尺寸填完，再统一判容量**（GAP-10）。
    //
    // ABI 规定 BUFFER_TOO_SMALL 时 `element_count`/`byte_size` 报的是**所需**值；
    // 旧写法在第一个放不下的端口上就 return，后面几路的所需尺寸一个都没报——
    // 宿主扩容时只能猜后面几路，而矩阵算子的尺寸恰恰是猜不出来的。
    bool too_small = false;
    for (uint32_t i = 0; i < declared; ++i) {
        const dva::worker::PortDesc &port = ports[i];
        dva_value &out = outputs[i];
        const std::uint64_t bytes = port.count * ((port.type == "utf8") ? 1u : sizeof(double));
        // 先检查上界再运算：offset + bytes 的写法会溢出。
        if (port.offset > result_body.size() || bytes > result_body.size() - port.offset) {
            return fail(DVA_STATUS_INTERNAL_ERROR, error, capacity, required,
                        "端口 " + port.name + " 的偏移越界");
        }
        out.type = (port.type == "utf8") ? DVA_VALUE_UTF8 : DVA_VALUE_F64;
        out.element_count = port.count;
        out.byte_size = bytes;
        if (out.data == nullptr || out.byte_capacity < bytes) {
            too_small = true;
        }
    }
    if (too_small) {
        // 报"缺多少"而不是只说"不够"：调用方按这个值扩容，一次就能对上。
        std::string detail;
        for (uint32_t i = 0; i < declared; ++i) {
            if (outputs[i].data != nullptr && outputs[i].byte_capacity >= outputs[i].byte_size) {
                continue;
            }
            if (!detail.empty()) {
                detail += "；";
            }
            const std::uint64_t unit = (ports[i].type == "utf8") ? 1u : sizeof(double);
            detail += ports[i].name + " 需要 " + std::to_string(outputs[i].element_count)
                    + " 元素，给了 " + std::to_string(outputs[i].byte_capacity / unit);
        }
        return fail(DVA_STATUS_BUFFER_TOO_SMALL, error, capacity, required,
                    "输出缓冲不足：" + detail);
    }
    for (uint32_t i = 0; i < declared; ++i) {
        const dva::worker::PortDesc &port = ports[i];
        std::memcpy(outputs[i].data, result_body.data() + port.offset,
                    static_cast<std::size_t>(outputs[i].byte_size));
    }
    return DVA_STATUS_OK;
}

#else // !_WIN32

// 非 Windows：没有 MCR（T-MAT-001）。这里不定义任何会话状态，
// 入口直接 UNSUPPORTED——"编进去了但一调就崩"是最坏的形态。

#endif

uint32_t invoke_impl(void *, const char *op_id, const dva_value *inputs, uint32_t input_count,
                     dva_value *outputs, uint32_t output_count, char *error,
                     uint64_t error_capacity, uint64_t *error_required)
{
    if (op_id == nullptr) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, error_capacity, error_required,
                    "op_id 为空");
    }
#ifdef _WIN32
    // 串行化整次调用（含 catalog/configure）：g_session 与 worker 协议都是单飞语义。
    std::lock_guard<std::mutex> lock(g_mutex);
    if (std::strcmp(op_id, "engine.catalog") == 0) {
        return do_catalog(outputs, output_count, error, error_capacity, error_required);
    }
    if (std::strcmp(op_id, "engine.configure") == 0) {
        return do_configure(outputs, output_count, error, error_capacity, error_required);
    }
    if (std::strcmp(op_id, "engine.plan") == 0) {
        // 本引擎**不做形状预演**：矩阵输出的尺寸依赖数据（EMD 层数），算完才知道。
        // 与其编一个上界（会被当成精确值，导致 shape_mismatch），不如如实说"没有"，
        // 让宿主走容量协商（BUFFER_TOO_SMALL → 按所需值扩容 → 桥的结果缓存回放）。
        return fail(DVA_STATUS_UNSUPPORTED, error, error_capacity, error_required,
                    "engine.matlab 不提供形状预演：矩阵输出尺寸依赖数据，"
                    "容量靠 BUFFER_TOO_SMALL 协商（宿主会按所需值重试一次）");
    }
    return do_call(op_id, inputs, input_count, outputs, output_count, error, error_capacity,
                   error_required);
#else
    // 平台声明（T-MAT-001）：麒麟上 MCR 起不来（实测段错误），这里必须明确拒绝，
    // 而不是"编进去了但一调就崩"。
    (void)op_id;
    (void)inputs;
    (void)input_count;
    (void)outputs;
    (void)output_count;
    return fail(DVA_STATUS_UNSUPPORTED, error, error_capacity, error_required,
                "engine.matlab 是 Windows 专属能力：本平台没有可用的 MATLAB Runtime（T-MAT-001）");
#endif
}

} // namespace

uint32_t DVA_CALL module_entry(uint32_t host_major, uint32_t host_minor, dva_module_api *out_api)
{
    if (out_api == nullptr || out_api->struct_size < DVA_ABI_API_V1_0_SIZE) {
        return DVA_STATUS_INVALID_ARGUMENT;
    }
    if (host_major != DVA_ABI_MAJOR || !DVA_ABI_HOST_MINOR_ACCEPTED(host_minor)) {
        return DVA_STATUS_ABI_MISMATCH;
    }
    const uint32_t capacity = out_api->struct_size;
    std::memset(out_api, 0, capacity);
    out_api->abi_major = DVA_ABI_MAJOR;
    out_api->abi_minor = DVA_ABI_MINOR;
    out_api->module_id = kModuleId;
    out_api->module_version = kModuleVersion;
    out_api->invoke = &invoke_impl;
    out_api->struct_size = capacity < sizeof(dva_module_api) ? capacity : sizeof(dva_module_api);
    return DVA_STATUS_OK;
}

} // namespace engine
} // namespace dva

extern "C" DVA_ABI_EXPORT uint32_t DVA_CALL dva_module_entry(uint32_t host_major,
                                                            uint32_t host_minor,
                                                            dva_module_api *out_api)
{
    return dva::engine::module_entry(host_major, host_minor, out_api);
}
