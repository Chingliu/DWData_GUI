// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 多输出算子的"全量预检 + 提交"助手（C++ only，不属于 C ABI）。
//
// 为什么需要它：GATE-0D 的原始缺陷是只校验 out[0] 的容量，随后对 3 个输出逐个
// memcpy——第 2/3 个缓冲区偏小时直接越界写。这类 bug 的共同点是"先写后验"，
// 所以修复不能靠在每个算子手写 if，而要把"先全量验、再统一写"变成唯一路径：
// 算子只能通过 precheck_outputs() 之后才拿到写权限，跳过它就得显式解释。
#pragma once

#include "dva_abi.h"

#include <cstring>

namespace dva {
namespace abi {

/// 单个输出的期望形状。bytes/elements 由算子在**计算完成后**填入。
struct output_req {
    uint32_t type;
    uint64_t bytes;
    uint64_t elements;
};

/// 全量预检：所有输出必须结构合法、类型匹配、容量足够。
///
/// 返回值语义（ABI-SPEC §5.5）：
/// - OK：全部通过，调用方可以开始写 payload；
/// - BUFFER_TOO_SMALL：至少一个容量不足。**已把所有**输出的 byte_size /
///   element_count 回填为所需值，且**没有写入任何 payload**；
/// - INVALID_VALUE：某个输出的 header 非法（struct_size 过小、reserved 非 0、
///   类型不匹配、需要写数据但 data 为空）。此时同样不写 payload，也不回填长度。
inline uint32_t precheck_outputs(dva_value* outputs, uint32_t count,
                                 const output_req* reqs) noexcept {
    if (outputs == nullptr || reqs == nullptr || count == 0u) {
        return DVA_STATUS_INVALID_ARGUMENT;
    }

    // 第一遍：结构合法性。任何一项不合法就整体拒绝——不允许"先写前两个"。
    for (uint32_t i = 0; i < count; ++i) {
        const dva_value* v = &outputs[i];
        if (v->struct_size < sizeof(dva_value) || v->reserved != 0u) {
            return DVA_STATUS_INVALID_VALUE;
        }
        if (v->type != reqs[i].type) {
            return DVA_STATUS_INVALID_VALUE;
        }
        if (reqs[i].bytes > 0u && v->data == nullptr) {
            return DVA_STATUS_INVALID_VALUE;
        }
    }

    // 第二遍：容量。任一不足则回填**全部**所需长度（调用方据此一次扩容到位），
    // 然后返回，payload 一个字节都不动。
    bool too_small = false;
    for (uint32_t i = 0; i < count; ++i) {
        if (outputs[i].byte_capacity < reqs[i].bytes) {
            too_small = true;
        }
    }
    if (too_small) {
        for (uint32_t i = 0; i < count; ++i) {
            outputs[i].byte_size = reqs[i].bytes;
            outputs[i].element_count = reqs[i].elements;
        }
        return DVA_STATUS_BUFFER_TOO_SMALL;
    }
    return DVA_STATUS_OK;
}

/// 预检通过后提交：逐输出 memcpy 并回填长度。
/// 前置条件：precheck_outputs() 返回了 OK。sources[i] 非空当且仅当 reqs[i].bytes > 0。
inline void commit_outputs(dva_value* outputs, uint32_t count, const output_req* reqs,
                           const void* const* sources) noexcept {
    for (uint32_t i = 0; i < count; ++i) {
        if (reqs[i].bytes > 0u) {
            std::memcpy(outputs[i].data, sources[i], static_cast<size_t>(reqs[i].bytes));
        }
        outputs[i].byte_size = reqs[i].bytes;
        outputs[i].element_count = reqs[i].elements;
    }
}

/// 两段内存是否重叠（含端点相接的边界情形）。
/// 用途：输入输出别名是未定义行为，插件应主动拒绝而不是写坏调用方的数据。
inline bool ranges_overlap(const void* a, uint64_t a_bytes, const void* b,
                           uint64_t b_bytes) noexcept {
    if (a == nullptr || b == nullptr || a_bytes == 0u || b_bytes == 0u) {
        return false;
    }
    const auto a0 = reinterpret_cast<uintptr_t>(a);
    const auto b0 = reinterpret_cast<uintptr_t>(b);
    return a0 < b0 + b_bytes && b0 < a0 + a_bytes;
}

}  // namespace abi
}  // namespace dva
