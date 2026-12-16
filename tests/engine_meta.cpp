// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// P4-S2 验收：engine.m2c 的入口与三个元 op。
// 直接链接插件的目标文件（不 dlopen）：这样测的是**同一份实现**，而不用为了测试复制源码。

// 覆盖规格：REQ-ANA-001 REQ-ANA-002 REQ-ANA-003 REQ-ANA-004 REQ-ANA-005 REQ-ANA-006 REQ-ANA-007 REQ-ANA-008
// （结构面：输出个数/形状/错误语义/容量语义、参数与期望输出校验）

#include "dva/abi/dva_abi.h"
#include "dva/json/Json.h"

// `<cstdint>` 必须显式包含：本文件大量用 `std::uint32_t` / `std::uint64_t`，
// 而它们能编过只是因为别的头**顺带**带进来了。Debian buster 的 libstdc++ 9.3
// 与麒麟的那份传递包含不一样，CI 上 clang-tidy 直接报
//   error: no type named 'uint32_t' in namespace 'std'
// 而本机 GCC 编得过——这类"靠巧合成立"的依赖必须显式化。
#include <cstdint>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// 由 CMake 传入：分析算子是否编进来了（取决于 DVA_M2C_ROOT）。
// 没有 m2c 时 invoke 对分析算子一律返回 UNSUPPORTED——那时本测试应当 SKIP，
// 而不是把"配置缺依赖"报成"代码有缺陷"。
#ifndef DVA_ENGINE_WITH_M2C
#  define DVA_ENGINE_WITH_M2C 0
#endif

#define DVA_SKIP_EXIT 77

