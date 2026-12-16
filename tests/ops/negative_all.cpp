// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 失败路径契约（设计 §7.6.1 / ABI-SPEC §5.1 §5.2 §5.4）。
//
// 三块，对应 P4 审查的 R02 / R03 / R04：
//   1. 逐算子制造失败：25 个分析 + 3 个元 op 在**缺参数**时必须返回非 OK、
//      诊断非空、且**一个字节都不写**调用方缓冲；
//   2. 输入描述符不自洽：字节数非 8 的整倍数、元素数与字节数不符、
//      元素数溢出、类型不是 F64、输入输出别名——全部必须在算法之前拒绝；
//   3. `engine.configure` 事务性：任何失败都不改变当前 FFT 后端。
//
// 覆盖规格：REQ-ANA-001…008

#include "op_table.h"

#include "dva/json/Json.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#if DVA_ENGINE_WITH_M2C
#  include "m2c/m2c.hpp"

// 辅助函数整块只在真编入分析算子时才有意义。`main` 在没编入时直接 `return 77`
// （ctest 记为 SKIP），但如果辅助函数照旧编译，它们就成了"定义但未使用"——
// GCC 9.3 在 `-Werror` 下直接报 `unused-function`，而 MSVC 不报，于是这个问题
// 只会在 Linux 门禁上暴露（2026-10-27 麒麟实测）。
namespace {

using dva::ops_test::invoke;
using dva::ops_test::OpCase;
using dva::ops_test::OutputPool;

int g_failures = 0;

void check(bool ok, const std::string &what)
{
    if (ok) {
        std::printf("[PASS] %s\n", what.c_str());
        return;
    }
    std::printf("[FAIL] %s\n", what.c_str());
    ++g_failures;
}

constexpr std::uint8_t kSentinel = 0x5A;

// `bytes` / `elements` 都是 `std::uint64_t`，类型上可互换，但语义固定且写反了
// 测试自己就会红（字节数与元素数互换会让 element_count 校验失败）。
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
dva_value make_f64(const char *name, void *data, std::uint64_t bytes, std::uint64_t elements)
{
    dva_value v{};
    v.struct_size = static_cast<std::uint32_t>(sizeof(dva_value));
    v.type = DVA_VALUE_F64;
    v.name = name;
    v.data = data;
    v.byte_size = bytes;
    v.element_count = elements;
    v.byte_capacity = bytes;
    return v;
}

/// 调一次并断言"失败 + 诊断非空 + payload 未写"。
void expect_rejected(const dva_module_api &api, const OpCase &c, const dva_value *in,
                     std::uint32_t in_count, const std::string &what, std::uint32_t expected = 0u)
{
    OutputPool pool;
    // 给足容量：失败原因必须是参数，不是容量。
    pool.reset(std::vector<std::uint64_t>(c.output_count, 4096u), kSentinel);
    std::string error;
    const std::uint32_t status =
            invoke(api, c.op_id, in, in_count, pool.values(), pool.count(), &error, &g_failures);

    check(status != DVA_STATUS_OK, what + " -> 必须失败");
    check(!error.empty(), what + " -> 诊断非空");
    if (expected != 0u) {
        check(status == expected,
              what + " -> 状态码是 " + std::to_string(expected) + "（实际 " + std::to_string(status)
                      + "）");
    }
    bool untouched = true;
    for (std::uint32_t j = 0; j < c.data_outputs; ++j) {
        if (!pool.payload_is(j, 4096u, kSentinel)) {
            std::printf("     第 %u 个输出的 payload 被写过了\n", j);
            untouched = false;
        }
    }
    check(untouched, what + " -> 调用方缓冲未被写");
}

// ---------------------------------------------------------------- 1. 缺参数

void missing_arguments(const dva_module_api &api)
{
    std::printf("\n--- 缺参数：每个算子都必须拒绝 ---\n");
    for (const OpCase &c : dva::ops_test::op_cases()) {
        // engine.catalog 没有参数，空输入是合法的。
        if (std::strcmp(c.op_id, "engine.catalog") == 0) {
            OutputPool pool;
            // `std::uint64_t{ 128 } * 1024`：若写成 `128u * 1024u`，乘法在 unsigned int
            // 里做、再隐式加宽到 uint64_t，clang-tidy 的
            // bugprone-implicit-widening-of-multiplication-result 会拦。
            pool.reset(std::vector<std::uint64_t>(c.output_count, std::uint64_t{ 128 } * 1024),
                       kSentinel);
            std::string error;
            const std::uint32_t st = invoke(api, c.op_id, nullptr, 0u, pool.values(), pool.count(),
                                            &error, &g_failures);
            check(st == DVA_STATUS_OK, "engine.catalog 空输入是合法的（对照项）");
            continue;
        }
        expect_rejected(api, c, nullptr, 0u, std::string(c.op_id) + " 空输入");
    }
}

// ---------------------------------------------------------------- 2. 输入描述符不自洽

void bad_input_metadata(const dva_module_api &api)
{
    std::printf("\n--- 输入描述符不自洽：必须在算法之前拒绝 ---\n");

    std::vector<double> data(64, 1.0);
    double fs = 1024.0;
    const std::uint64_t data_bytes = data.size() * sizeof(double);

    OpCase bode{};
    bode.op_id = "spectrum.bode";
    bode.output_count = 4;
    bode.data_outputs = 3;

    // 2.1 字节数不是 sizeof(double) 的整倍数
    {
        dva_value in[2] = { make_f64("data", data.data(), data_bytes - 4u, data.size()),
                            make_f64("fs", &fs, sizeof(fs), 1u) };
        expect_rejected(api, bode, in, 2u, "data.byte_size 非 8 的整倍数",
                        DVA_STATUS_INVALID_ARGUMENT);
    }
    // 2.2 元素数比字节数大（会直接导致越界读）
    {
        dva_value in[2] = { make_f64("data", data.data(), data_bytes, data.size() * 1000u),
                            make_f64("fs", &fs, sizeof(fs), 1u) };
        expect_rejected(api, bode, in, 2u, "data.element_count 远大于 byte_size/8",
                        DVA_STATUS_INVALID_ARGUMENT);
    }
    // 2.3 元素数溢出（element_count * 8 回绕）
    {
        dva_value in[2] = { make_f64("data", data.data(), data_bytes,
                                     UINT64_MAX / sizeof(double) + 1u),
                            make_f64("fs", &fs, sizeof(fs), 1u) };
        expect_rejected(api, bode, in, 2u, "data.element_count 乘 8 溢出",
                        DVA_STATUS_INVALID_ARGUMENT);
    }
    // 2.4 类型不是 F64
    {
        dva_value in[2] = { make_f64("data", data.data(), data_bytes, data.size()),
                            make_f64("fs", &fs, sizeof(fs), 1u) };
        in[0].type = DVA_VALUE_UTF8;
        expect_rejected(api, bode, in, 2u, "data.type 不是 F64", DVA_STATUS_INVALID_ARGUMENT);
    }
    // 2.5 标量声明了多个元素
    {
        dva_value in[2] = { make_f64("data", data.data(), data_bytes, data.size()),
                            make_f64("fs", &fs, sizeof(fs), 7u) };
        expect_rejected(api, bode, in, 2u, "fs.element_count 不是 1", DVA_STATUS_INVALID_ARGUMENT);
    }
    // 2.6 输入与输出别名（ABI-SPEC §5.1）
    {
        dva_value in[2] = { make_f64("data", data.data(), data_bytes, data.size()),
                            make_f64("fs", &fs, sizeof(fs), 1u) };
        OutputPool pool;
        pool.reset(std::vector<std::uint64_t>(4u, 4096u), kSentinel);
        dva_value *outs = pool.values();
        outs[0].data = data.data(); // 输出直接指向输入缓冲
        std::string error;
        const std::uint32_t st =
                invoke(api, "spectrum.bode", in, 2u, outs, pool.count(), &error, &g_failures);
        check(st == DVA_STATUS_INVALID_ARGUMENT, "输入输出别名 -> INVALID_ARGUMENT");
    }
}

// ---------------------------------------------------------------- 3. configure 事务性

std::string active_backend(const dva_module_api &api)
{
    std::vector<double> data = dva::ops_test::make_signal();
    double fs = 1024.0;
    dva_value in[2] = { make_f64("data", data.data(), data.size() * sizeof(double), data.size()),
                        make_f64("fs", &fs, sizeof(fs), 1u) };
    std::vector<double> freq(600), mag(600), phase(600);
    char diag[8192] = {};
    OutputPool pool;
    std::vector<std::uint64_t> sizes = { freq.size() * sizeof(double), mag.size() * sizeof(double),
                                         phase.size() * sizeof(double), sizeof(diag) };
    pool.reset(sizes, 0u);
    std::string error;
    if (invoke(api, "spectrum.bode", in, 2u, pool.values(), pool.count(), &error, &g_failures)
        != DVA_STATUS_OK) {
        return "<bode 失败>";
    }
    const std::string text(diag, static_cast<std::size_t>(pool.byte_size(3)));
    dva::json::Document doc;
    dva::json::ParseError parse_error;
    if (!doc.parse(text, &parse_error)) {
        return "<diagnostics 不是 JSON>";
    }
    return std::string(doc.root().member("fft_backend").string());
}

void configure_is_transactional(const dva_module_api &api)
{
    std::printf("\n--- engine.configure 事务性：失败不得改变后端 ---\n");

    auto do_configure = [&](const char *backend, std::uint32_t output_count, std::string *error) {
        OutputPool pool;
        pool.reset(std::vector<std::uint64_t>(2u, 64u), 0u);
        dva_value in = make_f64("fft_backend", const_cast<char *>(backend), std::strlen(backend),
                                std::strlen(backend));
        in.type = DVA_VALUE_UTF8;
        return invoke(api, "engine.configure", &in, 1u, pool.values(),
                      (output_count < 2u) ? output_count : pool.count(), error, &g_failures);
    };

    // 先落到一个已知状态
    std::string error;
    const std::uint32_t base = do_configure("pocketfft", 2u, &error);
    check(base == DVA_STATUS_OK, "configure(pocketfft) 基线成功");
    const std::string before = active_backend(api);

    // 3.1 输出槽位不足：必须失败且后端不变
    const std::uint32_t short_slots = do_configure("fftw", 1u, &error);
    check(short_slots == DVA_STATUS_INVALID_ARGUMENT,
          "configure 只给 1 个输出 -> INVALID_ARGUMENT");
    check(active_backend(api) == before, "configure 因输出槽位不足失败后，后端未改变");

    // 3.2 未知后端：必须失败且后端不变
    const std::uint32_t unknown = do_configure("bogus", 2u, &error);
    check(unknown == DVA_STATUS_INVALID_VALUE, "configure(未知后端) -> INVALID_VALUE");
    check(active_backend(api) == before, "configure 因后端名非法失败后，后端未改变");

    // 3.3 输出容量不足：必须失败且后端不变（P4 之前这里会把后端切走）
    {
        dva_value in = make_f64("fft_backend", const_cast<char *>("fftw"), 4u, 4u);
        in.type = DVA_VALUE_UTF8;
        OutputPool pool;
        pool.reset(std::vector<std::uint64_t>(2u, 0u), 0u); // 容量 0
        std::string err;
        const std::uint32_t st = invoke(api, "engine.configure", &in, 1u, pool.values(),
                                        pool.count(), &err, &g_failures);
        check(st == DVA_STATUS_BUFFER_TOO_SMALL, "configure 输出容量 0 -> BUFFER_TOO_SMALL");
        check(active_backend(api) == before, "configure 因输出容量不足失败后，后端未改变");
    }
}

} // namespace

#endif // DVA_ENGINE_WITH_M2C

int main()
{
#if !DVA_ENGINE_WITH_M2C
    std::printf("negative.all: SKIP (DVA_M2C_ROOT 未设置，分析算子未编入)\n");
    return 77;
#else
    dva_module_api api{};
    api.struct_size = static_cast<std::uint32_t>(sizeof(dva_module_api));
    if (dva_module_entry(DVA_ABI_MAJOR, DVA_ABI_MINOR, &api) != DVA_STATUS_OK) {
        std::printf("negative.all: FAIL（dva_module_entry 失败）\n");
        return 1;
    }

    missing_arguments(api);
    bad_input_metadata(api);
    configure_is_transactional(api);

    if (g_failures == 0) {
        std::printf("\nnegative.all: PASS\n");
        return 0;
    }
    std::printf("\nnegative.all: FAIL (%d)\n", g_failures);
    return 1;
#endif
}
