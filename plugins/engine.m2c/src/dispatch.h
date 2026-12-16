// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
#pragma once

#include "dva/abi/dva_abi.h"
#include "diagnostics.h"

#include <cstdint>
#include <string>
#include <vector>
#include <string_view>

namespace dva {
namespace engine {

/// 写失败诊断并返回状态码。诊断是 best-effort：截断但不改变主状态码（ABI-SPEC §5.4）。
uint32_t fail(uint32_t status, char *error, std::uint64_t capacity, std::uint64_t *required,
              const char *message);

/// 读一个必填的 f64 标量；缺参或元数据不自洽返回 false（诊断由调用方写）。
///
/// 契约（ABI-SPEC §5.2）：`type` 必须是 F64、`byte_size` 必须正好 8、
/// `element_count` 必须正好 1。三项任一不符都拒绝——只查 `byte_size` 会放过
/// "声明 100 个元素但只给 8 字节"这种自相矛盾的描述符。
bool read_f64(const dva_value *inputs, std::uint32_t count, const char *name, double *out);

/// 读一个必填的 f64 向量。
///
/// 契约（ABI-SPEC §5.1/§5.2）：`type` 必须是 F64；`byte_size` 必须是
/// `sizeof(double)` 的整倍数；`byte_size / sizeof(double)` 必须等于 `element_count`
/// （否则下游按 element_count 遍历就是**越界读**）；`element_count * sizeof(double)`
/// 不得溢出。长度 0 视为非法（"必填向量"不该是空的）。
///
/// 别名检查不在这里做：`read_vec` 看不到 outputs。入口处统一由
/// `check_no_alias()` 做一次（ABI-SPEC §5.1"输入与输出不得重叠"）。
bool read_vec(const dva_value *inputs, std::uint32_t count, const char *name, const double **data,
              std::uint64_t *elements);

/// 输入与输出是否重叠（ABI-SPEC §5.1）。重叠是未定义行为，插件必须主动拒绝，
/// 而不是写坏调用方的数据。返回 true 表示**存在**重叠（调用方应报 INVALID_ARGUMENT）。
///
/// 放在入口处统一做而不是每个 op 各做一次：26 个 op 各写一遍必然有漏的，
/// 而漏掉的那个就是"输入被自己的输出覆盖、结果错但不报错"。
bool inputs_alias_outputs(const dva_value *inputs, std::uint32_t input_count,
                          const dva_value *outputs, std::uint32_t output_count);

/// 输出提交批次（ABI-SPEC §5.5 / 设计 §7.6.1）。
///
/// **为什么需要它**：P4 之前 26 个 op 各自 `write_vec` 顺序写，第 2 个槽位不够时
/// 第 1 个已经写进去了——调用方收到 `BUFFER_TOO_SMALL` 却看到"半个结果"。
/// ABI-SPEC §5.4 明文禁止这种"部分写入 + 返回失败"的未声明中间态。
///
/// 用法固定三步：
/// ```
/// OutputBatch batch(outputs, 数据输出个数);   // 不含 diagnostics
/// batch.add_vec(...); batch.add_f64(...);      // 只登记，不碰调用方缓冲
/// status = batch.commit(error, cap, required); // 全量预检 → 统一提交
/// ```
///
/// **为什么不用 `dva::abi::precheck_outputs()`**：它要求 `outputs[i].type` 与期望类型
/// 严格相等，而当前**没有任何调用方填对这个字段**——`PluginHost` 恒填 F64（
/// `src/bridge/PluginHost.cpp:1406`）、`tests/engine_meta.cpp` 恒填 UTF8。
/// 直接启用会让每一次真实调用都变成 `INVALID_VALUE`。提交阶段仍然复用
/// `dva::abi::commit_outputs()`（"怎么提交"只有一份实现），只有预检里的
/// type 一项被有意跳过。启用条件与后续动作登记在 `DEVIATIONS.md` DEV-009。
class OutputBatch
{
public:
    OutputBatch(dva_value *outputs, std::uint32_t count);

    /// 登记一个 f64 向量输出。登记数超过 `count` 时由 `precheck()`/`commit()`
    /// 报 INTERNAL_ERROR（插件缺陷）——登记阶段不返回值，因为"多登记一个"只可能
    /// 是代码写错，不可能由输入触发，没必要让 26 个调用点各判一次。
    void add_vec(const double *data, std::uint64_t elements);
    /// 登记一个 f64 标量输出（值被拷进批次，调用方不必保活）。
    void add_f64(double value);
    /// 登记一个 UTF8 输出。
    void add_text(const char *text, std::uint64_t length);
    /// 登记矩阵：扁平 F64 + 紧跟 `_rows` / `_cols` 两个标量（§5.5.1 规则 1）。
    void add_matrix(const double *flat, std::uint64_t elements, std::uint64_t rows,
                    std::uint64_t cols);

    /// 只做全量预检，不写 payload。用于"必须先确认输出装得下、再改插件状态"的场景
    /// （`engine.configure` 就是：容量不够时后端不得已经被切走）。
    std::uint32_t precheck(char *error, std::uint64_t capacity, std::uint64_t *required);

    /// 预检 + 提交。预检失败时 payload 一个字节都不写。
    std::uint32_t commit(char *error, std::uint64_t capacity, std::uint64_t *required);

    /// 已登记的输出个数。
    std::uint32_t size() const { return static_cast<std::uint32_t>(entries_.size()); }

private:
    struct Entry
    {
        std::uint32_t type = DVA_VALUE_F64;
        std::uint64_t bytes = 0;
        std::uint64_t elements = 0;
        const void *source = nullptr; ///< nullptr 且 bytes==8 时取 scalar
        double scalar = 0.0;
    };

    dva_value *outputs_;
    std::uint32_t count_;
    bool overflow_ = false;
    std::vector<Entry> entries_;
};

/// 读 data / fs / n 三件套（n 可选，<=0 或缺失表示取 data 长度；超过实际长度**拒绝**）。
/// 输出用 std::vector<double>* 而不是 m2c::Vec：dispatch 层不 include m2c 的类型，
/// 而 m2c::Vec 就是 std::vector<double>（同一类型，直接传得进去）。
bool read_data_fs_n(const dva_value *inputs, std::uint32_t input_count,
                    std::vector<double> *data, double *fs, double *n);

/// 收尾：填记账（耗时、规模、参数哈希）并写进 out（设计 §7.7）。
std::uint32_t finish_call(Diagnostics &diag, const Timer &timer, std::uint64_t input_samples,
                          std::uint64_t output_elements, const dva_value *inputs,
                          std::uint32_t input_count, dva_value *out);

/// engine.plan 用到的、影响形状的那几个参数（其余参数与形状无关）。
struct PlanParams
{
    double n = 0.0;
    double threshold = 0.0;
    double k = 0.0;
    double l = 0.0;
    bool has_n = false;
};

/// 形状预演：返回该 op 的输出容量描述（JSON 文本）。目录里没有的 op 返回空串。
/// 描述**由嵌入的目录生成**（name/kind/shape_class），只有 rows/cols/elements 来自规则。
std::string plan_json(std::string_view op_id, const PlanParams &params);

/// 内嵌目录是否可解析。`plan_json` 返回空串有两种原因，调用方必须能分开报：
/// 目录坏了是插件缺陷（INTERNAL_ERROR），op 不存在是正常输入（UNSUPPORTED）。
bool plan_catalog_ready();

} // namespace engine
} // namespace dva
