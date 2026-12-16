// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// bridge invoke 契约测试（P1-S4，T-ENG-041）。
// REQ-BRG-001 的 SCN-BRG-003。
//
// 覆盖：F64 往返、未实现算子、异常拦截、取消、进度、"不可取消"算子的
// 诚实声明、v1.0 插件无取消通道时的降级语义、对未加载插件的调用防护。
//
// 用法：dva_bridge_invoke <v1.1插件> <v1.0模拟插件>

#include "dva/bridge/PluginHost.h"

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
        std::fprintf(stderr, "%s%s%s\n", "用法: ", argv[0], " <v1.1插件> <v1.0模拟插件>");
        return 2;
    }

    const std::string dir = std::string(DVA_TEST_TMP_DIR) + "/bridge_invoke";
#if defined(DVA_OS_WINDOWS)
    _mkdir(dir.c_str());
#else
    mkdir(dir.c_str(), 0755);
#endif
    const std::string v11_path = join(dir, "dva_echo" DVA_PLUGIN_SUFFIX);
    const std::string v10_path = join(dir, "dva_echo_v10" DVA_PLUGIN_SUFFIX);
    if (!copy_file(argv[1], v11_path) || !copy_file(argv[2], v10_path)) {
        std::fprintf(stderr, "%s\n", "[FAIL] 夹具复制失败，CMake 注入的路径不可读");
        return 2;
    }

    dva::bridge::plugin_host host;
    check(host.load(v11_path).ok, "load：v1.1 插件加载成功");
    const dva::bridge::plugin_ref p = host.plugins().at(0);

    // 1) F64 往返：echo 原样返回；给了 task_control 就走 invoke_ex。
    {
        dva::bridge::task_control task;
        const dva::bridge::invoke_reply r =
                dva::bridge::invoke(p, "test.echo", { 1.5, -2.0, 3.25 }, &task);
        check(r.ok(), "invoke：test.echo 成功");
        check(r.values.size() == 3 && r.values[0] == 1.5 && r.values[1] == -2.0
                      && r.values[2] == 3.25,
              "invoke：输出与输入逐元素相等");
        check(r.task_channel_used, "invoke：给了 task_control 就经 invoke_ex 调用");
    }

    // 2) 未实现的算子：UNSUPPORTED + 插件诊断非空（不是符号缺失也不是崩）。
    {
        const dva::bridge::invoke_reply r = dva::bridge::invoke(p, "test.nosuch", { 1.0 });
        check(r.status == DVA_STATUS_UNSUPPORTED, "invoke：未实现算子返回 UNSUPPORTED");
        check(!r.error.empty(), "invoke：失败路径诊断非空");
    }

    // 3) 插件内异常：在 ABI 边界被拦成 INTERNAL_ERROR + 诊断。
    {
        const dva::bridge::invoke_reply r = dva::bridge::invoke(p, "test.throw", { 1.0 });
        check(r.status == DVA_STATUS_INTERNAL_ERROR, "invoke：插件异常拦截为 INTERNAL_ERROR");
        check(!r.error.empty(), "invoke：异常路径诊断非空");
    }

    // 4) 进度：短任务正常跑完，进度回调被调用过。
    {
        dva::bridge::task_control task;
        const dva::bridge::invoke_reply r = dva::bridge::invoke(p, "test.longrun", { 60.0 }, &task);
        check(r.ok(), "invoke：未取消的 longrun 成功");
        check(task.last_progress.load() > 0.0, "invoke：进度回调真实发生过");
        check(r.task_channel_used, "invoke：长任务走取消通道");
    }

    // 5) 取消：调用前置位，插件在首个轮询点返回 CANCELLED。
    {
        dva::bridge::task_control task;
        task.cancel_requested.store(1, std::memory_order_release);
        const dva::bridge::invoke_reply r =
                dva::bridge::invoke(p, "test.longrun", { 500.0 }, &task);
        check(r.cancelled(), "invoke：预置取消得到 CANCELLED");
        check(r.values.empty(), "invoke：取消后不产出结果载荷");
    }

    // 6) 能力诚实：不可协作取消的算子必须显式 UNSUPPORTED，不能假装取消或跑完。
    {
        dva::bridge::task_control task;
        task.cancel_requested.store(1, std::memory_order_release);
        const dva::bridge::invoke_reply r =
                dva::bridge::invoke(p, "test.uncancellable", { 1.0 }, &task);
        check(r.status == DVA_STATUS_UNSUPPORTED, "invoke：不可取消算子如实报 UNSUPPORTED");
        check(!r.error.empty(), "invoke：其诊断说明了替代方案");
    }

    // 7) 取消后的插件可复用（取消不是终态，instance 不作废）。
    {
        dva::bridge::task_control task;
        task.cancel_requested.store(1, std::memory_order_release);
        check(dva::bridge::invoke(p, "test.longrun", { 500.0 }, &task).cancelled(),
              "invoke：取消一次成功");
        task.cancel_requested.store(0, std::memory_order_release);
        check(dva::bridge::invoke(p, "test.longrun", { 30.0 }, &task).ok(),
              "invoke：同一插件取消后可再次调用");
    }

    // 8) v1.0 插件没有 invoke_ex：请求取消通道时如实报告"没用到"，调用本身成功。
    {
        check(host.load(v10_path, 0u).ok, "load：v1.0 插件加载成功");
        const dva::bridge::plugin_ref old = host.plugins().at(1);
        dva::bridge::task_control task;
        const dva::bridge::invoke_reply r = dva::bridge::invoke(old, "test.echo", { 9.0 }, &task);
        check(r.ok(), "invoke：v1.0 插件经 invoke 调用成功");
        check(!r.task_channel_used, "invoke：v1.0 插件没有取消通道（如实报告）");
        check(r.values.size() == 1 && r.values[0] == 9.0, "invoke：v1.0 插件结果正确");
    }

    // 9) 对未加载插件调用：明确诊断，不崩。
    {
        const dva::bridge::plugin_ref ghost;
        const dva::bridge::invoke_reply r = dva::bridge::invoke(ghost, "test.echo", { 1.0 });
        check(!r.ok() && !r.error.empty(), "invoke：未加载插件返回失败与诊断");
    }

    std::printf("\nbridge.invoke: %s (%d failure(s))\n", failures == 0 ? "PASS" : "FAIL", failures);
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
