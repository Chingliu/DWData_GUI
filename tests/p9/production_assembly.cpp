// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// T-UI-013 的契约测试：生产装配（`OpCatalogAdapter` + `EngineFacadeAdapter`）。
//
// 存在理由：P9 详细设计 §8.7.5 写着"**禁止**用 tests/p5 的 FakeCatalog /
// StubOkEngine 冒充生产装配"。所以这条测试**只碰真目录与真插件**：
//
//   1. 真 `ops/catalog.json` → `OpCatalogAdapter`（28 个算子）
//   2. 真 `dva_engine_m2c.dll` → `plugin_host` → `EngineFacadeAdapter`
//   3. 真调 `spectrum.bode`（合成正弦，确定性，不依赖外部夹具）
//   4. 断言数值：64 Hz 正弦的幅值峰必须落在 64 Hz 那根谱线上
//
// 第 4 条是关键：只断言"status == ok"证明不了引擎算对了——旧系统"跑通但算错"
// 正是这么来的。这里给一个**已知答案**的输入。
//
// 输出协议：`p9.production_assembly: PASS` / `FAIL: <原因>`；
// 插件不在时 `SKIP: ...` 且退出码 2（not_run，不是 fail）。

#include "adapters/engine_facade.h"
#include "adapters/op_catalog.h"
#include "plugin_paths.h"

#include "dva/application/ports/OpCatalog.h"
#include "dva/bridge/PluginHost.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

void check(bool ok, const char *what, const std::string &detail = {})
{
    if (!ok) {
        ++g_failures;
        std::printf("  [FAIL] %s%s%s\n", what, detail.empty() ? "" : " — ", detail.c_str());
    } else {
        std::printf("  [ok]   %s\n", what);
    }
}

std::string read_file(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return {};
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

/// 引擎插件的落点：由 CMake 注入 `bin/<cfg>/plugins`（DVA-BTL-001 B）。
///
/// 这里是**产品布局**，不是构建树里某个按目录名拼出来的位置——原先那张
/// 候选表（build-p9/build/build-ui × Release/Debug）在换一棵构建树时集体失效，
/// 而失败形态是 SKIP，看起来像"没构建"，不像路径错。
std::string find_engine_library()
{
    // 路径由 CMake 注入完整产物名（见 `plugin_paths.h`）：MSVC 上是
    // `plugins/engine.m2c/Release/dva_engine_m2c.dll`，麒麟上是
    // `plugins/engine.m2c/dva_engine_m2c.so`。原先写死 "Release/" + ".dll"
    // 在麒麟上永远找不到。
    return dva_test::engine_plugin();
}

} // namespace