namespace {

int failures = 0;

/// engine.catalog 返回的 JSON 全文约 40 KB，256 KiB 给足余量。
/// 用 `std::size_t{256} * 1024` 而不是 `256 * 1024`：后者在 `int` 里做乘法、
/// 再隐式加宽到 size_t，clang-tidy 的
/// bugprone-implicit-widening-of-multiplication-result 会拦（溢出发生在窄类型里，
/// 结果却是宽类型——这正是它要防的一类 bug）。
constexpr std::size_t kCatalogBufferBytes = std::size_t{ 256 } * 1024;

void check(bool ok, const char *what)
{
    if (!ok) {
        std::printf("[FAIL] %s\n", what);
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

/// 输出/输入描述符。**类型必须填对**：插件侧的 read_vec / read_f64 会按 ABI-SPEC §5.2
/// 校验 type，而这个 helper 在 P4 审查之前恒填 UTF8——等于所有 f64 输入都是"类型不符"。
dva_value make_out(void *data, std::uint64_t capacity)
{
    dva_value value{};
    value.struct_size = sizeof(dva_value);
    value.type = DVA_VALUE_F64;
    value.data = data;
    value.byte_capacity = capacity;
    return value;
}

/// UTF8 输出（catalog / plan.shape / configure.active_backend / diagnostics）。
dva_value make_text_out(void *data, std::uint64_t capacity)
{
    dva_value value = make_out(data, capacity);
    value.type = DVA_VALUE_UTF8;
    return value;
}

// 两个参数都是 `const char *`，类型上确实可以互换；但这里 name/text 是 ABI 描述符的
// 两个**语义固定**的槽位，写反了测试自己就会红（拿名字当内容去解析 JSON 必然失败），
// 不存在"悄悄传错还能过"的可能。项目既有同类豁免见 Manifest.cpp / PluginHost.cpp。
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
dva_value make_text_in(const char *name, const char *text)
{
    dva_value value{};
    value.struct_size = sizeof(dva_value);
    value.type = DVA_VALUE_UTF8;
    value.name = name;
    value.data = const_cast<char *>(text);
    value.element_count = std::strlen(text);
    value.byte_size = std::strlen(text);
    return value;
}

/// 调一次 invoke，返回状态码；诊断放进 error。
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

} // namespace

int main()
{
    dva_module_api api{};
    api.struct_size = sizeof(dva_module_api);

    // ---- 入口与版本协商
    check(dva_module_entry(DVA_ABI_MAJOR, DVA_ABI_MINOR, &api) == DVA_STATUS_OK, "入口返回 OK");
    check(api.module_id != nullptr && std::strcmp(api.module_id, "org.dva.engine.m2c") == 0,
          "module_id 正确");
    check(api.invoke != nullptr, "invoke 已填");
    check(api.create_instance == nullptr && api.destroy_instance == nullptr,
          "引擎无实例状态（create/destroy 同时为 NULL）");

    dva_module_api mismatched{};
    mismatched.struct_size = sizeof(dva_module_api);
    check(dva_module_entry(DVA_ABI_MAJOR + 1u, DVA_ABI_MINOR, &mismatched)
                  == DVA_STATUS_ABI_MISMATCH,
          "主版本不等 -> ABI_MISMATCH");

    dva_module_api too_small{};
    too_small.struct_size = 8;
    check(dva_module_entry(DVA_ABI_MAJOR, DVA_ABI_MINOR, &too_small) == DVA_STATUS_INVALID_ARGUMENT,
          "struct_size 太小 -> INVALID_ARGUMENT");

    std::string error;

    // ---- engine.catalog：容量不足时只回填所需长度，一个字节不写
    {
        dva_value out = make_out(nullptr, 0);
        const std::uint32_t status = invoke(api, "engine.catalog", nullptr, 0, &out, 1, error);
        check(status == DVA_STATUS_BUFFER_TOO_SMALL, "catalog 容量 0 -> BUFFER_TOO_SMALL");
        check(out.byte_size > 1000, "catalog 回填了所需字节数（>1000）");
    }
    // ---- engine.catalog：拿到全文，且与目录内容一致（抽查关键字段）
    {
        std::vector<char> buffer(kCatalogBufferBytes);
        dva_value out = make_text_out(buffer.data(), buffer.size());
        const std::uint32_t status = invoke(api, "engine.catalog", nullptr, 0, &out, 1, error);
        check(status == DVA_STATUS_OK, "catalog 正常返回");
        const std::string text(buffer.data(), static_cast<std::size_t>(out.byte_size));
        check(text.find("\"schema_version\": 1") != std::string::npos, "catalog 含 schema_version");
        check(text.find("decomp.emd.all") != std::string::npos, "catalog 含 decomp.emd.all");
        check(text.find("engine.configure") != std::string::npos, "catalog 含 engine.configure");
        check(out.byte_size == text.size(), "catalog byte_size 与文本长度一致");
    }

    // ---- engine.plan：任意已登记 op 都有形状；未知 op 返回 UNSUPPORTED
    {
        const dva_value in = make_text_in("op_id", "plot.orbit");
        char shape[4096] = {};
        double shape_rows = 0.0;
        double shape_cols = 0.0;
        // 三个输出都要给容量：plan 的 shape_rows/shape_cols 也是输出，容量 0 会得 BUFFER_TOO_SMALL。
        dva_value outs[3] = { make_text_out(shape, sizeof(shape)),
                              make_out(&shape_rows, sizeof(shape_rows)),
                              make_out(&shape_cols, sizeof(shape_cols)) };
        const std::uint32_t status = invoke(api, "engine.plan", &in, 1, outs, 3, error);
        check(status == DVA_STATUS_OK, "plan(plot.orbit) 返回 OK");
        const std::string text(shape, static_cast<std::size_t>(outs[0].byte_size));
        check(text.find("\"shape_class\"") != std::string::npos, "plan 含 shape_class");
        check(text.find("\"diagnostics\"") != std::string::npos, "plan 含 diagnostics 输出");
    }
    {
        const dva_value in = make_text_in("op_id", "decomp.nosuch.all");
        char shape[4096] = {};
        dva_value outs[3] = { make_text_out(shape, sizeof(shape)), make_out(nullptr, 0),
                              make_out(nullptr, 0) };
        const std::uint32_t status = invoke(api, "engine.plan", &in, 1, outs, 3, error);
        check(status == DVA_STATUS_UNSUPPORTED, "plan 未知 op -> UNSUPPORTED");
        check(!error.empty(), "plan 失败时诊断非空");
    }
    // ---- engine.plan：四个失败态必须互不混淆（P4 审查 R07）
    //   缺 op_id      → INVALID_ARGUMENT（调用方漏参数）
    //   op 不存在     → UNSUPPORTED（正常输入错误）
    //   params 非法   → INVALID_ARGUMENT（参数错误，不能拿零算出一个假形状）
    //   目录不可解析  → INTERNAL_ERROR（插件缺陷，只能靠 plan_catalog_ready 区分）
    {
        const dva_value in = make_text_in("op_id", "plot.orbit");
        char shape[4096] = {};
        double rows = 0.0;
        double cols = 0.0;
        dva_value outs[3] = { make_text_out(shape, sizeof(shape)), make_out(&rows, sizeof(rows)),
                              make_out(&cols, sizeof(cols)) };
        const std::uint32_t status = invoke(api, "engine.plan", &in, 1, outs, 3, error);
        check(status == DVA_STATUS_OK, "plan 缺 params -> OK（可选参数）");
    }
    {
        const dva_value in[2] = { make_text_in("op_id", "plot.orbit"),
                                  make_text_in("params", "{not json") };
        char shape[4096] = {};
        double rows = 0.0;
        double cols = 0.0;
        dva_value outs[3] = { make_text_out(shape, sizeof(shape)), make_out(&rows, sizeof(rows)),
                              make_out(&cols, sizeof(cols)) };
        const std::uint32_t status = invoke(api, "engine.plan", in, 2, outs, 3, error);
        check(status == DVA_STATUS_INVALID_ARGUMENT, "plan params 非法 -> INVALID_ARGUMENT");
        check(error.find("params") != std::string::npos, "plan params 非法时点名 params");
        check(outs[0].byte_size == 0u, "plan params 非法时不得写出半个形状");
    }
    {
        const dva_value in[2] = { make_text_in("op_id", "plot.orbit"),
                                  make_text_in("params", "{\"n\": 1024}") };
        char shape[4096] = {};
        double rows = 0.0;
        double cols = 0.0;
        dva_value outs[3] = { make_text_out(shape, sizeof(shape)), make_out(&rows, sizeof(rows)),
                              make_out(&cols, sizeof(cols)) };
        const std::uint32_t status = invoke(api, "engine.plan", in, 2, outs, 3, error);
        check(status == DVA_STATUS_OK, "plan params 合法 -> OK");
    }
    {
        dva_value outs[3] = { make_out(nullptr, 0), make_out(nullptr, 0), make_out(nullptr, 0) };
        const std::uint32_t status = invoke(api, "engine.plan", nullptr, 0, outs, 3, error);
        check(status == DVA_STATUS_INVALID_ARGUMENT && error.find("op_id") != std::string::npos,
              "plan 缺 op_id -> 报出合法参数名");
    }
    // ---- plan 覆盖全部 28 个 op：每个 op 都要返回形状，且输出个数与目录一致
    {
        std::vector<char> buffer(kCatalogBufferBytes);
        dva_value out = make_text_out(buffer.data(), buffer.size());
        const std::uint32_t catalog_status =
                invoke(api, "engine.catalog", nullptr, 0, &out, 1, error);
        check(catalog_status == DVA_STATUS_OK, "plan 覆盖：先取到目录");
        const std::string catalog_text(buffer.data(), static_cast<std::size_t>(out.byte_size));
        dva::json::Document catalog_doc;
        dva::json::ParseError parse_error;
        check(catalog_doc.parse(catalog_text, &parse_error), "plan 覆盖：目录是合法 JSON");
        const dva::json::Value ops = catalog_doc.root().member("ops");

        int planned = 0;
        int mismatched = 0;
        int not_ok = 0;
        const dva_value params =
                make_text_in("params", "{\"n\":1024,\"threshold\":256,\"k\":3,\"l\":256}");
        for (std::size_t i = 0; i < ops.size(); ++i) {
            const dva::json::Value op = ops.at(i);
            const std::string op_id(op.member("op_id").string());
            const dva_value in[2] = { make_text_in("op_id", op_id.c_str()), params };
            char shape[16384] = {};
            double rows = 0.0;
            double cols = 0.0;
            dva_value outs[3] = { make_text_out(shape, sizeof(shape)),
                                  make_out(&rows, sizeof(rows)), make_out(&cols, sizeof(cols)) };
            const std::uint32_t st = invoke(api, "engine.plan", in, 2, outs, 3, error);
            if (st != DVA_STATUS_OK) {
                ++not_ok;
                std::printf("     plan(%s) 状态 = %u，error = %s\n", op_id.c_str(), st,
                            error.c_str());
                continue;
            }
            dva::json::Document plan_doc;
            if (!plan_doc.parse(
                        std::string_view(shape, static_cast<std::size_t>(outs[0].byte_size)),
                        &parse_error)) {
                ++mismatched;
                std::printf("     plan(%s) 不是合法 JSON\n", op_id.c_str());
                continue;
            }
            const dva::json::Value planned_outputs = plan_doc.root().member("outputs");
            if (planned_outputs.size() != op.member("outputs").size()) {
                ++mismatched;
                std::printf("     plan(%s) 输出个数 %zu != 目录 %zu\n", op_id.c_str(),
                            planned_outputs.size(), op.member("outputs").size());
                continue;
            }
            ++planned;
        }
        check(not_ok == 0, "plan 对目录里 28 个 op 全部返回 OK（没有 UNSUPPORTED）");
        check(mismatched == 0, "plan 的输出个数与目录逐 op 一致");
        check(planned == static_cast<int>(ops.size()), "plan 覆盖数 == 目录 op 数（28）");

        // A/B 类：plan 的 elements 必须等于 run 实际写出的 element_count（抽查 bode）
        {
            const int n = 1024;
            std::vector<double> data(n, 1.0);
            double fs = 1024.0;
            dva_value in[2] = { make_out(data.data(), data.size() * sizeof(double)),
                                make_out(&fs, sizeof(fs)) };
            in[0].name = "data";
            in[0].byte_size = data.size() * sizeof(double);
            in[0].element_count = data.size();
            in[1].name = "fs";
            in[1].byte_size = sizeof(fs);
            in[1].element_count = 1;
            std::vector<double> freq(600), mag(600), phase(600);
            char diag[8192] = {};
            dva_value outs[4] = { make_out(freq.data(), freq.size() * sizeof(double)),
                                  make_out(mag.data(), mag.size() * sizeof(double)),
                                  make_out(phase.data(), phase.size() * sizeof(double)),
                                  make_text_out(diag, sizeof(diag)) };
            check(invoke(api, "spectrum.bode", in, 2, outs, 4, error) == DVA_STATUS_OK,
                  "plan==run：bode 跑通");
            const dva_value plan_in[2] = { make_text_in("op_id", "spectrum.bode"),
                                           make_text_in("params", "{\"n\":1024}") };
            char shape[4096] = {};
            double rows = 0.0;
            double cols = 0.0;
            dva_value plan_outs[3] = { make_text_out(shape, sizeof(shape)),
                                       make_out(&rows, sizeof(rows)),
                                       make_out(&cols, sizeof(cols)) };
            check(invoke(api, "engine.plan", plan_in, 2, plan_outs, 3, error) == DVA_STATUS_OK,
                  "plan==run：plan(spectrum.bode) 返回 OK");
            dva::json::Document plan_doc;
            plan_doc.parse(
                    std::string_view(shape, static_cast<std::size_t>(plan_outs[0].byte_size)),
                    &parse_error);
            const dva::json::Value freq_desc = plan_doc.root().member("outputs").at(0);
            check(freq_desc.member("elements").integer() == 513,
                  "plan==run：plan 说 freq 有 n/2+1=513 个元素");
            check(static_cast<long long>(outs[0].element_count)
                          == freq_desc.member("elements").integer(),
                  "plan==run：run 实际写出的 freq 元素数 == plan");
        }
    }

    // ---- engine.configure：会话级切换（ADR-0009 决策 2）
    //
    // 输出顺序按目录契约：outputs[0]=applied(f64)，outputs[1]=active_backend(utf8)。
    // fftw 那一支按**构建形态**分支断言：单后端构建必须 UNSUPPORTED 且说明原因，
    // 双后端构建必须真的切过去。两种都必须有明确结论——不许"要么成功要么失败"。
    {
        const dva_value in = make_text_in("fft_backend", "pocketfft");
        double applied = 0.0;
        char backend[32] = {};
        dva_value outs[2] = { make_out(&applied, sizeof(applied)),
                              make_text_out(backend, sizeof(backend)) };
        const std::uint32_t status = invoke(api, "engine.configure", &in, 1, outs, 2, error);
        check(status == DVA_STATUS_OK && applied == 1.0, "configure(pocketfft) 生效");
        check(std::string(backend, static_cast<std::size_t>(outs[1].byte_size)) == "pocketfft",
              "configure 回填 active_backend");
        // 幂等：配成同一个值再配一次仍 OK（宿主重复配置是常见形态）
        const std::uint32_t again = invoke(api, "engine.configure", &in, 1, outs, 2, error);
        check(again == DVA_STATUS_OK && applied == 1.0, "configure 幂等（同值重复配置仍 OK）");
    }
    {
        const dva_value in = make_text_in("fft_backend", "fftw");
        double applied = 0.0;
        char backend[32] = {};
        dva_value outs[2] = { make_out(&applied, sizeof(applied)),
                              make_text_out(backend, sizeof(backend)) };
        const std::uint32_t status = invoke(api, "engine.configure", &in, 1, outs, 2, error);
        const std::string active(backend, static_cast<std::size_t>(outs[1].byte_size));
        if (status == DVA_STATUS_OK) {
            check(active == "fftw", "configure(fftw) 双后端构建下真的切过去了");
            check(applied == 1.0, "configure(fftw) 回填 applied=1");
            // 切回 pocketfft，避免污染后续用例（后端是进程级的）
            const dva_value back = make_text_in("fft_backend", "pocketfft");
            check(invoke(api, "engine.configure", &back, 1, outs, 2, error) == DVA_STATUS_OK,
                  "configure 能切回 pocketfft");
        } else {
            check(status == DVA_STATUS_UNSUPPORTED && error.find("FFTW") != std::string::npos,
                  "configure(fftw) 单后端构建下 -> UNSUPPORTED 且说明未编入");
        }
    }
    {
        const dva_value in = make_text_in("fft_backend", "bogus");
        double applied = 0.0;
        char backend[32] = {};
        dva_value outs[2] = { make_out(&applied, sizeof(applied)),
                              make_text_out(backend, sizeof(backend)) };
        check(invoke(api, "engine.configure", &in, 1, outs, 2, error) == DVA_STATUS_INVALID_VALUE,
              "configure(未知后端) -> INVALID_VALUE");
    }

    // ---- ADR-0009 决策 5：切换必须留痕，且切换只动数值不动形状
#if DVA_ENGINE_WITH_M2C
    {
        // 同一批输入，前后各跑一次 spectrum.bode，中间切后端。断言三件事：
        //   1. diagnostics.fft_backend 跟着变——这就是"留痕"，半年后能解释
        //      "同一文件两次分析为什么数不同"；
        //   2. 输出形状完全不变（元素数相同）——后端只该动数值，不该动结构；
        //   3. 数值差异在 1e-12 相对量级以内——超了说明不是同一个算法的两种实现。
        const int n = 1024;
        std::vector<double> data(n);
        for (int i = 0; i < n; ++i) {
            data[i] = std::sin(2.0 * 3.14159265358979 * 50.0 * i / 1024.0);
        }
        double fs = 1024.0;
        dva_value in[2] = { make_out(data.data(), data.size() * sizeof(double)),
                            make_out(&fs, sizeof(fs)) };
        in[0].name = "data";
        in[0].byte_size = data.size() * sizeof(double);
        in[0].element_count = data.size();
        in[1].name = "fs";
        in[1].byte_size = sizeof(fs);
        in[1].element_count = 1;

        auto run_bode = [&](std::vector<double> *mag, std::string *backend) {
            std::vector<double> freq(600), phase(600);
            mag->assign(600, 0.0);
            char diag[8192] = {};
            dva_value outs[4] = { make_out(freq.data(), freq.size() * sizeof(double)),
                                  make_out(mag->data(), mag->size() * sizeof(double)),
                                  make_out(phase.data(), phase.size() * sizeof(double)),
                                  make_text_out(diag, sizeof(diag)) };
            if (invoke(api, "spectrum.bode", in, 2, outs, 4, error) != DVA_STATUS_OK) {
                return false;
            }
            mag->resize(static_cast<std::size_t>(outs[1].element_count));
            dva::json::Document doc;
            dva::json::ParseError pe;
            if (!doc.parse(std::string(diag, static_cast<std::size_t>(outs[3].byte_size)), &pe)) {
                return false;
            }
            *backend = std::string(doc.root().member("fft_backend").string());
            return true;
        };

        auto configure = [&](const char *name) {
            const dva_value c = make_text_in("fft_backend", name);
            double applied = 0.0;
            char active[32] = {};
            dva_value outs[2] = { make_out(&applied, sizeof(applied)),
                                  make_text_out(active, sizeof(active)) };
            return invoke(api, "engine.configure", &c, 1, outs, 2, error) == DVA_STATUS_OK;
        };

        std::vector<double> mag_a, mag_b;
        std::string backend_a, backend_b;
        const bool ok_a = configure("pocketfft") && run_bode(&mag_a, &backend_a);
        check(ok_a, "留痕：pocketfft 下 bode 跑通");
        check(backend_a == "pocketfft", "留痕：diagnostics 说 pocketfft 就是 pocketfft");

        if (configure("fftw")) {
            const bool ok_b = run_bode(&mag_b, &backend_b);
            check(ok_b, "留痕：fftw 下 bode 跑通");
            check(backend_b == "fftw", "留痕：切到 fftw 后 diagnostics 如实改口");
            check(mag_a.size() == mag_b.size(), "切换后端不改输出形状");
            // bode 的第 1 个输出是 **dB**，不能逐点比：近零幅值处 mag=1e-16 与 2e-16
            // 差 1 个 bit，换算成 dB 就是 6 dB——那是噪声放大，不是后端差异。
            // 所以只在"幅值高于峰值 80 dB 以内"的 bin 上比（与金样判据的幅值掩码同一思路），
            // 并且用峰值归一化的绝对差，不用逐点相对差。
            double peak = -1e300;
            for (double v : mag_a) {
                peak = std::max(peak, v);
            }
            double max_abs = 0.0;
            int compared = 0;
            for (std::size_t i = 0; i < mag_a.size() && i < mag_b.size(); ++i) {
                if (mag_a[i] < peak - 80.0) {
                    continue;
                }
                max_abs = std::max(max_abs, std::fabs(mag_a[i] - mag_b[i]));
                ++compared;
            }
            const double rel_to_peak =
                    (compared > 0 && std::fabs(peak) > 0.0) ? max_abs / std::fabs(peak) : 0.0;
            check(compared > 0, "留痕：dB 谱里有可比的有效 bin（不是全被掩掉）");
            if (rel_to_peak >= 1e-9) {
                std::printf("     peak=%.6f max_abs=%.3e rel=%.3e bins=%d\n", peak, max_abs,
                            rel_to_peak, compared);
            }
            check(rel_to_peak < 1e-9, "两后端的 dB 差异 <1e-9 相对峰值（同一算法的两种实现）");
            configure("pocketfft"); // 复原，别污染后续用例
        } else {
            check(error.find("FFTW") != std::string::npos,
                  "留痕：单后端构建下切 fftw 必须说明未编入");
        }
    }
#endif // DVA_ENGINE_WITH_M2C

    // ---- plot.orbit：原样返回（S2 接 m2c 后的第一个分析算子）
#if DVA_ENGINE_WITH_M2C
    {
        double x[3] = { 1.0, 2.0, 3.0 };
        double y[3] = { 4.0, 5.0, 6.0 };
        dva_value in[2] = { make_out(x, sizeof(x)), make_out(y, sizeof(y)) };
        in[0].name = "x";
        in[1].name = "y";
        in[0].byte_size = sizeof(x);
        in[0].element_count = 3;
        in[1].byte_size = sizeof(y);
        in[1].element_count = 3;

        double xo[8] = {};
        double yo[8] = {};
        char diag[8192] = {};
        dva_value outs[3] = { make_out(xo, sizeof(xo)), make_out(yo, sizeof(yo)),
                              make_text_out(diag, sizeof(diag)) };
        const std::uint32_t status = invoke(api, "plot.orbit", in, 2, outs, 3, error);
        check(status == DVA_STATUS_OK, "plot.orbit 返回 OK");
        check(outs[0].element_count == 3 && outs[1].element_count == 3, "orbit 输出长度与输入一致");
        check(xo[0] == 1.0 && yo[2] == 6.0, "orbit 原样返回（T0 语义）");
        check(outs[2].byte_size > 0 && diag[0] == '{', "orbit 产出 diagnostics JSON");
    }

    // ---- gear.fixed：默认按度（§15 第 3 项）
    {
        const char *names[7] = { "r1", "z1", "z2", "n", "d", "dd", "angle" };
        const double values[7] = { 50.0, 20.0, 60.0, 1500.0, 12.0, 80.0, 20.0 };
        dva_value in[8] = {};
        for (int i = 0; i < 7; ++i) {
            in[i] = make_out(const_cast<double *>(&values[i]), sizeof(double));
            in[i].name = names[i];
            in[i].byte_size = sizeof(double);
            in[i].element_count = 1;
        }
        const char *unit = "deg";
        in[7] = make_text_in("angle_unit", unit);

        double scalars[7] = {};
        char diag[8192] = {};
        dva_value outs[7] = {};
        for (int i = 0; i < 6; ++i) {
            outs[i] = make_out(&scalars[i], sizeof(double));
        }
        outs[6] = make_text_out(diag, sizeof(diag));
        const std::uint32_t status = invoke(api, "gear.fixed", in, 8, outs, 7, error);
        check(status == DVA_STATUS_OK, "gear.fixed 返回 OK");
        check(scalars[2] > 0.0, "gear.fixed 啮合频率为正");
        check(diag[0] == '{', "gear.fixed 产出 diagnostics");
    }

    // ---- spectrum.bode：1024 点单音，输出长度必须是 n/2+1
    {
        const int n = 1024;
        std::vector<double> data(n);
        for (int i = 0; i < n; ++i) {
            data[i] = std::sin(2.0 * 3.14159265358979323846 * 100.0 * i / 1024.0);
        }
        double fs = 1024.0;
        dva_value in[2] = { make_out(data.data(), data.size() * sizeof(double)),
                            make_out(&fs, sizeof(fs)) };
        in[0].name = "data";
        in[0].byte_size = data.size() * sizeof(double);
        in[0].element_count = data.size();
        in[1].name = "fs";
        in[1].byte_size = sizeof(fs);
        in[1].element_count = 1;

        std::vector<double> freq(600), mag(600), phase(600);
        char diag[8192] = {};
        dva_value outs[4] = { make_out(freq.data(), freq.size() * sizeof(double)),
                              make_out(mag.data(), mag.size() * sizeof(double)),
                              make_out(phase.data(), phase.size() * sizeof(double)),
                              make_text_out(diag, sizeof(diag)) };
        const std::uint32_t status = invoke(api, "spectrum.bode", in, 2, outs, 4, error);
        check(status == DVA_STATUS_OK, "spectrum.bode 返回 OK");
        check(outs[0].element_count == 513, "bode 输出长度 = n/2+1 = 513");
        // 100 Hz 落在第 100 个频点上：幅值应是全局最大
        std::size_t peak = 0;
        for (std::size_t i = 1; i < 513; ++i) {
            if (mag[i] > mag[peak]) {
                peak = i;
            }
        }
        check(peak == 100, "bode 峰值落在 100 Hz（单音频率正确）");
    }

    // ---- spectrum.order.fixed：定转速阶次谱（缺 rpm 必须拒绝）
    {
        const int n = 1024;
        std::vector<double> data(n);
        for (int i = 0; i < n; ++i) {
            data[i] = std::sin(2.0 * 3.14159265358979323846 * 100.0 * i / 1024.0);
        }
        double fs = 1024.0;
        double rpm = 600.0; // 10 Hz 转频 -> 100 Hz 是 10 阶
        dva_value in[3] = { make_out(data.data(), data.size() * sizeof(double)),
                            make_out(&fs, sizeof(fs)), make_out(&rpm, sizeof(rpm)) };
        in[0].name = "data";
        in[0].byte_size = data.size() * sizeof(double);
        in[0].element_count = data.size();
        in[1].name = "fs";
        in[1].byte_size = sizeof(fs);
        in[1].element_count = 1;
        in[2].name = "rpm";
        in[2].byte_size = sizeof(rpm);
        in[2].element_count = 1;

        // jcp 的输出长度按实现取 n/2 或 n，给足 2048 再断言"等长且非空"。
        std::vector<double> orders(2048), amp(2048);
        char diag[8192] = {};
        dva_value outs[3] = { make_out(orders.data(), orders.size() * sizeof(double)),
                              make_out(amp.data(), amp.size() * sizeof(double)),
                              make_text_out(diag, sizeof(diag)) };
        const std::uint32_t st_order = invoke(api, "spectrum.order.fixed", in, 3, outs, 3, error);
        if (st_order != DVA_STATUS_OK) {
            std::printf("     order.fixed error = %s\n", error.c_str());
        }
        check(st_order == DVA_STATUS_OK, "spectrum.order.fixed 返回 OK");
        check(outs[0].element_count == outs[1].element_count && outs[0].element_count > 0,
              "order.fixed 的 orders 与 amp 等长");

        dva_value missing[2] = { in[0], in[1] };
        check(invoke(api, "spectrum.order.fixed", missing, 2, outs, 3, error)
                              == DVA_STATUS_INVALID_ARGUMENT
                      && error.find("rpm") != std::string::npos,
              "order.fixed 缺 rpm -> 拒绝且点名 rpm");
    }

    // ---- spectrum.order.variable：转速非单调必须在入口被拒（指出第一个违反点）
    {
        const int n = 1024;
        std::vector<double> data(n);
        for (int i = 0; i < n; ++i) {
            data[i] = std::sin(2.0 * 3.14159265358979323846 * 100.0 * i / 1024.0);
        }
        std::vector<double> speed = { 600.0, 700.0, 650.0 }; // 第三点下降
        double fs = 1024.0;
        double fs_speed = 10.0;
        dva_value in[4] = { make_out(data.data(), data.size() * sizeof(double)),
                            make_out(&fs, sizeof(fs)),
                            make_out(speed.data(), speed.size() * sizeof(double)),
                            make_out(&fs_speed, sizeof(fs_speed)) };
        in[0].name = "data";
        in[0].byte_size = data.size() * sizeof(double);
        in[0].element_count = data.size();
        in[1].name = "fs";
        in[1].byte_size = sizeof(fs);
        in[1].element_count = 1;
        in[2].name = "speed";
        in[2].byte_size = speed.size() * sizeof(double);
        in[2].element_count = speed.size();
        in[3].name = "fs_speed";
        in[3].byte_size = sizeof(fs_speed);
        in[3].element_count = 1;

        std::vector<double> freq(4096), amp(4096);
        char diag[8192] = {};
        dva_value outs[3] = { make_out(freq.data(), freq.size() * sizeof(double)),
                              make_out(amp.data(), amp.size() * sizeof(double)),
                              make_text_out(diag, sizeof(diag)) };
        const std::uint32_t status = invoke(api, "spectrum.order.variable", in, 4, outs, 3, error);
        check(status == DVA_STATUS_INVALID_VALUE && error.find("第 2 点") != std::string::npos,
              "order.variable 转速非单调 -> 拒绝并指出第一个违反点");
    }

    // ---- timefreq.waterfall：第一个矩阵输出，走 _rows/_cols 契约
    {
        const int n = 8192;
        std::vector<double> data(n);
        for (int i = 0; i < n; ++i) {
            data[i] = std::sin(2.0 * 3.14159265358979323846 * 100.0 * i / 1000.0);
        }
        double fs = 1000.0;
        double select_fs = 100.0;
        dva_value in[3] = { make_out(data.data(), data.size() * sizeof(double)),
                            make_out(&fs, sizeof(fs)), make_out(&select_fs, sizeof(select_fs)) };
        in[0].name = "data";
        in[0].byte_size = data.size() * sizeof(double);
        in[0].element_count = data.size();
        in[1].name = "fs";
        in[1].byte_size = sizeof(fs);
        in[1].element_count = 1;
        in[2].name = "select_fs";
        in[2].byte_size = sizeof(select_fs);
        in[2].element_count = 1;

        std::vector<double> tv(64), fv(4090), flat(4090 * 64), at_fs(64);
        double rows = 0.0;
        double cols = 0.0;
        char diag[8192] = {};
        dva_value outs[7] = { make_out(tv.data(), tv.size() * sizeof(double)),
                              make_out(fv.data(), fv.size() * sizeof(double)),
                              make_out(flat.data(), flat.size() * sizeof(double)),
                              make_out(&rows, sizeof(rows)),
                              make_out(&cols, sizeof(cols)),
                              make_out(at_fs.data(), at_fs.size() * sizeof(double)),
                              make_text_out(diag, sizeof(diag)) };
        const std::uint32_t status = invoke(api, "timefreq.waterfall", in, 3, outs, 7, error);
        if (status != DVA_STATUS_OK) {
            std::printf("     waterfall error = %s\n", error.c_str());
        }
        check(status == DVA_STATUS_OK, "timefreq.waterfall 返回 OK");
        // 只断言矩阵自身自洽（rows*cols == element_count，上面那条）。
        // amp 的列数与频率轴长度的关系**尚未钉死**：实测两者不等（m2c 的 amp 是 nfft 列，
        // 频率轴是单边谱长度）。这条关系属于"逐算子数值契约"，S3 用金样钉，不许在这里猜。
        check(cols > 0.0, "waterfall 的 amp_cols 为正");
        check(rows > 0.0 && outs[2].element_count == static_cast<std::uint64_t>(rows * cols),
              "waterfall 的 element_count == rows * cols（矩阵契约）");
    }

    // ---- display.lttb：降采样点数必须等于 threshold，且 t_sampled 与 sampled 等长
    {
        const int n = 2000;
        std::vector<double> data(n);
        for (int i = 0; i < n; ++i) {
            data[i] = std::sin(0.01 * i);
        }
        double fs = 1000.0;
        double threshold = 200.0;
        dva_value in[3] = { make_out(data.data(), data.size() * sizeof(double)),
                            make_out(&fs, sizeof(fs)), make_out(&threshold, sizeof(threshold)) };
        in[0].name = "data";
        in[0].byte_size = data.size() * sizeof(double);
        in[0].element_count = data.size();
        in[1].name = "fs";
        in[1].byte_size = sizeof(fs);
        in[1].element_count = 1;
        in[2].name = "threshold";
        in[2].byte_size = sizeof(threshold);
        in[2].element_count = 1;

        std::vector<double> tv(2048), dv(2048), ts(256), sv(256);
        char diag[8192] = {};
        dva_value outs[5] = { make_out(tv.data(), tv.size() * sizeof(double)),
                              make_out(dv.data(), dv.size() * sizeof(double)),
                              make_out(ts.data(), ts.size() * sizeof(double)),
                              make_out(sv.data(), sv.size() * sizeof(double)),
                              make_text_out(diag, sizeof(diag)) };
        check(invoke(api, "display.lttb", in, 3, outs, 5, error) == DVA_STATUS_OK,
              "display.lttb 返回 OK");
        check(outs[3].element_count == 200 && outs[2].element_count == outs[3].element_count,
              "lttb 采样点数 == threshold 且两条轴等长");

        double too_big = 5000.0; // threshold >= n：必须拒绝，不静默放行
        dva_value bad[3] = { in[0], in[1], make_out(&too_big, sizeof(too_big)) };
        bad[2].name = "threshold";
        bad[2].byte_size = sizeof(too_big);
        bad[2].element_count = 1;
        check(invoke(api, "display.lttb", bad, 3, outs, 5, error) == DVA_STATUS_INVALID_ARGUMENT,
              "lttb threshold >= n -> 拒绝");
    }
#else
    std::printf("[SKIP] 分析算子未编入（DVA_M2C_ROOT "
                "未设置）：orbit/gear/bode/order/waterfall/lttb 未测\n");
#endif // DVA_ENGINE_WITH_M2C

#if DVA_ENGINE_WITH_M2C
    // ---- diagnostics 契约（设计 §7.7 / §7.7.1）：12 个字段，且容量不足时**降级不报错**
    {
        const int n = 1024;
        std::vector<double> data(n);
        for (int i = 0; i < n; ++i) {
            data[i] = std::sin(0.1 * i);
        }
        double fs = 1024.0;
        dva_value in[2] = { make_out(data.data(), data.size() * sizeof(double)),
                            make_out(&fs, sizeof(fs)) };
        in[0].name = "data";
        in[0].byte_size = data.size() * sizeof(double);
        in[0].element_count = data.size();
        in[1].name = "fs";
        in[1].byte_size = sizeof(fs);
        in[1].element_count = 1;

        std::vector<double> freq(600), mag(600), phase(600);
        char diag[8192] = {};
        dva_value outs[4] = { make_out(freq.data(), freq.size() * sizeof(double)),
                              make_out(mag.data(), mag.size() * sizeof(double)),
                              make_out(phase.data(), phase.size() * sizeof(double)),
                              make_text_out(diag, sizeof(diag)) };
        check(invoke(api, "spectrum.bode", in, 2, outs, 4, error) == DVA_STATUS_OK,
              "diagnostics: bode 返回 OK");
        const std::string text(diag, static_cast<std::size_t>(outs[3].byte_size));

        dva::json::Document doc;
        dva::json::ParseError parse_error;
        check(doc.parse(text, &parse_error), "diagnostics 是合法 JSON（走 facade 解析回来）");
        const dva::json::Value root = doc.root();
        const char *fields[] = {
            "op_id",        "elapsed_ms",  "input_samples", "output_elements", "algorithm_version",
            "impl_version", "params_hash", "quality",       "cancel_checks",   "threads_used",
            "fft_backend",  "truncated",   "notes"
        };
        bool all_present = true;
        for (const char *field : fields) {
            if (!root.has(field)) {
                all_present = false;
                std::printf("     缺字段 %s\n", field);
            }
        }
        check(all_present, "diagnostics 含设计 §7.7 的全部 12 个字段 + truncated/notes");
        check(root.member("elapsed_ms").number() > 0.0,
              "elapsed_ms 是真测出来的（>0，不再是硬编码 0）");
        check(root.member("input_samples").integer() == 1024, "input_samples 记了真实输入规模");
        check(root.member("output_elements").integer() == 3 * 513,
              "output_elements = freq+mag+phase 的元素数");
        check(root.member("quality").string() == "TOLERATED",
              "quality 取自目录声明（不是插件自填）");
        check(root.member("algorithm_version").string() == "m2c-0.1.0",
              "algorithm_version 取自目录的独立字段（§4.7）");
        check(root.member("fft_backend").string() != "none",
              "fft_backend 记录实际后端（不是 none：bode 一定走 FFT）");
        check(std::string(root.member("params_hash").string()).rfind("0x", 0) == 0,
              "params_hash 是 0x 前缀的十六进制");
        check(root.member("truncated").boolean() == false, "容量足够时 truncated=false");

        // 同一批输入、容量逐级收紧：必须出现"截断 + truncated:true"的降级形式，
        // 且降级后的 JSON 仍然合法。为什么用逐级收紧而不是"完整长度 - 1"：
        // 完整长度里含 elapsed_ms 的位数（0.05 与 0.0512345 长度不同），
        // 单点容量会让这条测试在别的机器上时绿时红——那是脆弱测试，不是严谨测试。
        const std::size_t full_size = static_cast<std::size_t>(outs[3].byte_size);
        bool saw_truncated = false;
        bool degraded_valid = false;
        std::string degraded;
        for (int shrink : { 1, 20, 60, 120 }) {
            const std::size_t capacity = (full_size > static_cast<std::size_t>(shrink))
                    ? full_size - static_cast<std::size_t>(shrink)
                    : 0;
            std::vector<char> tight(capacity, '\0');
            dva_value tight_outs[4] = { make_out(freq.data(), freq.size() * sizeof(double)),
                                        make_out(mag.data(), mag.size() * sizeof(double)),
                                        make_out(phase.data(), phase.size() * sizeof(double)),
                                        make_text_out(tight.data(), tight.size()) };
            const std::uint32_t status = invoke(api, "spectrum.bode", in, 2, tight_outs, 4, error);
            check(status == DVA_STATUS_OK, "容量收紧时成功路径不变（记账写不下不改主状态码）");
            const std::string text(tight.data(), static_cast<std::size_t>(tight_outs[3].byte_size));
            if (text.find("\"truncated\":true") != std::string::npos) {
                saw_truncated = true;
                degraded = text;
                dva::json::Document doc_degraded;
                degraded_valid = doc_degraded.parse(degraded, &parse_error);
                break;
            }
        }
        check(saw_truncated, "容量不足时置 truncated:true（降级形式）");
        check(degraded_valid, "降级后的 JSON 仍然合法（不是砍半截）");

        // 容量远小于降级形式（64 B）：记账放弃，但分析仍然成功、byte_size=0 可观测。
        char tiny[64] = {};
        dva_value tiny_outs[4] = { make_out(freq.data(), freq.size() * sizeof(double)),
                                   make_out(mag.data(), mag.size() * sizeof(double)),
                                   make_out(phase.data(), phase.size() * sizeof(double)),
                                   make_out(tiny, sizeof(tiny)) };
        const std::uint32_t tiny_status = invoke(api, "spectrum.bode", in, 2, tiny_outs, 4, error);
        check(tiny_status == DVA_STATUS_OK && tiny_outs[3].byte_size == 0,
              "容量 64 B 时记账放弃（byte_size=0）但分析不失败");
    }
#endif // DVA_ENGINE_WITH_M2C

#if DVA_ENGINE_WITH_M2C
    // ---- S3 后半段的 15 个 op：每个至少"能调 + 形状自洽 + 记账在"
    // 合成信号统一 1024 点（频谱类用 100 Hz 单音，fs=1024）；分解类用更短的 256/128 点，
    // 因为 EMD/EEMD 的代价随 n 与层数增长，测试要跑得动。
    {
        const int n = 1024;
        std::vector<double> data(n);
        for (int i = 0; i < n; ++i) {
            data[i] = std::sin(2.0 * 3.14159265358979323846 * 100.0 * i / 1024.0);
        }
        double fs = 1024.0;
        std::vector<double> speed = { 600.0, 900.0, 1200.0 };
        double fs_speed = 10.0;
        double rpm = 600.0;

        dva_value base[3] = { make_out(data.data(), data.size() * sizeof(double)),
                              make_out(&fs, sizeof(fs)), make_out(&rpm, sizeof(rpm)) };
        base[0].name = "data";
        base[0].byte_size = data.size() * sizeof(double);
        base[0].element_count = data.size();
        base[1].name = "fs";
        base[1].byte_size = sizeof(fs);
        base[1].element_count = 1;
        base[2].name = "rpm";
        base[2].byte_size = sizeof(rpm);
        base[2].element_count = 1;

        dva_value speed_in[2] = { make_out(speed.data(), speed.size() * sizeof(double)),
                                  make_out(&fs_speed, sizeof(fs_speed)) };
        speed_in[0].name = "speed";
        speed_in[0].byte_size = speed.size() * sizeof(double);
        speed_in[0].element_count = speed.size();
        speed_in[1].name = "fs_speed";
        speed_in[1].byte_size = sizeof(fs_speed);
        speed_in[1].element_count = 1;

        char diag[8192] = {};

        // 时频三兄弟（定转速）：mag 是矩阵，rows*cols 必须等于 element_count
        {
            std::vector<double> x(4096), y(4096), flat(2049 * 64);
            double rows = 0.0;
            double cols = 0.0;
            dva_value outs[6] = { make_out(x.data(), x.size() * sizeof(double)),
                                  make_out(y.data(), y.size() * sizeof(double)),
                                  make_out(flat.data(), flat.size() * sizeof(double)),
                                  make_out(&rows, sizeof(rows)),
                                  make_out(&cols, sizeof(cols)),
                                  make_text_out(diag, sizeof(diag)) };
            check(invoke(api, "timefreq.order_rpm", base, 3, outs, 6, error) == DVA_STATUS_OK,
                  "timefreq.order_rpm 返回 OK");
            check(rows > 0.0 && outs[2].element_count == static_cast<std::uint64_t>(rows * cols),
                  "timefreq.order_rpm 的 mag 满足 element_count == rows*cols");
            check(outs[1].element_count == static_cast<std::uint64_t>(rows),
                  "timefreq.order_rpm 的 orders_y 长度 == mag 行数（频率轴与矩阵同构）");
        }
        {
            std::vector<double> x(4096), y(4096), flat(2049 * 64);
            double rows = 0.0;
            double cols = 0.0;
            dva_value outs[6] = { make_out(x.data(), x.size() * sizeof(double)),
                                  make_out(y.data(), y.size() * sizeof(double)),
                                  make_out(flat.data(), flat.size() * sizeof(double)),
                                  make_out(&rows, sizeof(rows)),
                                  make_out(&cols, sizeof(cols)),
                                  make_text_out(diag, sizeof(diag)) };
            check(invoke(api, "timefreq.freq_rpm", base, 3, outs, 6, error) == DVA_STATUS_OK,
                  "timefreq.freq_rpm 返回 OK");
            check(rows > 0.0 && outs[2].element_count == static_cast<std::uint64_t>(rows * cols),
                  "timefreq.freq_rpm 的 mag 满足 element_count == rows*cols");
        }
        {
            std::vector<double> f(4096), t(256), flat(2049 * 64);
            double rows = 0.0;
            double cols = 0.0;
            dva_value outs[6] = { make_out(f.data(), f.size() * sizeof(double)),
                                  make_out(t.data(), t.size() * sizeof(double)),
                                  make_out(flat.data(), flat.size() * sizeof(double)),
                                  make_out(&rows, sizeof(rows)),
                                  make_out(&cols, sizeof(cols)),
                                  make_text_out(diag, sizeof(diag)) };
            check(invoke(api, "timefreq.freq_time", base, 2, outs, 6, error) == DVA_STATUS_OK,
                  "timefreq.freq_time 返回 OK");
            // §5.5.2 的转置陷阱：fre_time 的 S_z 是**转置过**的（行=帧、列=频率），
            // 与 waterfall/jczsp 的 [频率 × 帧] 相反。这里把方向钉住，避免"统一成一样"。
            check(outs[1].element_count == static_cast<std::uint64_t>(rows)
                          && outs[0].element_count == static_cast<std::uint64_t>(cols),
                  "timefreq.freq_time 的 s 是 [帧 × 频率]（t 长度==行、f 长度==列）");
        }

        // 变转速两族：先验"转速非单调必须拒绝"，再验正常路径
        {
            std::vector<double> bad_speed = { 600.0, 700.0, 650.0 };
            dva_value in[4] = { base[0], base[1],
                                make_out(bad_speed.data(), bad_speed.size() * sizeof(double)),
                                speed_in[1] };
            in[2].name = "speed";
            in[2].byte_size = bad_speed.size() * sizeof(double);
            in[2].element_count = bad_speed.size();
            std::vector<double> x(4096), y(4096), flat(2049 * 64);
            double rows = 0.0;
            double cols = 0.0;
            dva_value outs[6] = { make_out(x.data(), x.size() * sizeof(double)),
                                  make_out(y.data(), y.size() * sizeof(double)),
                                  make_out(flat.data(), flat.size() * sizeof(double)),
                                  make_out(&rows, sizeof(rows)),
                                  make_out(&cols, sizeof(cols)),
                                  make_text_out(diag, sizeof(diag)) };
            check(invoke(api, "timefreq.order_rpm.variable", in, 4, outs, 6, error)
                                  == DVA_STATUS_INVALID_VALUE
                          && error.find("第 2 点") != std::string::npos,
                  "timefreq.order_rpm.variable 转速非单调 -> 拒绝并指出第一个违反点");
        }
        {
            dva_value in[4] = { base[0], base[1], speed_in[0], speed_in[1] };
            std::vector<double> x(4096), y(4096), flat(4096 * 64);
            double rows = 0.0;
            double cols = 0.0;
            dva_value outs[6] = { make_out(x.data(), x.size() * sizeof(double)),
                                  make_out(y.data(), y.size() * sizeof(double)),
                                  make_out(flat.data(), flat.size() * sizeof(double)),
                                  make_out(&rows, sizeof(rows)),
                                  make_out(&cols, sizeof(cols)),
                                  make_text_out(diag, sizeof(diag)) };
            const std::uint32_t st =
                    invoke(api, "timefreq.freq_rpm.variable", in, 4, outs, 6, error);
            if (st != DVA_STATUS_OK) {
                std::printf("     freq_rpm.variable error = %s\n", error.c_str());
            }
            check(st == DVA_STATUS_OK, "timefreq.freq_rpm.variable 返回 OK");
        }

        // 阶次跟踪：8 个向量输出 + 记账
        {
            double o_target = 1.0;
            dva_value in[5] = { base[0], base[1], speed_in[0], speed_in[1],
                                make_out(&o_target, sizeof(o_target)) };
            in[4].name = "o_target";
            in[4].byte_size = sizeof(o_target);
            in[4].element_count = 1;
            // 阶次跟踪的中间序列长度由转速插值决定，可能远大于 n：给足 32k。
            std::vector<double> a(32768), b(32768), c(32768), d(32768), e(32768), f(32768),
                    g(32768), h(32768);
            dva_value outs[9] = { make_out(a.data(), a.size() * sizeof(double)),
                                  make_out(b.data(), b.size() * sizeof(double)),
                                  make_out(c.data(), c.size() * sizeof(double)),
                                  make_out(d.data(), d.size() * sizeof(double)),
                                  make_out(e.data(), e.size() * sizeof(double)),
                                  make_out(f.data(), f.size() * sizeof(double)),
                                  make_out(g.data(), g.size() * sizeof(double)),
                                  make_out(h.data(), h.size() * sizeof(double)),
                                  make_text_out(diag, sizeof(diag)) };
            const std::uint32_t st = invoke(api, "order.track", in, 5, outs, 9, error);
            if (st != DVA_STATUS_OK) {
                std::printf("     order.track error = %s\n", error.c_str());
            }
            check(st == DVA_STATUS_OK, "order.track 返回 OK");
            check(outs[0].element_count == static_cast<std::uint64_t>(n),
                  "order.track 的 t_vib 长度 == 输入长度");
        }

        // 形态学：t 与 denoised 等长
        {
            double se_length = 8.0;
            double iterations = 2.0;
            dva_value in[4] = { base[0], base[1], make_out(&se_length, sizeof(se_length)),
                                make_out(&iterations, sizeof(iterations)) };
            in[2].name = "se_length";
            in[2].byte_size = sizeof(se_length);
            in[2].element_count = 1;
            in[3].name = "num_iterations";
            in[3].byte_size = sizeof(iterations);
            in[3].element_count = 1;
            std::vector<double> t(1024), den(1024), xfs(1024), xfr(1024);
            dva_value outs[5] = { make_out(t.data(), t.size() * sizeof(double)),
                                  make_out(den.data(), den.size() * sizeof(double)),
                                  make_out(xfs.data(), xfs.size() * sizeof(double)),
                                  make_out(xfr.data(), xfr.size() * sizeof(double)),
                                  make_text_out(diag, sizeof(diag)) };
            check(invoke(api, "filter.morphology", in, 4, outs, 5, error) == DVA_STATUS_OK,
                  "filter.morphology 返回 OK");
            check(outs[0].element_count == outs[1].element_count && outs[1].element_count > 0,
                  "filter.morphology 的 t 与 denoised 等长");
        }

        // 特征：1024 点 / 每段 256 -> 4 段
        {
            double seg = 256.0;
            double feature_id = 1.0;
            dva_value in[4] = { base[0], base[1], make_out(&seg, sizeof(seg)),
                                make_out(&feature_id, sizeof(feature_id)) };
            in[2].name = "l";
            in[2].byte_size = sizeof(seg);
            in[2].element_count = 1;
            in[3].name = "feature_id";
            in[3].byte_size = sizeof(feature_id);
            in[3].element_count = 1;
            std::vector<double> ts(64), fv(64), tt(64), ft(64);
            dva_value outs[5] = { make_out(ts.data(), ts.size() * sizeof(double)),
                                  make_out(fv.data(), fv.size() * sizeof(double)),
                                  make_out(tt.data(), tt.size() * sizeof(double)),
                                  make_out(ft.data(), ft.size() * sizeof(double)),
                                  make_text_out(diag, sizeof(diag)) };
            const std::uint32_t fst = invoke(api, "feature.analysis", in, 4, outs, 5, error);
            if (fst != DVA_STATUS_OK) {
                std::printf("     feature.analysis error = %s\n", error.c_str());
            }
            check(fst == DVA_STATUS_OK, "feature.analysis 返回 OK");
            check(outs[1].element_count == 4, "feature.analysis 的段数 == floor(n/l) == 4");
            // feature_id 越界必须拒绝（35 项特征，36 是实验项）
            double bad_id = 36.0;
            dva_value bad[4] = { in[0], in[1], in[2], make_out(&bad_id, sizeof(bad_id)) };
            bad[3].name = "feature_id";
            bad[3].byte_size = sizeof(bad_id);
            bad[3].element_count = 1;
            check(invoke(api, "feature.analysis", bad, 4, outs, 5, error)
                                  == DVA_STATUS_INVALID_ARGUMENT
                          && error.find("feature_id") != std::string::npos,
                  "feature.analysis 的 feature_id=36 -> 拒绝并点名");
        }

        // 分解：256 点，矩阵形状必须自洽
        {
            const int dn = 256;
            std::vector<double> small(dn);
            for (int i = 0; i < dn; ++i) {
                small[i] = std::sin(0.05 * i) + 0.3 * std::sin(0.4 * i);
            }
            dva_value din[2] = { make_out(small.data(), small.size() * sizeof(double)),
                                 make_out(&fs, sizeof(fs)) };
            din[0].name = "data";
            din[0].byte_size = small.size() * sizeof(double);
            din[0].element_count = small.size();
            din[1].name = "fs";
            din[1].byte_size = sizeof(fs);
            din[1].element_count = 1;

            std::vector<double> tv(256), imf(10 * 256), freq(10 * 256), mag(10 * 256);
            double r1 = 0.0, c1 = 0.0, r2 = 0.0, c2 = 0.0, r3 = 0.0, c3 = 0.0;
            dva_value outs[11] = { make_out(tv.data(), tv.size() * sizeof(double)),
                                   make_out(imf.data(), imf.size() * sizeof(double)),
                                   make_out(&r1, sizeof(r1)),
                                   make_out(&c1, sizeof(c1)),
                                   make_out(freq.data(), freq.size() * sizeof(double)),
                                   make_out(&r2, sizeof(r2)),
                                   make_out(&c2, sizeof(c2)),
                                   make_out(mag.data(), mag.size() * sizeof(double)),
                                   make_out(&r3, sizeof(r3)),
                                   make_out(&c3, sizeof(c3)),
                                   make_text_out(diag, sizeof(diag)) };
            const std::uint32_t st = invoke(api, "decomp.emd.all", din, 2, outs, 11, error);
            if (st != DVA_STATUS_OK) {
                std::printf("     emd.all error = %s\n", error.c_str());
            }
            check(st == DVA_STATUS_OK, "decomp.emd.all 返回 OK");
            check(r1 > 0.0 && c1 == dn
                          && outs[1].element_count == static_cast<std::uint64_t>(r1 * c1),
                  "decomp.emd.all 的 imf 形状自洽（cols==n）");
            check(outs[0].element_count == static_cast<std::uint64_t>(dn),
                  "decomp.emd.all 的 t 长度 == n");
            check(r1 <= 10.0, "decomp.emd.all 的层数不超过 plan 的容量上界 kMaxImf=10");

            std::vector<double> imf1(256), xfs(1024), xfr(1024);
            double imfn = 1.0;
            dva_value sin_[3] = { din[0], din[1], make_out(&imfn, sizeof(imfn)) };
            sin_[2].name = "imf_index";
            sin_[2].byte_size = sizeof(imfn);
            sin_[2].element_count = 1;
            dva_value sout[5] = { make_out(tv.data(), tv.size() * sizeof(double)),
                                  make_out(imf1.data(), imf1.size() * sizeof(double)),
                                  make_out(xfs.data(), xfs.size() * sizeof(double)),
                                  make_out(xfr.data(), xfr.size() * sizeof(double)),
                                  make_text_out(diag, sizeof(diag)) };
            check(invoke(api, "decomp.emd.selected", sin_, 3, sout, 5, error) == DVA_STATUS_OK,
                  "decomp.emd.selected 返回 OK");
            check(sout[1].element_count == static_cast<std::uint64_t>(dn),
                  "decomp.emd.selected 的 imf 长度 == n");
        }
        {
            const int dn = 256;
            std::vector<double> small(dn);
            for (int i = 0; i < dn; ++i) {
                small[i] = std::sin(0.05 * i);
            }
            dva_value din[2] = { make_out(small.data(), small.size() * sizeof(double)),
                                 make_out(&fs, sizeof(fs)) };
            din[0].name = "data";
            din[0].byte_size = small.size() * sizeof(double);
            din[0].element_count = small.size();
            din[1].name = "fs";
            din[1].byte_size = sizeof(fs);
            din[1].element_count = 1;

            double alpha = 2000.0;
            double k = 3.0;
            dva_value vin[4] = { din[0], din[1], make_out(&alpha, sizeof(alpha)),
                                 make_out(&k, sizeof(k)) };
            vin[2].name = "alpha";
            vin[2].byte_size = sizeof(alpha);
            vin[2].element_count = 1;
            vin[3].name = "k";
            vin[3].byte_size = sizeof(k);
            vin[3].element_count = 1;

            std::vector<double> tv(256), imf(10 * 256), freq(10 * 256), mag(10 * 256);
            double r1 = 0.0, c1 = 0.0, r2 = 0.0, c2 = 0.0, r3 = 0.0, c3 = 0.0;
            dva_value outs[11] = { make_out(tv.data(), tv.size() * sizeof(double)),
                                   make_out(imf.data(), imf.size() * sizeof(double)),
                                   make_out(&r1, sizeof(r1)),
                                   make_out(&c1, sizeof(c1)),
                                   make_out(freq.data(), freq.size() * sizeof(double)),
                                   make_out(&r2, sizeof(r2)),
                                   make_out(&c2, sizeof(c2)),
                                   make_out(mag.data(), mag.size() * sizeof(double)),
                                   make_out(&r3, sizeof(r3)),
                                   make_out(&c3, sizeof(c3)),
                                   make_text_out(diag, sizeof(diag)) };
            const std::uint32_t st = invoke(api, "decomp.vmd.all", vin, 4, outs, 11, error);
            if (st != DVA_STATUS_OK) {
                std::printf("     vmd.all error = %s\n", error.c_str());
            }
            check(st == DVA_STATUS_OK, "decomp.vmd.all 返回 OK");
            check(r1 == 3.0 && c1 == dn, "decomp.vmd.all 的 imf 形状 == k×n（B 类可推导）");
        }
        {
            const int dn = 128;
            std::vector<double> small(dn);
            for (int i = 0; i < dn; ++i) {
                small[i] = std::sin(0.05 * i);
            }
            dva_value din[2] = { make_out(small.data(), small.size() * sizeof(double)),
                                 make_out(&fs, sizeof(fs)) };
            din[0].name = "data";
            din[0].byte_size = small.size() * sizeof(double);
            din[0].element_count = small.size();
            din[1].name = "fs";
            din[1].byte_size = sizeof(fs);
            din[1].element_count = 1;
            double nstd = 0.2;
            double nr = 2.0;
            double max_iter = 5.0;
            dva_value ein[5] = { din[0], din[1], make_out(&nstd, sizeof(nstd)),
                                 make_out(&nr, sizeof(nr)), make_out(&max_iter, sizeof(max_iter)) };
            ein[2].name = "nstd";
            ein[2].byte_size = sizeof(nstd);
            ein[2].element_count = 1;
            ein[3].name = "nr";
            ein[3].byte_size = sizeof(nr);
            ein[3].element_count = 1;
            ein[4].name = "max_iter";
            ein[4].byte_size = sizeof(max_iter);
            ein[4].element_count = 1;
            std::vector<double> tv(128), imf(10 * 128), freq(10 * 128), mag(10 * 128);
            double r1 = 0.0, c1 = 0.0, r2 = 0.0, c2 = 0.0, r3 = 0.0, c3 = 0.0;
            dva_value outs[11] = { make_out(tv.data(), tv.size() * sizeof(double)),
                                   make_out(imf.data(), imf.size() * sizeof(double)),
                                   make_out(&r1, sizeof(r1)),
                                   make_out(&c1, sizeof(c1)),
                                   make_out(freq.data(), freq.size() * sizeof(double)),
                                   make_out(&r2, sizeof(r2)),
                                   make_out(&c2, sizeof(c2)),
                                   make_out(mag.data(), mag.size() * sizeof(double)),
                                   make_out(&r3, sizeof(r3)),
                                   make_out(&c3, sizeof(c3)),
                                   make_text_out(diag, sizeof(diag)) };
            const std::uint32_t st = invoke(api, "decomp.eemd.all", ein, 5, outs, 11, error);
            if (st != DVA_STATUS_OK) {
                std::printf("     eemd.all error = %s\n", error.c_str());
            }
            check(st == DVA_STATUS_OK, "decomp.eemd.all 返回 OK（EXPERIMENTAL，不参与判据）");
        }

        // 趋势：feature 序列做 ε-SVR 平滑
        {
            std::vector<double> feature(20);
            for (int i = 0; i < 20; ++i) {
                feature[i] = 1.0 + 0.1 * i;
            }
            dva_value fin = make_out(feature.data(), feature.size() * sizeof(double));
            fin.name = "feature";
            fin.byte_size = feature.size() * sizeof(double);
            fin.element_count = feature.size();
            std::vector<double> sim(64);
            dva_value outs[2] = { make_out(sim.data(), sim.size() * sizeof(double)),
                                  make_text_out(diag, sizeof(diag)) };
            const std::uint32_t st = invoke(api, "trend.svm", &fin, 1, outs, 2, error);
            if (st != DVA_STATUS_OK) {
                std::printf("     trend.svm error = %s\n", error.c_str());
            }
            check(st == DVA_STATUS_OK && outs[0].element_count > 0, "trend.svm 返回 OK 且非空");
        }
    }
#endif // DVA_ENGINE_WITH_M2C

    // ---- 未知 op_id：UNSUPPORTED 且诊断非空（目录里的 28 个 op 已全部接上，
    //      所以这条用**目录外**的 ID 来测，不能再拿 decomp.emd.all 当"未实现"样本）
    {
        dva_value out = make_out(nullptr, 0);
        const std::uint32_t status = invoke(api, "decomp.nosuch.all", nullptr, 0, &out, 1, error);
        check(status == DVA_STATUS_UNSUPPORTED && !error.empty(),
              "未知 op_id -> UNSUPPORTED 且有诊断");
    }

#if !DVA_ENGINE_WITH_M2C
    // 没有 m2c 时元 op 已经验过（catalog/plan/configure 与 m2c 无关），分析面无法验证。
    // 返回 77 让 ctest 标成 Skipped——既不是假绿，也不是假红。
    std::printf("engine.meta: SKIP (DVA_M2C_ROOT 未设置，分析算子未编入)\n");
    return DVA_SKIP_EXIT;
#endif

    if (failures == 0) {
        std::printf("engine.meta: PASS\n");
        return 0;
    }
    std::printf("engine.meta: FAIL (%d)\n", failures);
    return 1;
}
