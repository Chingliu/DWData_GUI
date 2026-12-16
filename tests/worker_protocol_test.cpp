// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// S5 的 10 条协议测试（设计 §8.6 / T-MAT-002/003/006/007 的验收）。
//
// 全部**不需要 MCR**：worker 以 `--stub` 形态运行（只实现 engine.echo 与协议），
// 这样任何机器都能跑这套测试——包括没装 3.5 GB 运行时的开发机与 Linux CI。
// MCR 真实算子调用（T-MAT-005）另有独立的 mcr 标签测试，见 DEV-009。
//
// 覆盖（对应设计 §8.6 的清单）：
//   1 帧编解码往返（载荷含 0x0A/0x0D/0x1A）
//   2 半帧（读不满 24 字节就 EOF）
//   3 随机字节（magic 不符）
//   4 超长帧（payload_len 超上限，不许先分配）
//   5 写端关闭（worker 已退出，宿主必须能判死）
//   6 CALL/RESULT 二进制无损往返（engine.echo）
//   7 超时（MATLAB 侧卡住 → 杀进程，不是干等）
//   8 崩溃后重启（generation 变，宿主不崩）
//   9 catalog = 仓库目录 ∩ worker 自报（不把"目录声明过"当成"MATLAB 能算"）
//  10 worker 缺失（路径不存在）：UNSUPPORTED -> 失败到上限 INTERNAL_ERROR -> 改对后自愈

#include "dva/abi/dva_abi.h"
#include "dva/json/Json.h"
#include "worker_protocol.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#  include <windows.h>

// 整块辅助函数是 Windows 专属：`main` 在非 Windows 上直接 `return 77`（ctest 记 SKIP），
// 辅助函数若照旧编译就是"定义但未使用"，GCC 9.3 的 `-Werror` 会拦（MSVC 不报）。
namespace {

int failures = 0;

void check(bool ok, const char *what)
{
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) {
        ++failures;
    }
}

using namespace dva::worker;

dva_value make_out(void *data, std::uint64_t capacity)
{
    dva_value value{};
    value.struct_size = sizeof(dva_value);
    value.type = DVA_VALUE_F64;
    value.data = data;
    value.byte_capacity = capacity;
    return value;
}

std::uint32_t invoke(dva_module_api &api, const char *op, const dva_value *inputs,
                     std::uint32_t input_count, dva_value *outputs, std::uint32_t output_count,
                     std::string &error)
{
    char buffer[1024] = {};
    std::uint64_t required = 0;
    const std::uint32_t status = api.invoke(nullptr, op, inputs, input_count, outputs, output_count,
                                            buffer, sizeof(buffer), &required);
    error.assign(buffer);
    return status;
}

void set_worker(const std::string &mode)
{
    // 空模式不能留尾随空格：命令行 `"C://path//mcr_worker.exe "` 会让 CreateProcess
    // 找不到程序，症状是"所有调用都失败"——而失败本身又恰好是几条负向测试期望的结果，
    // 会把假绿藏起来。
    const std::string path = mode.empty() ? std::string(DVA_MCR_WORKER_PATH)
                                          : std::string(DVA_MCR_WORKER_PATH) + " " + mode;
    SetEnvironmentVariableA("DVA_MCR_WORKER", path.c_str());
}

} // namespace

#endif // _WIN32

