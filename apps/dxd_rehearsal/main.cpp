// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 两段式打开的"第一段"：**一次性子进程**，只做 `io.probe`（= open + close），
// 用退出码回答"这个文件会不会把读取器打死"（DEV-012）。
//
// ## 为什么必须是独立可执行文件，不能是宿主里的一个模式
//
// 宿主的 `main` 加一个隐藏开关，等于给产品留一个"用错参数就进入异常流程"的入口，
// 而且那个入口只有测试在用、没人维护。独立小程序的失败面是**零**的：它只有
// "跑完 / 崩掉 / 没起来"三种结果，没有 UI、没有配置、没有状态。
//
// ## 为什么它不经过 `PluginTestDataReader`
//
// 那个适配器里就装着"先派子进程试开"的逻辑。若本程序也走它，就是
// 子进程 → 再派子进程 → 无限递归。这里**直接调 ABI 上的 `io.probe`**，
// 从结构上不可能递归——不是靠一个环境变量开关来"记得跳过"。
//
// ## 退出码就是契约（父进程只看它）
//
//   0  probe 说能打开
//   3  probe 干净地拒了（没崩）
//   2  环境问题：插件加载失败 / 没有 io.dxd（**没验证文件**，不是"文件坏"）
//   4  参数用法错
//   其它（含 0xC0000005 这类异常码）= 崩了
//
// 2 与 3 必须分开：2 表示"我们没能力判断"，3 表示"判断了，不行"。
// 混成一个码，父进程就会把"没装 SDK"报成"文件损坏"。

#include "dva/bridge/PluginHost.h"
#include "dva/bridge/Value.h"

#include <cstdio>
#include <optional>
#include <string>
#include <vector>

namespace {

constexpr int kCanOpen = 0;
constexpr int kRejected = 3;
constexpr int kEnvProblem = 2;
constexpr int kUsage = 4;

/// 与 `reader.cpp` 里的 `text_of` 同一语义：SDK 回填的字符串可能不带结尾 0。
std::string text_of(const char *buf, std::size_t capacity)
{
    std::size_t n = 0;
    while (n < capacity && buf[n] != '\0')
    {
        ++n;
    }
    return std::string(buf, n);
}

} // namespace

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 3)
    {
        std::fprintf(stderr, "用法：%s <io.dxd 插件路径> <文件路径>\n", argv[0]);
        return kUsage;
    }
    const std::string plugin_path = argv[1];
    const std::string target = argv[2];

    dva::bridge::plugin_host host;
    const dva::bridge::load_result loaded = host.load(plugin_path);
    if (!loaded.ok)
    {
        std::fprintf(stderr, "rehearsal: 插件加载失败 %s\n", loaded.error.c_str());
        return kEnvProblem;
    }
    const std::optional<dva::bridge::plugin_ref> plugin = host.find("io.dxd");
    if (!plugin.has_value())
    {
        std::fprintf(stderr, "rehearsal: 加载到的不是 io.dxd（%s）\n", loaded.info.module_id.c_str());
        return kEnvProblem;
    }

    using dva::bridge::value;
    std::vector<value> in;
    in.push_back(value::owned_utf8("path", target));
    char fmt[32] = {0};
    char ver[32] = {0};
    char why[512] = {0};
    std::vector<value> outs;
    outs.push_back(value::writable_utf8("format", fmt, sizeof(fmt) - 1));
    outs.push_back(value::writable_utf8("sdk_version", ver, sizeof(ver) - 1));
    outs.push_back(value::writable_utf8("reason", why, sizeof(why) - 1));

    // 必须建实例：`io.probe` 的实现本身无状态，但 ABI 的派发要求实例非空
    // （实测 instance=nullptr 时 invoke 直接失败，不是插件返回的失败）。
    dva::bridge::instance_result inst = dva::bridge::create_instance(plugin.value());
    if (!inst.ok || inst.instance == nullptr)
    {
        std::fprintf(stderr, "rehearsal: 建实例失败 %s\n", inst.error.c_str());
        return kEnvProblem;
    }

    std::fprintf(stderr, "rehearsal: probing\n");
    const dva::bridge::invoke_reply reply = dva::bridge::invoke(
        plugin.value(), inst.instance->handle(), "io.probe", in, outs, nullptr);
    const bool ok = reply.ok();
    std::fprintf(stderr, "rehearsal: can_open=%d format=%s sdk=%s reason=%s\n", ok ? 1 : 0,
                 text_of(fmt, sizeof(fmt) - 1).c_str(), text_of(ver, sizeof(ver) - 1).c_str(),
                 text_of(why, sizeof(why) - 1).c_str());
    return ok ? kCanOpen : kRejected;
}
