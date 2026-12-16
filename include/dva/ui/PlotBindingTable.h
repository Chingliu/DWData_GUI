// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 绑定表的内存形态（P6-S2，设计 §5.2、ADR-0033）
//
// **为什么是结构体 + 解析器分离**：`ui` 层的 `may_include` 不含 `json`
// （`dependency-rules.json`），所以 `src/ui` 不能直接读 `ops/plot-bindings.json`。
// 解析在 `apps/`（app 层允许 json），本头只定义数据形态与查找。
//
// 这样分层的结果是：绑定表的**格式**变了只改解析器，**语义**变了才动这里。

#pragma once

#include "dva/domain/PlotSpec.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace dva {
namespace ui {

struct BindingClaim
{
    std::string output;
    /// 该输出在**目录输出顺序**里的下标，由解析器填（见文件头）。
    ///
    /// 为什么必须有它：`ResultAssembler` **从不写 `OutputDesc::output_id`**
    /// （`grep output_id src/application/ResultAssembler.cpp` 零命中），
    /// 所以按名字匹配在今天是不可能的。目录顺序 == 引擎返回顺序（M10 保序），
    /// 解析器把名字换成下标，Builder 只认下标——一处换算，不散在运行时。
    std::size_t output_index = static_cast<std::size_t>(-1);
    std::string role; ///< "x" / "y" / "x_axis_values" / "y_axis_values" / "marker"
    std::uint8_t panel = 0;
    /// `panel` 是否在 JSON 里**显式声明**（D1 的向后兼容全靠它）。
    ///
    /// - false = 这条 x claim 是"全面板默认"（今天的 20 页全走这条，行为与今天逐位相同）；
    /// - true  = 这条 x claim 只服务 `panel` 指的那一个面板（可重复出现，例如两根
    ///   rpm_track 横轴共用）。
    ///
    /// 只对 `role == "x"` 有意义；y claim 的 `panel` 始终是显式下标。
    bool panel_explicit = false;
    std::uint8_t y_axis = 0;
    std::string axis; ///< 轴 kind 名（仅 x / *_axis_values 有）
    std::string unit; ///< **期望值**，用于与 `OutputDesc.unit` 交叉校验
    std::string label;
    /// "rows" = 该输出是矩阵，**每行展开成一条序列 + 一个面板**（分解的 IMF）。
    /// 空 = 普通一维输出。
    std::string expand;
};

struct BindingMatrix
{
    bool present = false;
    std::string values;
    std::string rows;
    std::string cols;
    std::string row_axis; ///< "frequency" / "order" / "uniform_time"
    std::string col_axis;
};

struct PlotBinding
{
    std::string op_id;
    domain::PlotKind kind = domain::PlotKind::kOther;
    domain::RenderForm form = domain::RenderForm::kLine;
    std::vector<BindingClaim> claims;
    BindingMatrix matrix;
    domain::DisplayMode display = domain::DisplayMode::kMinMaxBucket;
    /// 空 = 一条 spec；"per_panel" = 每个面板各出一张（Q3：特征分析一次一项）。
    std::string spec_split;
    /// 该算子**全部输出**的名字→目录下标。`matrix.values/rows/cols` 不是 claim
    /// （它们是矩阵字段），所以查不到 claim 时必须走这张表。
    std::map<std::string, std::size_t> output_index;
    std::vector<std::string> ignore;
};

class PlotBindingTable
{
public:
    std::vector<PlotBinding> bindings;

    const PlotBinding *find(const std::string &op_id) const
    {
        for (const PlotBinding &b : bindings) {
            if (b.op_id == op_id) {
                return &b;
            }
        }
        return nullptr;
    }

    /// 按 claim 找某个输出的绑定。
    const BindingClaim *claim_for(const PlotBinding &binding, const std::string &output) const
    {
        for (const BindingClaim &c : binding.claims) {
            if (c.output == output) {
                return &c;
            }
        }
        return nullptr;
    }
};

} // namespace ui
} // namespace dva
