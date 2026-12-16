// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 通道分类的单元测试（P3-S5 的 L3 层）
//
// 为什么需要它：契约 §10 要求把 `native_channel_count - supported` 的差值按
// **五类**点名，而两个真实样本里一个不支持通道都没有（4 通道全是数值型、
// 338 通道全是 dtSingle/dtByte）。也就是说 L4 上这条路径**永远走不到**，
// 只有靠这个单测才能证伪分类函数本身。
//
// 不依赖 SDK：classify.h 是纯函数，入参用 int 而不是 enum DWDataType。

#include "../src/classify.h"

#include <cstdio>
#include <string>

namespace {

int failures = 0;

void check(bool ok, const char *what)
{
    if (!ok)
    {
        std::printf("[FAIL] %s\n", what);
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

using dva::io_dxd::channel_traits;
using dva::io_dxd::classify;
using dva::io_dxd::unsupported;
using dva::io_dxd::unsupported_field;
using dva::io_dxd::unsupported_summary;

channel_traits traits(int array_size, int data_type, int ch_type, bool known = true)
{
    channel_traits t;
    t.array_size = array_size;
    t.data_type = data_type;
    t.ch_type = ch_type;
    t.kind_known = known;
    return t;
}

} // namespace

int main()
{
    // ---- 可读的：全部数值类型（dtByte..dtLongword）----
    check(classify(traits(1, 0, 0)) == unsupported::none, "classify：dtByte + SYNC 可读");
    check(classify(traits(1, 0, 1)) == unsupported::none, "classify：dtByte + ASYNC 可读（转速通道）");
    check(classify(traits(1, 4, 0)) == unsupported::none, "classify：dtInteger 可读");
    check(classify(traits(1, 5, 1)) == unsupported::none, "classify：dtSingle 可读（338 通道样本）");
    check(classify(traits(1, 7, 0)) == unsupported::none, "classify：dtDouble 可读");
    check(classify(traits(1, 2, 2)) == unsupported::none, "classify：SV（标量）可读");

    // ---- 五类不支持的 ----
    check(classify(traits(3, 7, 0)) == unsupported::array, "classify：array_size=3 → array");
    check(classify(traits(1, 11, 0)) == unsupported::text, "classify：dtText → text");
    check(classify(traits(1, 9, 0)) == unsupported::complex, "classify：dtComplexSingle → complex");
    check(classify(traits(1, 10, 0)) == unsupported::complex, "classify：dtComplexDouble → complex");
    check(classify(traits(1, 12, 0)) == unsupported::binary, "classify：dtBinary → binary");
    check(classify(traits(1, 13, 0)) == unsupported::binary, "classify：dtCANPortData → binary");
    check(classify(traits(1, 14, 0)) == unsupported::binary, "classify：dtCANFDPortData → binary");
    check(classify(traits(1, 18, 0)) == unsupported::binary, "classify：dtBytes64 → binary");
    check(classify(traits(1, 5, 3, false)) == unsupported::unknown_kind,
          "classify：CH_TYPE=3（未知）→ unknown_kind");

    // ---- 优先级：数组 > 类型 > 未知 kind ----
    check(classify(traits(2, 11, 0)) == unsupported::array,
          "classify：数组 + 文本 → 先报数组（用户先看到的是\"多值\"）");
    check(classify(traits(1, 11, 5, false)) == unsupported::text,
          "classify：文本 + 未知 kind → 先报文本（类型是更具体的原因）");

    // ---- 字段名与汇总 ----
    check(std::string(unsupported_field(unsupported::array)) == "unsupported.array_channel",
          "field：array 的字段名");
    check(std::string(unsupported_field(unsupported::unknown_kind)) == "unsupported.unknown_kind",
          "field：unknown_kind 的字段名");

    {
        unsupported_summary sum;
        check(sum.total() == 0 && sum.text().empty(), "summary：空时 total=0 且文本为空");
        sum.add(unsupported::array, 12);
        sum.add(unsupported::array, 13);
        sum.add(unsupported::complex, 20);
        check(sum.total() == 3, "summary：total = 五类之和");
        const std::string t = sum.text();
        check(t.find("另有 3 个通道未列出") != std::string::npos, "summary：文本点名总数");
        check(t.find("unsupported.array_channel=2") != std::string::npos, "summary：文本点名数组通道数");
        check(t.find("原生索引 12,13") != std::string::npos, "summary：文本点名原生索引");
        check(t.find("unsupported.complex_channel=1") != std::string::npos, "summary：文本点名复数通道");
    }
    {
        // 索引截断：超过 8 个只列前 8 个并加省略号，避免诊断串无限长
        unsupported_summary sum;
        for (int i = 0; i < 20; ++i)
        {
            sum.add(unsupported::text, i);
        }
        check(sum.total() == 20, "summary：20 个文本通道 total=20");
        check(sum.text().find(",…") != std::string::npos, "summary：超过 8 个索引时省略");
    }

    if (failures == 0)
    {
        std::printf("\nCLASSIFY_TEST_PASSED\n");
        return 0;
    }
    std::printf("\nCLASSIFY_TEST_FAILED: %d\n", failures);
    return 1;
}
