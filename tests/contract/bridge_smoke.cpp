// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// bridge 最小闭环契约测试（P1-S4，T-ENG-039..042）。
// REQ-BRG-001 的 SCN-BRG-001/002/004。
//
// 用共享夹具 echo 插件（ADR-0002）验证宿主侧的真实行为：
//   发现 → 加载 → 读元数据 →（负向）缺失/坏库/版本不兼容 → 保持可用 → 卸载。
//
// 用法：dva_bridge_smoke <v1.1插件路径> <v1.0模拟插件路径>
// 路径由 tests/CMakeLists.txt 用 $<TARGET_FILE:...> 注入。

#include "dva/bridge/PluginHost.h"

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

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

// 测试临时文件写进构建目录（不许污染源码树），目录每次清掉重建，保证用例独立。
std::string make_fixture_dir()
{
    const std::string dir = std::string(DVA_TEST_TMP_DIR) + "/bridge_smoke";
#if defined(DVA_OS_WINDOWS)
    _mkdir(dir.c_str()); // 已存在返回 -1，无所谓
#else
    mkdir(dir.c_str(), 0755);
#endif
    return dir;
}

std::string join(const std::string &dir, const std::string &name)
{
    return dir + "/" + name;
}

// from 用 const char*（CMake 注入的 argv 路径）、to 用 std::string：
// 类型不同，"写反了"在编译期就不成立——比 NOLINT 压掉 easily-swappable 更诚实。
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
    const std::string v11_source = argv[1];
    const std::string v10_source = argv[2];

    const std::string dir = make_fixture_dir();
    const std::string v11_path = join(dir, "dva_echo" DVA_PLUGIN_SUFFIX);
    const std::string v10_path = join(dir, "dva_echo_v10" DVA_PLUGIN_SUFFIX);
    const std::string junk_path = join(dir, "notaplugin" DVA_PLUGIN_SUFFIX);

    // 夹具就位：两个真插件 + 一个"后缀对但不是库"的文本文件。
    if (!copy_file(v11_source.c_str(), v11_path) || !copy_file(v10_source.c_str(), v10_path)) {
        // 规则（2026-10-23 实测）：含中文的窄字符串字面量里**不写反斜杠转义**。
        // MSVC 即使在 /utf-8 下，告警定位扫描仍按系统代码页成对读字节；中文字节
        // 与后续 ASCII 凑成双字节对时会把转义反斜杠吞掉，触发 C4819。所以换行
        // 一律用 "%s\n" 两段式（格式串纯 ASCII），消息里不带任何转义序列。
        std::fprintf(stderr, "%s\n", "[FAIL] 夹具复制失败，CMake 注入的路径不可读");
        return 2;
    }
    {
        std::ofstream junk(junk_path, std::ios::binary);
        junk << "this is definitely not a shared library\n";
    }

    // 1) 发现：不存在的目录返回空，不抛异常、不崩溃。
    check(dva::bridge::plugin_host::discover("no-such-dir-xyz").empty(),
          "discover：不存在的目录返回空");

    // 2) 发现：目录里的 3 个候选都被列出（发现只看后缀，合法性由加载判定）。
    const std::vector<std::string> found = dva::bridge::plugin_host::discover(dir);
    check(found.size() == 3, "discover：3 个候选（2 插件 + 1 冒名文本）");
    bool has_v11 = false;
    for (const std::string &path : found) {
        if (path.find("dva_echo" DVA_PLUGIN_SUFFIX) != std::string::npos) {
            has_v11 = true;
        }
    }
    check(has_v11, "discover：包含 dva_echo");

    // 3) 加载成功路径：元数据与 ABI 契约一致。
    {
        dva::bridge::plugin_host host;
        const dva::bridge::load_result r = host.load(v11_path);
        check(r.ok, "load：v1.1 插件加载成功");
        check(r.info.module_id == "test.echo", "load：module_id == test.echo");
        check(r.info.module_version == "0.3.0", "load：module_version == 0.3.0");
        check(r.info.abi_major == 1 && r.info.abi_minor == 2, "load：协商结果 1.2");
        check(r.info.has_cancel_channel, "load：invoke_ex 有效（取消通道存在）");
        check(r.info.has_instance_lifecycle, "load：v1.2 插件报告实例生命周期可用");
        check(host.plugins().size() == 1
                      && host.plugins().at(0).state() == dva::bridge::lifecycle_state::ready,
              "load：加载成功后状态为 READY");
        check(host.plugins().size() == 1 && host.failures().empty(),
              "load：成功计入 plugins，不进 failures");
    }

    // 4) 缺失路径：文件不存在 → 明确诊断，宿主不受影响（T-ENG-042）。
    {
        dva::bridge::plugin_host host;
        const dva::bridge::load_result missing = host.load(join(dir, "ghost.dll"));
        check(!missing.ok && !missing.error.empty(), "load：缺失文件失败且诊断非空");
        check(host.failures().size() == 1 && host.plugins().empty(),
              "load：失败计入 failures，plugins 不受影响");
    }

    // 5) 冒名路径：后缀对但不是库 → 失败且有诊断（宿主保持可用）。
    {
        dva::bridge::plugin_host host;
        const dva::bridge::load_result junk = host.load(junk_path);
        check(!junk.ok && !junk.error.empty(), "load：非插件文件失败且诊断非空");
    }

    // 6) 版本不兼容：宿主要求 minor 1，v1.0 插件如实拒绝（ABI_MISMATCH）；
    //    宿主记一条失败后继续加载 v1.1 —— 这就是"保持可用"。
    {
        dva::bridge::plugin_host host;
        const dva::bridge::load_result stale = host.load(v10_path, 1u);
        check(!stale.ok, "load：要求 minor 1 时 v1.0 插件被拒绝");
        check(stale.error.find("ABI_MISMATCH") != std::string::npos,
              "load：诊断里写明 ABI_MISMATCH");
        const dva::bridge::load_result ok = host.load(v11_path, 1u);
        check(ok.ok, "load：同一宿主随后成功加载 v1.1 插件");
        check(host.failures().size() == 1 && host.plugins().size() == 1,
              "load：失败与成功各归各位");
    }

    // 7) 兼容路径：要求 minor 0 时 v1.0 插件可加载，取消通道如实报告为无。
    {
        dva::bridge::plugin_host host;
        const dva::bridge::load_result r = host.load(v10_path, 0u);
        check(r.ok, "load：minor 0 兼容 v1.0 插件");
        check(!r.info.has_cancel_channel, "load：v1.0 插件没有取消通道");
        check(r.info.abi_minor == 0, "load：协商结果 1.0");
    }

    // 8) 卸载后宿主继续可用（T-ENG-041：正确卸载）。
    {
        dva::bridge::plugin_host host;
        check(host.load(v11_path).ok, "load：卸载前加载成功");
        host.unload_all();
        check(host.plugins().empty(), "unload_all：清空已加载插件");
        check(host.load(v11_path).ok, "load：卸载后同一宿主可再次加载");
    }

    std::printf("\nbridge.smoke: %s (%d failure(s))\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}

// 测试体用 std::string，异常必须拦在 main 里（bugprone-exception-escape）：
// "测试崩溃"与"测试失败"是两回事，前者会让整批结果作废。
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
