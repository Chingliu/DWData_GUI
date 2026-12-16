// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 统一容差（P5-S0-09，对应 P5 详细设计 §11.4 的四类 + REC-06）
//
// 这组用例存在的理由只有一个：**容差被悄悄放宽时，所有对账仍然会全绿**。
// 把 kElementwiseRel 从 1e-9 改成 1e-3，REC-01…REC-05 一条都不会红——因为差异
// 被容差吃掉了。所以容差必须有"边界两侧结论相反"的断言，而不是"跑一遍不崩"。
//
// DVA_MUTATION: 把 tolerance.h 的 `kElementwiseRel = 1e-9` 改成 `1e-3`
// → 用例「1e-6 的相对差异必须不通过」变红；改成 `1e-12` → 「1e-12 必须通过」变红。

#include "p5/tolerance.h"

#include "evidence.h"
#include <cstdio>
#include <string>

namespace {

using namespace p5::tolerance;

int failures = 0;

/// §11.7 证据：`main` 返回时落 `run.json`。`DVA_TEST_ID` 由 CMake 按 target
/// 注入（`dva_p5_x` → `p5.x`），与本用例的 ctest 名是同一个字符串。
dva::test::Evidence evidence(DVA_TEST_ID);

void check(bool ok, const char *what)
{
    // 断言计数必须进证据：run.json 的 assertions 字段原先恒为 0，
    // 读者会以为"一条断言都没做"（N-03/A-1 要抓的正是这个形态）。
    evidence.add_assertions(1);
    if (!ok) {
        std::printf("[FAIL] %s\n", what);
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

} // namespace

int main()
{
    // ---- 1. 自检（容差实现内部的边界行为）--------------------------------
    check(selfcheck(), "tolerance::selfcheck() 通过");

    // ---- 2. F64 逐元素：相对 1e-9 ----------------------------------------
    // 两侧都要测：太松（1e-6 通过）和太紧（1e-12 不通过）都是缺陷。
    check(elementwise_equal(1.0, 1.0 + 1e-12), "1e-12 相对差异通过");
    check(!elementwise_equal(1.0, 1.0 + 1e-6), "1e-6 相对差异不通过");
    // 大数：1e6 时 1e-9 相对 = 1e-3 绝对，必须仍然通过（不是绝对容差）。
    // 这里刻意用 1e-4 而不是 1e-3：1e-3 正好落在容差边界上，而 1e6 量级的
    // ULP 约 2.3e-10，`1e6 + 1e-3` 的**表示误差**就有 4.7e-11 量级，
    // 会让一个"理论上刚好通过"的断言随机变红。边界值不适合做通过性断言，
    // 只适合做拒绝性断言（下面那条 1.0 就是）。
    check(elementwise_equal(1e6, 1e6 + 1e-4), "1e6 幅值下 1e-4 绝对差异通过");
    check(!elementwise_equal(1e6, 1e6 + 1.0), "1e6 幅值下 1.0 绝对差异不通过");
    // 接缝：接近 0 时靠 max(1,...) 的绝对下限，否则 FFT 零频分量的浮点噪声会全红
    check(elementwise_equal(0.0, 1e-15), "0 与 1e-15 通过（绝对下限生效）");
    check(!elementwise_equal(0.0, 1e-6), "0 与 1e-6 不通过（下限不是无限松）");

    // ---- 3. 相位：绝对 1e-6 rad ------------------------------------------
    const double kPi = 3.14159265358979323846;
    check(phase_equal_rad(kPi, -kPi), "+pi 与 -pi 视为同一相位");
    check(phase_equal_rad(0.0, 1e-7), "1e-7 rad 通过");
    check(!phase_equal_rad(0.0, 1e-3), "1e-3 rad 不通过");

    // ---- 4. 特征标量：相对 1e-6 ------------------------------------------
    check(feature_equal(1.0, 1.0 + 1e-8), "特征相对 1e-8 通过");
    check(!feature_equal(1.0, 1.0 + 1e-4), "特征相对 1e-4 不通过");
    check(feature_equal(0.0, 0.0), "双 0 相等");
    check(!feature_equal(0.0, 1e-3), "单边 0 且差异超限不相等");
    // 负值：相对误差用 |a|、|b|，不能因符号而通过
    check(!feature_equal(-1.0, 1.0), "-1 与 1 不相等");
    check(feature_equal(-1.0, -1.0 - 1e-8), "负值相对 1e-8 通过");

    // ---- 5. 整数/采样率：精确 ---------------------------------------------
    check(exact_equal(7680000, 7680000), "长度精确相等");
    check(!exact_equal(7680000, 7679999), "长度差 1 不相等");
    // REC-03 的靶子：旧系统 1/mean(dt) 取整会得到 25599 这类值
    check(sample_rate_equal(25600.0, 25600.0), "采样率 25600 精确相等");
    check(!sample_rate_equal(25600.0, 25599.0), "采样率 25599 不通过");
    check(!sample_rate_equal(25600.0, 25600.0001), "采样率 25600.0001 不通过（无容差）");

    // ---- 6. 版本与指纹（REC-06 的机器钩子）--------------------------------
    {
        const std::string fp = fingerprint();
        check(std::string(kRevision) == "tol-v1", "容差版本是 tol-v1");
        check(fp.find("tol-v1|") == 0, "指纹以版本号开头");
        // 指纹必须含 4 段（版本 + 3 个数值），否则"改了数值但版本没改"检测不到。
        // **不比对字面量**：`%.17g` 打印 1e-6 得到的是 9.9999999999999995e-07，
        // 拿 "1e-06" 去查会永远失败——第一版就这么错了，自测当场抓到。
        // 数值本身用相等比较，格式用段数校验，两件事分开验。
        int bars = 0;
        for (char ch : fp) {
            if (ch == '|') {
                ++bars;
            }
        }
        check(bars == 3, "指纹含 4 段（3 个分隔符）");
        check(kElementwiseRel == 1e-9, "逐元素容差数值 == 1e-9");
        check(kPhaseAbsRad == 1e-6, "相位容差数值 == 1e-6");
        check(kFeatureRel == 1e-6, "特征容差数值 == 1e-6");
        std::printf("[INFO] tolerance fingerprint = %s\n", fp.c_str());
    }

    evidence.set_failures(failures);
    if (failures == 0) {
        std::printf("\nP5_TOLERANCE_PASSED\n");
        return 0;
    }
    std::printf("\nP5_TOLERANCE_FAILED: %d\n", failures);
    return 1;
}