int main()
{
    // ---------------------------------------------------------------- 1) 目录
    const std::string catalog_text = read_file("ops/catalog.json");
    if (catalog_text.empty()) {
        std::printf("p9.production_assembly: FAIL — 读不到 ops/catalog.json（CWD 不是 dva/？）\n");
        return 1;
    }

    dva::app::OpCatalogAdapter catalog;
    std::string err;
    check(catalog.load(catalog_text, &err), "目录加载", err);
    check(catalog.loaded(), "loaded() 为真");
    check(catalog.size() == 28, "目录 28 个算子", "实际 " + std::to_string(catalog.size()));

    const auto bode = catalog.find("spectrum.bode");
    check(bode.has_value(), "find(spectrum.bode) 命中");
    if (bode.has_value()) {
        check(bode->caps.source == "catalog", "caps 来源如实标 catalog", bode->caps.source);
        check(bode->caps.cancel == false, "spectrum.bode 不可取消（caps.cancel=false）");
        check(bode->outputs.size() == 4, "四路输出（含 diagnostics）",
              std::to_string(bode->outputs.size()));
        check(bode->algorithm_version == "m2c-0.1.0", "algorithm_version 来自目录",
              bode->algorithm_version);
        check(bode->spec.params.size() == 3, "三个参数（data/fs/n）",
              std::to_string(bode->spec.params.size()));
        const dva::app::OpMeta *m = catalog.meta("spectrum.bode");
        check(m != nullptr && m->array_params.size() == 1 && m->array_params[0] == "data",
              "自解析认出唯一的数组参数 data",
              m == nullptr ? "meta 为空" : std::to_string(m->array_params.size()) + " 个数组参数");
    }
    check(!catalog.find("no.such.op").has_value(), "未注册的 op 返回 nullopt");

    // `has_backend` 不能等于"find 成功"：注入引擎谓词之前必须为 false。
    check(!catalog.has_backend("spectrum.bode"),
          "未注入引擎谓词时 has_backend=false（不是 find 成功就算有后端）");

    // ---------------------------------------------------------------- 2) 引擎
    const std::string lib = find_engine_library();
    if (lib.empty()) {
        std::printf("p9.production_assembly: SKIP — 找不到 dva_engine_m2c 插件"
                    "（先构建 engine.m2c）\n");
        return 2;
    }

    const dva::bridge::manifest_result parsed =
            dva::bridge::load_manifest("plugins/engine.m2c/engine.m2c.manifest.json");
    if (!parsed.ok) {
        std::printf("p9.production_assembly: SKIP — manifest 解析失败：%s\n",
                    parsed.message.c_str());
        return 2;
    }
    dva::bridge::manifest decl = parsed.value;
    decl.library_path = lib;

    dva::bridge::plugin_host host;
    const dva::bridge::load_result loaded = host.load(decl);
    if (!loaded.ok) {
        std::printf("p9.production_assembly: SKIP — 插件加载失败：%s\n", loaded.error.c_str());
        return 2;
    }

    dva::app::EngineFacadeAdapter facade(host, catalog);
    std::string reason;
    check(facade.available("org.dva.engine.m2c", &reason), "引擎 available", reason);
    check(!facade.available("org.dva.nope", &reason) && !reason.empty(),
          "未知引擎 available=false 且给出原因", reason);

    catalog.set_engine_available(
            [&facade](const std::string &id) { return facade.available(id, nullptr); });
    check(catalog.has_backend("spectrum.bode"), "注入后 has_backend=true");

    // ---------------------------------------------------------------- 3) 租约
    std::unique_ptr<dva::application::IEngineLease> lease =
            facade.acquire("org.dva.engine.m2c", &reason);
    check(lease != nullptr, "acquire 成功", reason);
    if (!lease) {
        std::printf("p9.production_assembly: FAIL\n");
        return 1;
    }
    check(lease->held(), "租约 held()");

    // ---------------------------------------------------------------- 4) 真调用
    // 1024 点、fs=1024、f=64 Hz 的整数周期正弦 → 幅值峰必须落在 64 Hz。
    constexpr std::size_t kN = 1024;
    constexpr double kFs = 1024.0;
    constexpr double kF = 64.0;
    std::vector<double> data(kN);
    for (std::size_t i = 0; i < kN; ++i) {
        data[i] = std::sin(2.0 * 3.14159265358979323846 * kF * static_cast<double>(i) / kFs);
    }

    dva::application::ParameterSet params;
    params.emplace("fs", dva::domain::ParamValue::make_f64(kFs));
    params.emplace("n", dva::domain::ParamValue::make_f64(static_cast<double>(kN)));

    std::vector<std::vector<double>> inputs;
    inputs.push_back(data);

    // 容量给足：频域输出最多 kN/2+2 路，这里给 kN 保证不会 BUFFER_TOO_SMALL。
    std::vector<std::uint64_t> caps(4, kN);

    const dva::application::EngineReply reply =
            lease->invoke("spectrum.bode", params, inputs, caps);
    check(reply.status == dva::application::kEngineStatusOk, "invoke 状态 OK",
          "status=" + std::to_string(reply.status) + " " + reply.error);
    check(reply.outputs.size() == 4, "四路输出回填", std::to_string(reply.outputs.size()));

    if (reply.status == dva::application::kEngineStatusOk && reply.outputs.size() >= 3) {
        check(reply.written.size() == 4 && reply.written[0] > 0,
              "written[] 是实际写入量（不是容量）",
              reply.written.empty() ? "空" : std::to_string(reply.written[0]));

        const std::vector<double> &freq = reply.outputs[0];
        const std::vector<double> &mag = reply.outputs[1];
        check(freq.size() == reply.written[0], "written[0] == freq.size()",
              std::to_string(reply.written[0]) + " vs " + std::to_string(freq.size()));

        // 幅值峰位置 = 64 Hz（允许 ±1 根谱线：窗函数/取整的边界）
        std::size_t peak = 0;
        for (std::size_t i = 0; i < mag.size(); ++i) {
            if (mag[i] > mag[peak]) {
                peak = i;
            }
        }
        const double peak_hz = peak < freq.size() ? freq[peak] : -1.0;
        const bool peak_ok = std::fabs(peak_hz - kF) <= (kFs / static_cast<double>(kN));
        check(peak_ok, "幅值峰落在 64 Hz（已知答案）",
              "peak=" + std::to_string(peak_hz) + " Hz @ idx " + std::to_string(peak));
    }

    // ---------------------------------------------------------------- 5) 失败路径
    std::unique_ptr<dva::application::IEngineLease> bad = facade.acquire("org.dva.nope", &reason);
    check(bad == nullptr && !reason.empty(), "未知引擎 acquire 返回 nullptr 且填 reason", reason);

    if (g_failures == 0) {
        std::printf("p9.production_assembly: PASS\n");
        return 0;
    }
    std::printf("p9.production_assembly: FAIL: %d 项\n", g_failures);
    return 1;
}
