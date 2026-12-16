// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `EngineRouter` 的判据（T-UI-020）。**纯单元测试**：不碰插件、不碰 MCR。
//
// 为什么这几条必须有：路由是"哪个引擎算"的唯一判定点，而它错了的表现是
// **数值悄悄变了**（同一个算子换了个实现），没有任何报错。所以每一条都要断言
// 到"具体返回了哪个 id、有没有留痕"，而不是"没崩"。
//
// 特别注意第 2 条：`scopes.online = ""` 时 `resolve(op, kOnline)` 必须跟随 default，
// 而 default 又**不能等于**测试里用的 scope 值——否则"继承"与"显式相同"分不开
// （本仓记过的假绿形态：默认值恰好等于期望值）。

#include "engine_router.h"
#include "settings.h"

#include <cstdio>
#include <set>
#include <string>

namespace {

int g_failures = 0;

void check(bool ok, const char *what, const std::string &detail = {})
{
    std::printf("[%s] %s%s%s\n", ok ? "ok" : "FAIL", what, detail.empty() ? "" : " — ",
                detail.c_str());
    if (!ok) {
        ++g_failures;
    }
}

dva::app::Settings base_settings()
{
    dva::app::Settings settings;
    settings.engine_default = "m2c";
    return settings;
}

/// 只有 m2c 支持 spectrum.bode；两个引擎都支持 spectrum.envelope。
dva::app::EngineRouter make_router(dva::app::Settings settings)
{
    static const std::set<std::string> m2c_ops{ "spectrum.bode", "spectrum.envelope" };
    static const std::set<std::string> matlab_ops{ "spectrum.envelope" };
    return dva::app::EngineRouter(
            std::move(settings), [](const std::string &engine_id, const std::string &op_id) {
                const auto &set = (engine_id == dva::app::kEngineIdM2c) ? m2c_ops : matlab_ops;
                return set.find(op_id) != set.end();
            });
}

} // namespace

int main()
{
    // 1) 默认走 m2c，且是"继承"来的
    {
        const dva::app::EngineRouter router = make_router(base_settings());
        const dva::app::EngineChoice choice =
                router.resolve("spectrum.bode", dva::app::EngineScope::kOffline);
        check(choice.engine_id == dva::app::kEngineIdM2c, "1a 默认引擎是 m2c", choice.engine_id);
        check(choice.inherited, "1b 没有覆盖时 inherited=true");
        check(choice.note.empty(), "1c 没有回退时不留痕");
    }

    // 2) 作用域覆盖：offline=matlab 只影响 offline
    {
        dva::app::Settings settings = base_settings();
        settings.engine_scope_offline = "matlab";
        const dva::app::EngineRouter router = make_router(settings);
        const dva::app::EngineChoice offline =
                router.resolve("spectrum.envelope", dva::app::EngineScope::kOffline);
        const dva::app::EngineChoice online =
                router.resolve("spectrum.envelope", dva::app::EngineScope::kOnline);
        check(offline.engine_id == dva::app::kEngineIdMatlab, "2a offline 用 matlab",
              offline.engine_id);
        check(!offline.inherited, "2b offline 是覆盖来的（inherited=false）");
        check(online.engine_id == dva::app::kEngineIdM2c, "2c online 不受 offline 影响",
              online.engine_id);
        check(online.inherited, "2d online 仍然继承 default");
    }

    // 3) 按算子覆盖优先于作用域
    {
        dva::app::Settings settings = base_settings();
        settings.engine_scope_offline = "matlab";
        settings.engine_ops["spectrum.envelope"] = "m2c";
        const dva::app::EngineRouter router = make_router(settings);
        const dva::app::EngineChoice choice =
                router.resolve("spectrum.envelope", dva::app::EngineScope::kOffline);
        check(choice.engine_id == dva::app::kEngineIdM2c, "3a ops 覆盖 > 作用域", choice.engine_id);
    }

    // 4) **能力校验不静默**：选了 MCR 但它没这个算子 → 回退到 m2c 并留痕
    {
        dva::app::Settings settings = base_settings();
        settings.engine_default = "matlab"; // 全选 MCR
        const dva::app::EngineRouter router = make_router(settings);
        const dva::app::EngineChoice supported =
                router.resolve("spectrum.envelope", dva::app::EngineScope::kOffline);
        const dva::app::EngineChoice unsupported =
                router.resolve("spectrum.bode", dva::app::EngineScope::kOffline);
        check(supported.engine_id == dva::app::kEngineIdMatlab, "4a MCR 支持的算子用 MCR",
              supported.engine_id);
        check(supported.note.empty(), "4b 支持时不产生回退说明");
        check(unsupported.engine_id == dva::app::kEngineIdM2c, "4c 不支持的算子回退到 m2c",
              unsupported.engine_id);
        check(!unsupported.note.empty(), "4d 回退**必须留痕**（否则用户查不出数值为什么没变）",
              unsupported.note);
    }

    // 5) 两个引擎都不支持 → 仍然返回 default，并说明"都不可用"
    {
        dva::app::Settings settings = base_settings();
        const dva::app::EngineRouter router = make_router(settings);
        const dva::app::EngineChoice choice =
                router.resolve("gear.planet", dva::app::EngineScope::kOffline);
        check(choice.engine_id == dva::app::kEngineIdM2c, "5a 都不可用时仍给 default");
        check(!choice.note.empty(), "5b 都不可用要留痕", choice.note);
    }

    // 6) 未知引擎名 → 回退 default 并说明（配置手改坏了不能崩）
    {
        dva::app::Settings settings = base_settings();
        settings.engine_scope_offline = "matlab9";
        const dva::app::EngineRouter router = make_router(settings);
        const dva::app::EngineChoice choice =
                router.resolve("spectrum.envelope", dva::app::EngineScope::kOffline);
        check(choice.engine_id == dva::app::kEngineIdM2c, "6a 未知引擎名回退 default");
        check(choice.note.find("不认识") != std::string::npos, "6b 说明是「名字不认识」",
              choice.note);
    }

    // 7) 短名 ↔ 引擎 id 的映射（配置里存短名，代码里用 id）
    {
        check(dva::app::engine_id_from_name("m2c") == dva::app::kEngineIdM2c, "7a m2c 映射");
        check(dva::app::engine_id_from_name("matlab") == dva::app::kEngineIdMatlab,
              "7b matlab 映射");
        check(dva::app::engine_id_from_name("nope").empty(), "7c 未知短名给空串");
        check(dva::app::engine_name_from_id(dva::app::kEngineIdMatlab) == "matlab", "7d id → 短名");
    }

    if (g_failures == 0) {
        std::printf("engine_router: PASS\n");
        return 0;
    }
    std::printf("engine_router: FAIL（%d 条）\n", g_failures);
    return 1;
}
