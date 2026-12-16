// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 实例生命周期原型测试（P2-S2，T-PLG-023）。
// REQ-BRG-003 的 SCN-BRG-211..216。
//
// 验证 ABI v1.2 的 create_instance / destroy_instance 在真实动态库上成立：
// create → 调用 → destroy，以及非法句柄、重复 close、关闭后调用、卸载时兜底销毁。
// 这些正是 ADR-0005 补 #17/#18 两个结构性缺口的验收口径。
//
// 用法：dva_bridge_instances <v1.1插件> <v1.0模拟插件>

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
        std::fprintf(stderr, "%s\n", "用法: dva_bridge_instances <v1.1插件> <v1.0模拟插件>");
        return 2;
    }
    const std::string dir = std::string(DVA_TEST_TMP_DIR) + "/bridge_instances";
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

    // ------------------------------------------------------------ create → invoke → destroy
    {
        dva::bridge::plugin_host host;
        check(host.load(modern_path).ok, "setup：v1.2 插件加载成功");
        const dva::bridge::plugin_ref p = host.plugins().at(0);
        check(p.info().has_instance_lifecycle, "meta：插件报告实例生命周期可用");

        dva::bridge::instance_result created = dva::bridge::create_instance(p);
        check(created.ok, "create：create_instance 成功");
        check(created.instance != nullptr && created.instance->valid(), "create：句柄非空");

        const dva::bridge::invoke_reply ping =
                dva::bridge::invoke(p, created.instance->handle(), "test.instance.ping", {});
        check(ping.ok(), "invoke：带实例调用成功");
        check(ping.values.size() == 1u && ping.values[0] > 0.0, "invoke：实例号由插件返回（> 0）");

        // 第二个实例必须拿到不同的号——证明实例是独立的，不是"全局单例伪装"。
        dva::bridge::instance_result second = dva::bridge::create_instance(p);
        check(second.ok && second.instance->handle() != created.instance->handle(),
              "create：第二个实例是独立句柄");
        const dva::bridge::invoke_reply ping2 =
                dva::bridge::invoke(p, second.instance->handle(), "test.instance.ping", {});
        check(ping2.ok() && ping2.values[0] != ping.values[0], "invoke：两个实例的编号不同");

        // 关闭：第一次成功，第二次必须报"已关闭"，不能静默成功。
        const dva::bridge::unload_result closed = created.instance->close();
        check(closed.ok, "close：首次关闭成功");
        check(created.instance->closed(), "close：RAII 标记为已关闭");
        const dva::bridge::unload_result closed_again = created.instance->close();
        check(!closed_again.ok, "close：重复 close 被拒绝");
        check(closed_again.diag.code == dva::bridge::error_code::instance_invalid,
              "close：重复 close 的诊断码为 INSTANCE_INVALID");

        // 关闭后调用：插件必须拒绝（注册表里已经没有这个句柄），且不得崩溃。
        const dva::bridge::invoke_reply after_close =
                dva::bridge::invoke(p, created.instance->handle(), "test.instance.ping", {});
        check(!after_close.ok(), "invoke：关闭后调用被拒绝");
        check(after_close.status == DVA_STATUS_INVALID_VALUE,
              "invoke：关闭后调用返回 INVALID_VALUE");
        check(!after_close.error.empty(), "invoke：拒绝时带插件诊断");

        // 非法句柄：一个从未被创建过的指针值。
        void *bogus = reinterpret_cast<void *>(static_cast<std::uintptr_t>(0x1234));
        const dva::bridge::invoke_reply bad =
                dva::bridge::invoke(p, bogus, "test.instance.ping", {});
        check(!bad.ok() && bad.status == DVA_STATUS_INVALID_VALUE,
              "invoke：非法句柄返回 INVALID_VALUE（不崩溃）");

        // 无实例（instance = NULL）也必须被拒绝，而不是"当作无状态跑通"。
        const dva::bridge::invoke_reply no_instance =
                dva::bridge::invoke(p, nullptr, "test.instance.ping", {});
        check(!no_instance.ok(), "invoke：instance = NULL 时该算子被拒绝");
        check(no_instance.error.find("实例") != std::string::npos, "invoke：诊断说明需要有效实例");
    }

    // ------------------------------------------------------------ 卸载时兜底销毁
    {
        dva::bridge::plugin_host host;
        check(host.load(modern_path).ok, "cleanup：加载成功");
        const dva::bridge::plugin_ref p = host.plugins().at(0);
        dva::bridge::instance_result created = dva::bridge::create_instance(p);
        check(created.ok, "cleanup：创建实例");

        // 不显式 close，直接卸载：宿主必须在 dlclose 前销毁实例（ABI-SPEC §6.5）。
        const dva::bridge::unload_result unloaded = host.unload(p.id(), std::chrono::seconds(2));
        check(unloaded.ok, "cleanup：有活跃实例时卸载成功（宿主先销毁实例）");
        check(unloaded.error.empty(), "cleanup：实例销毁没有失败");

        // 卸载后再 close：不能崩，也不能假装成功。
        const dva::bridge::unload_result late = created.instance->close();
        check(!late.ok, "cleanup：卸载后 close 被拒绝（不崩溃）");
        check(late.diag.code == dva::bridge::error_code::not_ready,
              "cleanup：拒绝原因是 NOT_READY（插件已不在可用状态）");
    }

    // ------------------------------------------------------------ v1.1/v1.0 插件没有实例
    {
        dva::bridge::plugin_host host;
        check(host.load(legacy_path, 0u).ok, "legacy：v1.0 插件加载成功");
        const dva::bridge::plugin_ref p = host.plugins().at(0);
        check(!p.info().has_instance_lifecycle, "legacy：如实报告没有实例生命周期");
        const dva::bridge::instance_result created = dva::bridge::create_instance(p);
        check(!created.ok, "legacy：create_instance 被拒绝");
        check(created.diag.code == dva::bridge::error_code::instance_unsupported,
              "legacy：诊断码为 INSTANCE_UNSUPPORTED（不是含糊的失败）");

        // 无实例状态下，普通算子照常可用——不能因为"没有实例"就把插件判死。
        const dva::bridge::invoke_reply echo = dva::bridge::invoke(p, "test.echo", { 7.0 });
        check(echo.ok() && echo.values[0] == 7.0, "legacy：无实例时普通算子仍可用");
    }

    // ------------------------------------------------------------ 宿主析构时仍有活跃实例
    {
        {
            dva::bridge::plugin_host host;
            check(host.load(modern_path).ok, "scope：加载成功");
            const dva::bridge::plugin_ref p = host.plugins().at(0);
            dva::bridge::instance_result created = dva::bridge::create_instance(p);
            check(created.ok, "scope：创建实例后不关闭");
        } // 宿主析构 → unload_all → 销毁实例 → dlclose
        check(true, "scope：宿主析构能清理未关闭实例（无崩溃）");
    }

    std::printf("\nbridge.instances: %s (%d failure(s))\n", failures == 0 ? "PASS" : "FAIL",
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
