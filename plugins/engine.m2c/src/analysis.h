// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// P4-S3 的后半段算子：时频 5 个、阶次跟踪、形态学滤波、特征、分解 6 个、趋势 1 个。
// 与 module_entry.cpp 的分工：那里放引擎元 op 与 S2/S3 前段的 10 个算子，
// 这里放"接 m2c 时参数最多、输出最多"的那批——一个文件一个主题，不按提交顺序堆。
//
// 覆盖规格：REQ-ANA-002（时频）REQ-ANA-003（变转速）REQ-ANA-004（分解）
//           REQ-ANA-005（滤波与降采样）REQ-ANA-006（特征）REQ-ANA-007（齿轮）

#pragma once

#include "dva/abi/dva_abi.h"

#include <cstdint>

namespace dva {
namespace engine {

#if DVA_ENGINE_WITH_M2C

#define DVA_DECLARE_OP(name)                                                                    \
    std::uint32_t name(const dva_value *inputs, std::uint32_t input_count, dva_value *outputs,   \
                       std::uint32_t output_count, char *error, std::uint64_t error_capacity,    \
                       std::uint64_t *error_required)

DVA_DECLARE_OP(do_timefreq_order_rpm);
DVA_DECLARE_OP(do_timefreq_order_rpm_variable);
DVA_DECLARE_OP(do_timefreq_freq_rpm);
DVA_DECLARE_OP(do_timefreq_freq_rpm_variable);
DVA_DECLARE_OP(do_timefreq_freq_time);
DVA_DECLARE_OP(do_order_track);
DVA_DECLARE_OP(do_morphology);
DVA_DECLARE_OP(do_feature_analysis);
DVA_DECLARE_OP(do_emd_all);
DVA_DECLARE_OP(do_emd_selected);
DVA_DECLARE_OP(do_eemd_all);
DVA_DECLARE_OP(do_eemd_selected);
DVA_DECLARE_OP(do_vmd_all);
DVA_DECLARE_OP(do_vmd_selected);
DVA_DECLARE_OP(do_trend_svm);

#undef DVA_DECLARE_OP

#endif // DVA_ENGINE_WITH_M2C

} // namespace engine
} // namespace dva
