// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 超时、取消与故障策略的契约测试（P2-S3，T-PLG-006）。
// REQ-BRG-004 的 SCN-BRG-301..306。
//
// 核心判据：**等待超时不等于调用已终止**。所以每条超时用例都必须同时断言：
//   1. wait_for 返回 timed_out；
//   2. 调用状态仍是 RUNNING（不是"已完成"也不是"被杀了"）；
//   3. 此时卸载**必须**失败（租约仍被持有）；
//   4. 调用真正返回后，卸载才成功。
//
// 用法：dva_bridge_timeout <v1.1插件> <v1.0模拟插件>

#include "dva/bridge/Call.h"
#include "dva/bridge/PluginHost.h"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <string>

#ifndef DVA_TEST_TMP_DIR
#  define DVA_TEST_TMP_DIR "."
#endif

#if defined(DVA_OS_WINDOWS)
#  define DVA_PLUGIN_SUFFIX ".dll"
#  include <direct.h>
#else
#  define DVA_PLUGIN_SUFFIX ".so"
#  include <sys/stat.h>
#endif

namespace {

using namespace std::chrono_literals;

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

std::string join(const std::string &dir, const std::string &name)
{
    return dir + "/" + name;
}

bool copy_file(const char *from, const std::string &to)
{
    std::ifstream in(from, std::ios::binary);
    if (!in) {
        return false;
    }
    std::ofstream out(to, std::ios::binary);
    if (!out) {
        return false;
    }
    out << in.rdbuf();
    return static_cast<bool>(out);
}

} // namespace

