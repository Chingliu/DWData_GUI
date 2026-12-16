// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// P5 统一容差（P5-DETAILED-DESIGN.md §11.4 的四类）。
//
// ============================ 改这个文件前先读 ============================
// 设计 §11.4 的原话是"写死在 tests/p5/tolerance.h，不允许各测试自己定"。
// REC-06 把这句话变成了一条门禁：**任何放宽都必须配 ADR 或 DEVIATIONS 条目**，
// 否则红。判据就是下面的 `kRevision`——改了任何数值就必须同时改它，而改了它
// 而仓库里没有对应的 ADR/偏离条目，门禁就能发现（见 P5-S0-09 / REC-06）。
//
// 为什么用"版本号 + 数值指纹"而不是直接比对文件哈希：文件哈希会把**注释改动**
// 也算成容差改动，于是改一句说明就得开 ADR，人就会开始绕过这个机制。
// 指纹只覆盖四个数值本身。
// ==========================================================================
#ifndef DVA_TESTS_P5_TOLERANCE_H_
#define DVA_TESTS_P5_TOLERANCE_H_

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

namespace p5 {
namespace tolerance {

// 容差版本。**改任何数值必须同时改这里**，并在 PR 里链到 ADR 或 DEVIATIONS 条目。
constexpr const char *kRevision = "tol-v1";

// 设计 §11.4 的四类容差，逐条对应，不增不减。
//
// 1) F64 逐元素（时域、频谱幅值）：|a-b| <= 1e-9 * max(1, |a|, |b|)
//    —— 相对 + 绝对混合。只用相对误差会在 a 或 b 接近 0 时炸掉（0 与 1e-30
//    的相对误差是 1），只用绝对误差会在幅值 1e6 时过松。max(1,...) 这一项
//    就是两者的接缝。
constexpr double kElementwiseRel = 1e-9;

// 2) 相位 / 角度：绝对误差 <= 1e-6 rad。
//    —— 不用相对误差：相位在 ±pi 附近跨零，相对误差无意义。
//    旧系统"度当弧度"的缺陷不靠容差兜，由 REC-03 单独断言。
constexpr double kPhaseAbsRad = 1e-6;

// 3) 特征标量：相对误差 <= 1e-6。
constexpr double kFeatureRel = 1e-6;

// 4) 整数索引 / 长度 / 采样率：精确相等，不设容差。
//    —— 采样率必须是 25600.0 而不是 25599 或 25600.0001。旧系统
//    `Convert.ToInt32(1/mean(dt))` 会得到偏差值，REC-03 断言的就是这一点。
//    （无对应常量：精确相等不需要容差参数，写一个常量反而会被人当"可以调"。）

// F64 逐元素比较。
inline bool elementwise_equal(double a, double b)
{
    const double scale = std::fmax(1.0, std::fmax(std::fabs(a), std::fabs(b)));
    return std::fabs(a - b) <= kElementwiseRel * scale;
}

// 相位比较（弧度，绝对误差）。先归一化到 [-pi, pi]，否则 +pi 与 -pi
// 会被判成差 2pi —— 这两个值是同一个相位。
inline bool phase_equal_rad(double a, double b)
{
    const double kPi = 3.14159265358979323846;
    double diff = std::fmod(a - b, 2.0 * kPi);
    if (diff > kPi) {
        diff -= 2.0 * kPi;
    } else if (diff < -kPi) {
        diff += 2.0 * kPi;
    }
    return std::fabs(diff) <= kPhaseAbsRad;
}

// 特征标量比较（相对误差）。两边都是 0 视为相等；只有一边是 0 时用绝对判据
// （相对误差在分母为 0 时无定义，直接用会得到 inf/nan 而"看起来通过"）。
inline bool feature_equal(double a, double b)
{
    if (a == 0.0 && b == 0.0) {
        return true;
    }
    if (a == 0.0 || b == 0.0) {
        return std::fabs(a - b) <= kFeatureRel;
    }
    const double scale = std::fmax(std::fabs(a), std::fabs(b));
    return std::fabs(a - b) <= kFeatureRel * scale;
}

// 整数索引 / 长度 / 采样率：精确相等。
inline bool exact_equal(std::int64_t a, std::int64_t b)
{
    return a == b;
}

// 采样率专用：按精确相等比较，但给出"差多少"的可读信息。
// 单独一个函数是因为采样率是最容易"差不多就行"的那个数——旧系统就是在这里
// 悄悄取整的（1/mean(dt) 取整）。
inline bool sample_rate_equal(double expected, double actual)
{
    return expected == actual;
}

// 容差指纹：`kRevision|1e-9|1e-6|1e-6`。
// 门禁用它检测"数值被改了但版本号没改"（改了版本号却没 ADR 是另一半）。
inline std::string fingerprint()
{
    char buffer[96];
    std::snprintf(buffer, sizeof(buffer), "%s|%.17g|%.17g|%.17g", kRevision, kElementwiseRel,
                  kPhaseAbsRad, kFeatureRel);
    return std::string(buffer);
}

// 自检：容差必须"该严的严、该松的松"。
//
// 这一条防的是最隐蔽的失效：把 kElementwiseRel 改成 1e-3 之后，所有 REC 仍然
// 全绿（因为差异被容差吃掉了），而没有任何测试会因此变红。自检用**设计文档
// 里写的边界行为**做断言——不是"跑一遍不崩"，是"边界两侧结论相反"。
inline bool selfcheck()
{
    // 相对 1e-12 的差异必须通过（远小于 1e-9）。
    if (!elementwise_equal(1.0, 1.0 + 1e-12)) {
        return false;
    }
    // 相对 1e-6 的差异必须不通过（远大于 1e-9）——这一条防"容差被放宽到 1e-6 量级"。
    if (elementwise_equal(1.0, 1.0 + 1e-6)) {
        return false;
    }
    // 幅值接近 0 时必须有绝对下限：0 与 1e-15 必须相等（否则 FFT 的零频分量
    // 会因为浮点噪声全红）。
    if (!elementwise_equal(0.0, 1e-15)) {
        return false;
    }
    // 相位跨越 ±pi 的两个值必须相等。
    if (!phase_equal_rad(3.14159265358979323846, -3.14159265358979323846)) {
        return false;
    }
    // 相位差 1e-3 rad 必须不通过。
    if (phase_equal_rad(0.0, 1e-3)) {
        return false;
    }
    // 特征标量：相对 1e-8 通过、1e-4 不通过。
    if (!feature_equal(1.0, 1.0 + 1e-8) || feature_equal(1.0, 1.0 + 1e-4)) {
        return false;
    }
    // 双边为 0 相等；单边为 0 且差异超限不相等。
    if (!feature_equal(0.0, 0.0) || feature_equal(0.0, 1e-3)) {
        return false;
    }
    // 采样率必须精确：25599 与 25600 不相等。
    if (sample_rate_equal(25600.0, 25599.0)) {
        return false;
    }
    return true;
}

} // namespace tolerance
} // namespace p5

#endif // DVA_TESTS_P5_TOLERANCE_H_
