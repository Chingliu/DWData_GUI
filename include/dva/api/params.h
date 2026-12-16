// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 算子参数名常量（设计 §4.6.2 的「命名参数 + 编译期常量头」）。
// 为什么手写而不是生成：生成器会让「改了 JSON 就以为生效」，掩盖「实现还没改」。
// 与 ops/catalog.json 的一致性由 tools/check_op_catalog.py 双向校验（名字多一个少一个都红）。
#pragma once

namespace dva {
namespace api {
namespace params {

inline constexpr const char *kData = "data";
inline constexpr const char *kFs = "fs";
inline constexpr const char *kN = "n";
inline constexpr const char *kRpm = "rpm";
inline constexpr const char *kSpeed = "speed";
inline constexpr const char *kFsSpeed = "fs_speed";
inline constexpr const char *kSelectFs = "select_fs";
inline constexpr const char *kX = "x";
inline constexpr const char *kY = "y";
inline constexpr const char *kOTarget = "o_target";
inline constexpr const char *kSeLength = "se_length";
inline constexpr const char *kNumIterations = "num_iterations";
inline constexpr const char *kThreshold = "threshold";
inline constexpr const char *kL = "l";
inline constexpr const char *kFeatureId = "feature_id";
inline constexpr const char *kImfIndex = "imf_index";
inline constexpr const char *kNstd = "nstd";
inline constexpr const char *kNr = "nr";
inline constexpr const char *kMaxIter = "max_iter";
inline constexpr const char *kAlpha = "alpha";
inline constexpr const char *kK = "k";
inline constexpr const char *kR1 = "r1";
inline constexpr const char *kZ1 = "z1";
inline constexpr const char *kZ2 = "z2";
inline constexpr const char *kD = "d";
inline constexpr const char *kDd = "dd";
inline constexpr const char *kAngle = "angle";
inline constexpr const char *kAngleUnit = "angle_unit";
inline constexpr const char *kZr = "zr";
inline constexpr const char *kZs = "zs";
inline constexpr const char *kZp = "zp";
inline constexpr const char *kI = "i";
inline constexpr const char *kFeature = "feature";
inline constexpr const char *kOpId = "op_id";
inline constexpr const char *kParams = "params";
inline constexpr const char *kFftBackend = "fft_backend";

} // namespace params
} // namespace api
} // namespace dva