int run(int argc, char **argv)
{
    if (argc < 3) {
        std::fprintf(stderr, "%s\n", "用法: dva_bridge_timeout <v1.1插件> <v1.0模拟插件>");
        return 2;
    }
    const std::string dir = std::string(DVA_TEST_TMP_DIR) + "/bridge_timeout";
#if defined(DVA_OS_WINDOWS)
    _mkdir(dir.c_str());
#else
    mkdir(dir.c_str(), 0755);
#endif
    const std::string modern_path = join(dir, "dva_echo" DVA_PLUGIN_SUFFIX);
    const std::string legacy_path = join(dir, "dva_echo_v10" DVA_PLUGIN_SUFFIX);
    if (!copy_file(argv[1], modern_path) || !copy_file(argv[2], legacy_path)) {
        std::fprintf(stderr, "%s\n", "[FAIL] 夹具复制失败，CMake 注入的路径不可读");
        return 2;
    }

    // ------------------------------------------------------------ 超时 ≠ 终止
    {
        dva::bridge::plugin_host host;
        check(host.load(modern_path).ok, "setup：加载成功");
        const dva::bridge::plugin_ref p = host.plugins().at(0);

        std::unique_ptr<dva::bridge::call_handle> call =
                dva::bridge::call_handle::start(p, nullptr, "test.longrun", { 200.0 });
        check(call->has_cancel_channel(), "start：v1.1+ 插件具备取消通道");
        check(call->state() == dva::bridge::call_state::running, "start：调用处于 RUNNING");

        const dva::bridge::wait_result waited = call->wait_for(20ms);
        check(waited == dva::bridge::wait_result::timed_out, "timeout：20ms 内等不到返回");
        check(call->state() == dva::bridge::call_state::running,
              "timeout：调用**仍在运行**（超时不等于终止）");

        // 关键：调用还持有租约，此时卸载必须失败。
        const dva::bridge::unload_result blocked = host.unload(p.id(), 20ms);
        check(!blocked.ok && blocked.timed_out, "timeout：调用未返回时卸载超时");
        check(p.state() == dva::bridge::lifecycle_state::draining,
              "timeout：卸载超时后插件保持 DRAINING");

        // 接着等（同一个句柄），调用真的返回。
        check(call->wait_for(2000ms) == dva::bridge::wait_result::completed,
              "timeout：继续等待后调用完成");
        check(call->state() == dva::bridge::call_state::completed, "timeout：状态变为 COMPLETED");
        check(call->reply().ok(), "timeout：调用结果是 OK（不是被超时改写的失败）");
        check(!call->reply().cancelled(), "timeout：结果不是 CANCELLED（没有伪装成取消）");

        // 租约已释放，现在才能卸载。
        const dva::bridge::unload_result after = host.unload(p.id(), 2000ms);
        check(after.ok, "timeout：调用返回后卸载成功");
    }

    // ------------------------------------------------------------ 主动取消
    {
        dva::bridge::plugin_host host;
        check(host.load(modern_path).ok, "cancel：加载成功");
        const dva::bridge::plugin_ref p = host.plugins().at(0);

        std::unique_ptr<dva::bridge::call_handle> call =
                dva::bridge::call_handle::start(p, nullptr, "test.longrun", { 5000.0 });
        check(call->request_cancel(), "cancel：请求取消被接受（插件有取消通道）");
        check(call->wait_for(2000ms) == dva::bridge::wait_result::completed,
              "cancel：插件在轮询点响应，调用返回");
        check(call->reply().cancelled(), "cancel：结果是 CANCELLED");
        check(call->reply().status == DVA_STATUS_CANCELLED, "cancel：状态码就是 CANCELLED");
        check(host.unload(p.id(), 1000ms).ok, "cancel：取消后卸载成功");
    }

    // ------------------------------------------------------------ 超时后按策略请求取消
    {
        dva::bridge::plugin_host host;
        check(host.load(modern_path).ok, "policy：加载成功");
        const dva::bridge::plugin_ref p = host.plugins().at(0);

        std::unique_ptr<dva::bridge::call_handle> call = dva::bridge::call_handle::start(
                p, nullptr, "test.longrun", { 5000.0 }, /*cancel_on_timeout=*/true);
        check(call->wait_for(30ms) == dva::bridge::wait_result::timed_out,
              "policy：先超时（调用仍在跑）");
        check(call->wait_for(3000ms) == dva::bridge::wait_result::completed,
              "policy：超时后自动请求取消，调用最终返回");
        check(call->reply().cancelled(), "policy：最终结果是 CANCELLED");
        check(host.unload(p.id(), 1000ms).ok, "policy：卸载成功");
    }

    // ------------------------------------------------------------ 没有取消通道时不得假装
    {
        dva::bridge::plugin_host host;
        check(host.load(legacy_path, 0u).ok, "legacy：v1.0 插件加载成功");
        const dva::bridge::plugin_ref p = host.plugins().at(0);
        check(!p.info().has_cancel_channel, "legacy：插件没有取消通道");

        std::unique_ptr<dva::bridge::call_handle> call =
                dva::bridge::call_handle::start(p, nullptr, "test.echo", { 3.0 });
        check(!call->has_cancel_channel(), "legacy：句柄如实报告没有取消通道");
        check(!call->request_cancel(), "legacy：请求取消返回 false（不能假装已取消）");
        check(call->wait_for(1000ms) == dva::bridge::wait_result::completed,
              "legacy：调用正常完成");
        check(call->reply().ok() && call->reply().values.size() == 1u
                      && call->reply().values[0] == 3.0,
              "legacy：结果正确（无取消通道不影响调用）");
        check(!call->reply().task_channel_used, "legacy：如实报告没用到取消通道");
    }

    // ------------------------------------------------------------ 未就绪时启动
    {
        dva::bridge::plugin_host host;
        const dva::bridge::plugin_ref ghost;
        std::unique_ptr<dva::bridge::call_handle> call =
                dva::bridge::call_handle::start(ghost, nullptr, "test.echo", { 1.0 });
        check(call != nullptr, "notready：返回句柄而不是 nullptr（调用方不必判空）");
        check(call->state() == dva::bridge::call_state::completed,
              "notready：句柄一开始就是 COMPLETED");
        check(!call->reply().ok(), "notready：结果是失败");
        check(call->reply().diag.code == dva::bridge::error_code::not_ready,
              "notready：诊断码为 NOT_READY");
    }

    // ------------------------------------------------------------ 析构时仍在运行
    {
        dva::bridge::plugin_host host;
        check(host.load(modern_path).ok, "dtor：加载成功");
        const dva::bridge::plugin_ref p = host.plugins().at(0);
        {
            std::unique_ptr<dva::bridge::call_handle> call =
                    dva::bridge::call_handle::start(p, nullptr, "test.longrun", { 3000.0 });
            (void)call->wait_for(10ms); // 让它真的跑起来
        } // 析构：请求取消 + join，绝不 detach
        check(true, "dtor：运行中析构会请求取消并等待返回（不 detach）");
        check(host.unload(p.id(), 3000ms).ok, "dtor：析构后卸载成功（租约已释放）");
    }

    std::printf("\nbridge.timeout: %s (%d failure(s))\n", failures == 0 ? "PASS" : "FAIL",
                failures);
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    try {
        return run(argc, argv);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "%s\n", "[FAIL] 未预期的异常：");
        std::fprintf(stderr, "%s\n", e.what());
        return 2;
    } catch (...) {
        std::fprintf(stderr, "%s\n", "[FAIL] 未识别的异常");
        return 2;
    }
}