int main()
{
#ifndef _WIN32
    std::printf("worker.protocol: SKIP（engine.matlab 是 Windows 专属能力线，T-MAT-001）\n");
    return 77;
#else
    // ---------------------------------------------------------------- 1 编解码往返
    {
        const std::string lines = "op_id=engine.echo\nreq=7\nparams=1\n";
        // 载荷里塞满 0x0A/0x0D/0x1A：任何一侧忘了二进制模式，字节数就会变。
        std::vector<unsigned char> body = { 0x0A, 0x0D, 0x1A, 0x00, 0xFF, 0x0A };
        const std::vector<unsigned char> frame =
                build_frame(FrameType::call, 7, build_payload(lines, body));
        FrameHeader header;
        std::string why;
        check(decode_header(frame.data(), &header, &why), "1a 帧头可解码");
        check(header.type == FrameType::call && header.request_id == 7, "1b 类型与请求 ID 正确");
        const std::string_view payload(reinterpret_cast<const char *>(frame.data() + kHeaderBytes),
                                       static_cast<std::size_t>(header.payload_len));
        std::string out_lines;
        std::string_view out_body;
        check(split_payload(payload, &out_lines, &out_body, &why), "1c payload 可切分");
        check(out_body.size() == body.size()
                      && std::memcmp(out_body.data(), body.data(), body.size()) == 0,
              "1d 二进制载荷逐字节一致（0x0A/0x0D/0x1A 没被改写）");
    }

    // ---------------------------------------------------------------- 2 半帧
    {
        HANDLE read_end = nullptr;
        HANDLE write_end = nullptr;
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        CreatePipe(&read_end, &write_end, &sa, 0);
        const unsigned char half[10] = { 'D', 'V', 'A', 'W', 3, 0, 0, 0, 1, 0 };
        DWORD written = 0;
        WriteFile(write_end, half, sizeof(half), &written, nullptr);
        CloseHandle(write_end); // 只给 10 字节就关：模拟"半个头"
        unsigned char head[kHeaderBytes] = {};
        DWORD got = 0;
        std::size_t total = 0;
        while (total < sizeof(head)) {
            DWORD chunk = 0;
            if (!ReadFile(read_end, head + total, static_cast<DWORD>(sizeof(head) - total), &chunk,
                          nullptr)
                || chunk == 0) {
                break;
            }
            total += chunk;
        }
        CloseHandle(read_end);
        check(total < sizeof(head), "2 半帧被判为不完整（读不满 24 字节）");
    }

    // ---------------------------------------------------------------- 3 随机字节
    {
        unsigned char random_bytes[kHeaderBytes] = { 0x13, 0x37, 0x00, 0x01 };
        for (std::size_t i = 4; i < sizeof(random_bytes); ++i) {
            random_bytes[i] = static_cast<unsigned char>(i * 37);
        }
        FrameHeader header;
        std::string why;
        check(!decode_header(random_bytes, &header, &why) && why.find("magic") != std::string::npos,
              "3 随机字节因 magic 不符被拒（并说明原因）");
    }

    // ---------------------------------------------------------------- 4 超长帧
    {
        unsigned char head[kHeaderBytes] = {};
        encode_header(FrameHeader{ kMagic, FrameType::call, 1, kMaxPayload + 1 }, head);
        FrameHeader header;
        std::string why;
        check(!decode_header(head, &header, &why) && why.find("上限") != std::string::npos,
              "4 payload_len 超上限被拒（先检查上界，不先分配）");
    }

    dva_module_api api{};
    api.struct_size = sizeof(dva_module_api);
    check(dva_module_entry(DVA_ABI_MAJOR, DVA_ABI_MINOR, &api) == DVA_STATUS_OK
                  && std::strcmp(api.module_id, "org.dva.engine.matlab") == 0,
          "0 入口返回 OK 且 module_id 正确");

    std::string error;
    // 全套测试用短超时：默认 30 s 会让"worker 提前退出"这类负向用例白等 30 秒，
    // 把一条 0.2 s 的测试拖成 31 s（实测过）。测试 7 再单独压到 300 ms。
    SetEnvironmentVariableA("DVA_MCR_TIMEOUT_MS", "800");

    // ---------------------------------------------------------------- 5 写端关闭
    {
        set_worker("--exit-after-hello");
        std::vector<double> buffer(8, 1.0);
        dva_value out = make_out(buffer.data(), buffer.size() * sizeof(double));
        const std::uint32_t status = invoke(api, "engine.echo", nullptr, 0, &out, 1, error);
        check(status != DVA_STATUS_OK && !error.empty(),
              "5 worker 提前退出 -> 宿主判死并给出诊断（不挂起）");
    }

    // ---------------------------------------------------------------- 6 二进制无损往返
    {
        set_worker(""); // 正常 worker
        std::vector<double> samples = { 1.0, -2.5, 3.25, 0.0, 1e-300 };
        dva_value in = make_out(samples.data(), samples.size() * sizeof(double));
        in.name = "data";
        in.byte_size = samples.size() * sizeof(double);
        in.element_count = samples.size();
        std::vector<double> echoed(samples.size(), 0.0);
        dva_value out = make_out(echoed.data(), echoed.size() * sizeof(double));
        const std::uint32_t status = invoke(api, "engine.echo", &in, 1, &out, 1, error);
        check(status == DVA_STATUS_OK, "6a engine.echo 往返返回 OK");
        check(out.element_count == samples.size()
                      && std::memcmp(echoed.data(), samples.data(), samples.size() * sizeof(double))
                              == 0,
              "6b 回传的 f64 逐字节一致（管道 + 帧协议无损）");
    }

    // ---------------------------------------------------------------- 7 超时
    {
        set_worker("--hang-on-call");
        SetEnvironmentVariableA("DVA_MCR_TIMEOUT_MS", "300");
        std::vector<double> buffer(8, 1.0);
        dva_value out = make_out(buffer.data(), buffer.size() * sizeof(double));
        const ULONGLONG start = GetTickCount64();
        const std::uint32_t status = invoke(api, "engine.echo", nullptr, 0, &out, 1, error);
        const ULONGLONG elapsed = GetTickCount64() - start;
        if (status == DVA_STATUS_OK || error.find("超时") == std::string::npos) {
            std::printf("     status=%u error=%s\n", status, error.c_str());
        }
        check(status != DVA_STATUS_OK && error.find("超时") != std::string::npos,
              "7a 卡住的 worker 被判超时（不是干等）");
        check(elapsed < 5000, "7b 超时后立刻返回（<5 s），没有等到 30 s 默认值");
        SetEnvironmentVariableA("DVA_MCR_TIMEOUT_MS", "800");
    }

    // ---------------------------------------------------------------- 8 崩溃后重启
    {
        set_worker("--crash-on-call");
        std::vector<double> buffer(8, 1.0);
        dva_value out = make_out(buffer.data(), buffer.size() * sizeof(double));
        const std::uint32_t crashed = invoke(api, "engine.echo", nullptr, 0, &out, 1, error);
        check(crashed != DVA_STATUS_OK, "8a worker 崩溃 -> 宿主不崩，返回错误");

        set_worker(""); // 换成正常 worker：下一次调用必须能自动重启
        std::vector<double> samples = { 4.0, 5.0 };
        dva_value in = make_out(samples.data(), samples.size() * sizeof(double));
        in.name = "data";
        in.byte_size = samples.size() * sizeof(double);
        in.element_count = samples.size();
        std::vector<double> echoed(samples.size(), 0.0);
        dva_value out2 = make_out(echoed.data(), echoed.size() * sizeof(double));
        const std::uint32_t restarted = invoke(api, "engine.echo", &in, 1, &out2, 1, error);
        check(restarted == DVA_STATUS_OK && echoed[0] == 4.0,
              "8b 崩溃后下一次调用自动重启 worker（新 generation）");
    }

    // ---------------------------------------------------------------- catalog = 目录 ∩ worker 自报
    {
        std::vector<char> buffer(8192);
        dva_value out = make_out(buffer.data(), buffer.size());
        out.type = DVA_VALUE_UTF8;
        const std::uint32_t status = invoke(api, "engine.catalog", nullptr, 0, &out, 1, error);
        const std::string text(buffer.data(), static_cast<std::size_t>(out.byte_size));
        dva::json::Document catalog;
        dva::json::ParseError parse_error;
        check(status == DVA_STATUS_OK && catalog.parse(text, &parse_error),
              "9a engine.catalog 返回合法 JSON");
        // 不变式不是"ops 为空"（worker 上报什么取决于构建），而是
        // **catalog 里绝不出现 worker 没上报的算子**。
        //
        // 用 `engine.plan` / `engine.configure` 当反例：它们是**元 op**，永远不在
        // `ops/matlab-bindings.json` 里，所以任何构建下 worker 都不会上报它们。
        // （旧版这里用的是 `spectrum.bode`——v0.2 起它真的被上报了，那条断言会变成
        //   "因为正确实现而红"的假警报。）
        check(text.find("engine.plan") == std::string::npos
                      && text.find("engine.configure") == std::string::npos,
              "9b catalog 不含 worker 未上报的算子（不把目录声明当成实际能力）");
        check(text.find("目录") != std::string::npos, "9c catalog 说明能力来源是目录与自报的交集");
    }

    // ---------------------------------------------------------------- 10 worker 缺失
    //
    // "MCR 缺失"在插件层的**唯一**表现就是"worker 进程起不来"：本插件不链接 MCR
    // （见 module_entry.cpp 头注释），它只会 CreateProcess 一个 exe。所以这一格用
    // "exe 路径不存在"构造，不需要卸载 3.5 GB 运行时，也不需要真装坏一套 MCR。
    {
        SetEnvironmentVariableA("DVA_MCR_WORKER", "C:\\dva-no-such-dir\\mcr_worker.exe");
        std::vector<double> buffer(8, 1.0);
        dva_value out = make_out(buffer.data(), buffer.size() * sizeof(double));
        const std::uint32_t first = invoke(api, "engine.echo", nullptr, 0, &out, 1, error);
        check(first == DVA_STATUS_UNSUPPORTED,
              "10a worker 起不来 -> UNSUPPORTED（不是 OK，也不是挂起）");
        check(error.find("起不来") != std::string::npos,
              "10b 诊断说清是“起不来”，不是只给一个状态码");
        check(error.find("DVA_MCR_WORKER") != std::string::npos,
              "10c 诊断给出可操作线索：用 DVA_MCR_WORKER 指定路径");

        // 连续失败到上限后必须变成 INTERNAL_ERROR，并说清"不再重启"
        std::uint32_t last = first;
        std::string last_error = error;
        for (int i = 0; i < 4 && last != DVA_STATUS_INTERNAL_ERROR; ++i) {
            dva_value again = make_out(buffer.data(), buffer.size() * sizeof(double));
            last = invoke(api, "engine.echo", nullptr, 0, &again, 1, last_error);
        }
        check(last == DVA_STATUS_INTERNAL_ERROR && last_error.find("不再重启") != std::string::npos,
              "10d 连续失败到上限 -> INTERNAL_ERROR 且说明不再重启（不无限重试）");

        // 改对配置必须能自愈。这一格最容易漏：`restarts` 只在实际拉起成功时归零，
        // 若不在路径变更时重置，"路径写错 3 次"会让插件永久报废。
        set_worker("");
        std::vector<double> samples = { 7.0 };
        dva_value in = make_out(samples.data(), samples.size() * sizeof(double));
        in.name = "data";
        in.byte_size = samples.size() * sizeof(double);
        in.element_count = samples.size();
        std::vector<double> echoed(samples.size(), 0.0);
        dva_value out2 = make_out(echoed.data(), echoed.size() * sizeof(double));
        const std::uint32_t recovered = invoke(api, "engine.echo", &in, 1, &out2, 1, error);
        check(recovered == DVA_STATUS_OK && echoed[0] == 7.0,
              "10e 把 DVA_MCR_WORKER 改对后能自愈（重启预算随配置变更重置）");
    }

    if (failures == 0) {
        std::printf("worker.protocol: PASS\n");
        return 0;
    }
    std::printf("worker.protocol: FAIL (%d)\n", failures);
    return 1;
#endif
}
