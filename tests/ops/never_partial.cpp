// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 输出失败原子性 + "引擎侧永不返回 PARTIAL"（设计 §7.6.1 / ABI-SPEC §5.4 §5.5）。
//
// 这条测试回答的是 P4 审查 R01 的那句话：
//   "调用方收到失败状态，却无法确定部分输出是否已被覆盖。"
// 判据是逐槽位收紧容量：把第 i 个输出砍掉 8 字节，其余给足，然后
//   * 状态必须是 BUFFER_TOO_SMALL；
//   * **所有**槽位的 payload 必须与调用前逐字节相同；
//   * 所有槽位的 byte_size / element_count 必须回填为"所需值"。
// 只要有一个槽位被写过，就说明提交阶段不是原子的——这正是 P4 之前 26 个 op
// 各写各的 if 留下的缺陷。
//
// 覆盖规格：REQ-ANA-001…008

#include "op_table.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#if DVA_ENGINE_WITH_M2C
#  include "m2c/m2c.hpp"

// 与 negative_all.cpp 同因：没编入分析算子时 `main` 直接 `return 77`（SKIP），
// 辅助函数若照旧编译就是"定义但未使用"，GCC 9.3 的 `-Werror` 会拦（MSVC 不报）。
namespace {

using dva::ops_test::InputBag;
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

constexpr std::uint8_t kSentinel = 0xCD;

/// 两段式第一段：全部槽位容量 0，取回每个输出所需字节数。
bool discover_sizes(const dva_module_api &api, const OpCase &c, const std::vector<dva_value> &in,
                    std::vector<std::uint64_t> *sizes, std::string *error)
{
    OutputPool pool;
    pool.reset(std::vector<std::uint64_t>(c.output_count, 0u), kSentinel);
    const std::uint32_t status =
            invoke(api, c.op_id, in.data(), static_cast<std::uint32_t>(in.size()), pool.values(),
                   pool.count(), error, &g_failures);
    // 允许 OK：某些算子在某些输入下确实产出全零长度输出，那时容量 0 就够。
    if (status != DVA_STATUS_BUFFER_TOO_SMALL && status != DVA_STATUS_OK) {
        std::printf("     两段式第一段状态 = %u，error = %s\n", status, error->c_str());
        return false;
    }
    sizes->assign(c.output_count, 0u);
    for (std::uint32_t i = 0; i < c.output_count; ++i) {
        (*sizes)[i] = pool.byte_size(i);
    }
    return true;
}

void run_case(const dva_module_api &api, const OpCase &c)
{
    const std::string op = c.op_id;

    InputBag bag;
    c.build(&bag);
    const std::vector<dva_value> &in = bag.seal();

    // ---- 1. 两段式：先问需要多大
    std::vector<std::uint64_t> sizes;
    std::string error;
    if (!discover_sizes(api, c, in, &sizes, &error)) {
        check(false, op + "：两段式第一段应当返回所需长度");
        return;
    }

    // ---- 2. 按所需长度给足，跑一次作为基线
    OutputPool pool;
    pool.reset(sizes, kSentinel);
    std::uint32_t status = invoke(api, c.op_id, in.data(), static_cast<std::uint32_t>(in.size()),
                                  pool.values(), pool.count(), &error, &g_failures);
    if (status != DVA_STATUS_OK) {
        std::printf("     基线调用状态 = %u，error = %s\n", status, error.c_str());
        check(false, op + "：给足容量后应当成功");
        return;
    }
    // 基线跑完再问一次实际长度：C 类（EMD/EEMD）的层数由数据决定，
    // 两段式第一段给的是"所需"，可能与实际略有出入（不会更小）。
    std::vector<std::uint64_t> actual(c.output_count, 0u);
    for (std::uint32_t i = 0; i < c.output_count; ++i) {
        actual[i] = pool.byte_size(i);
    }

    // ---- 3. 逐槽位收紧：数据输出必须"全失败、零写入"
    for (std::uint32_t target = 0; target < c.data_outputs; ++target) {
        OutputPool shrunk;
        shrunk.reset(actual, kSentinel);
        shrunk.shrink(target, sizeof(double));
        // 只对确实有数据的槽位做：0 字节输出的"收紧"没有意义。
        if (actual[target] == 0u) {
            continue;
        }
        const std::uint32_t st =
                invoke(api, c.op_id, in.data(), static_cast<std::uint32_t>(in.size()),
                       shrunk.values(), shrunk.count(), &error, &g_failures);
        const std::string tag = op + " 第 " + std::to_string(target) + " 个输出收紧";

        check(st == DVA_STATUS_BUFFER_TOO_SMALL, tag + " -> BUFFER_TOO_SMALL");
        if (st != DVA_STATUS_BUFFER_TOO_SMALL) {
            continue;
        }
        // payload 一个字节都不许动（含被收紧的那个槽位已写满的部分）。
        bool untouched = true;
        for (std::uint32_t j = 0; j < c.data_outputs; ++j) {
            if (!shrunk.payload_is(j, actual[j], kSentinel)) {
                std::printf("     第 %u 个输出的 payload 被写过了\n", j);
                untouched = false;
            }
        }
        check(untouched, tag + " -> 所有数据输出的 payload 保持调用前状态");

        // 所需长度必须全部回填（调用方据此一次扩容到位）。
        bool backfilled = true;
        for (std::uint32_t j = 0; j < c.data_outputs; ++j) {
            if (shrunk.byte_size(j) != actual[j]) {
                std::printf("     第 %u 个输出回填 byte_size=%llu，实际需要 %llu\n", j,
                            static_cast<unsigned long long>(shrunk.byte_size(j)),
                            static_cast<unsigned long long>(actual[j]));
                backfilled = false;
            }
        }
        check(backfilled, tag + " -> 所有输出的 byte_size 回填为所需值");
    }

    // ---- 4. diagnostics 单独一条：写不下只能降级，不许让分析失败（设计 §7.7.1）
    if (dva::ops_test::has_diagnostics(c)) {
        const std::uint32_t last = c.output_count - 1u;
        OutputPool tight;
        std::vector<std::uint64_t> tight_sizes = actual;
        tight_sizes[last] = 64u; // 远小于目录声明的 8192
        tight.reset(tight_sizes, kSentinel);
        const std::uint32_t st =
                invoke(api, c.op_id, in.data(), static_cast<std::uint32_t>(in.size()),
                       tight.values(), tight.count(), &error, &g_failures);
        check(st == DVA_STATUS_OK, op + " diagnostics 只有 64 B 时仍然成功（降级不失败）");
    }
}

} // namespace

#endif // DVA_ENGINE_WITH_M2C

int main()
{
#if !DVA_ENGINE_WITH_M2C
    std::printf("never.partial: SKIP (DVA_M2C_ROOT 未设置，分析算子未编入)\n");
    return 77;
#else
    dva_module_api api{};
    api.struct_size = static_cast<std::uint32_t>(sizeof(dva_module_api));
    if (dva_module_entry(DVA_ABI_MAJOR, DVA_ABI_MINOR, &api) != DVA_STATUS_OK) {
        std::printf("never.partial: FAIL（dva_module_entry 失败）\n");
        return 1;
    }

    std::printf("=== 逐槽位输出原子性：%zu 个算子 ===\n", dva::ops_test::op_cases().size());
    for (const OpCase &c : dva::ops_test::op_cases()) {
        run_case(api, c);
    }

    if (g_failures == 0) {
        std::printf("\nnever.partial: PASS\n");
        return 0;
    }
    std::printf("\nnever.partial: FAIL (%d)\n", g_failures);
    return 1;
#endif
}
