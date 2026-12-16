// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 领域层：分析任务（P4 详细设计 §4.8，路线图 T-ANA-025，P3 的 T-DOM-001 移交项）。
//
// **AnalysisTask 不持有样本。** 与 TestRun 同一条硬规则：领域类型描述数据流，不装数据。
// 样本由 P5 读好后经 ABI 的 dva_value.data 传给插件；任务里只有"通道 + 范围"的引用。
// 测试用 100 点与 1000 万点各构造一次，断言 sizeof 相同（S1 的不变量 I-4）。
//
// 为什么参数是 map 而不是结构体：结构体会把"某个算子的参数集"固化进领域层，
// 加一个算子就要改领域层；map 的代价是运行期按名字查（µs 级），换来领域层对算子集封闭。

#pragma once

#include "dva/domain/TestRun.h"

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace dva {
namespace domain {

/// 参数值：只有三种载荷，与 ABI 的 dva_value 同构（不重新发明类型系统）。
struct ParamValue
{
    enum class Kind : std::uint8_t {
        f64,
        f64_vec,
        utf8,
    };

    Kind kind = Kind::f64;
    double scalar = 0.0;
    std::vector<double> vec;
    std::string text;

    static ParamValue make_f64(double value);
    static ParamValue make_vec(std::vector<double> values);
    static ParamValue make_text(std::string value);
};

/// 输入通道引用：通道 + 采样范围。**不含样本**。
struct ChannelRef
{
    ChannelId channel = 0;
    std::uint64_t start = 0; ///< 起始样本下标（含）
    std::uint64_t count = 0; ///< 0 表示"到通道末尾"
};

/// 目录里一个参数的最小视图（领域层只认这些；JSON 由 bridge 翻译成它）。
struct OpParamSpec
{
    std::string name;
    bool required = true;
};

/// 目录里一个算子的最小视图。领域层**不**认识 JSON、不认识 op 目录的文件格式。
struct OpSpecView
{
    std::string op_id;
    std::vector<OpParamSpec> params;
    std::uint32_t output_count = 0;
};

struct AnalysisTask
{
    std::string op_id; ///< 必须与 spec.op_id 一致
    std::string algorithm_version; ///< 由目录给出，调用方不得自填

    std::vector<ChannelRef> inputs; ///< 至少一个；全部属于同一 TestRun
    std::map<std::string, ParamValue, std::less<>> params; ///< 名字来自目录

    struct Expected
    {
        /// 调用方按目录推导出的期望（**不是** engine.plan 的结果，也不是执行结果）。
        /// 仅用于"调用方与目录不一致"时早失败。
        std::uint32_t output_count = 0;
        std::vector<std::uint64_t> elements; ///< 每输出期望元素数；0 = 未知，需 engine.plan
    } expected;

    struct Policy
    {
        std::uint32_t timeout_ms = 0; ///< 0 = 不设超时（由 P5 调度器决定）
        bool cancellable = true; ///< 用户是否可以取消
        std::uint32_t thread_budget = 0; ///< 0 = 由引擎决定
    } policy;
};

/// 校验四条不变量。返回空串表示通过；否则是**中文原因**（可直接上屏）。
///
/// I-1 输入通道必须属于同一 TestRun（本函数拿到的那一个）；
/// I-2 参数键 ⊆ 目录声明，且必填项齐全（拒绝时列出合法参数名）；
/// I-3 expected.output_count 若填写，必须与目录一致；
/// I-4 由测试保证（sizeof 与样本数无关），运行期无需检查。
std::string validate(const AnalysisTask &task, const TestRun &run, const OpSpecView &spec);

} // namespace domain
} // namespace dva
