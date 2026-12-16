// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// bridge：算子目录的加载与查询（P4-S2 / 设计 §4.3）。
//
// 为什么在 bridge：JSON 是插件那边的表示，OpSpecView 是领域语言；
// 翻译发生在 bridge，领域层与 json 层互不认识（分层没破）。
//
// 本类只做**结构**翻译（op_id / 参数名与必填性 / 输出个数）。
// 参数语义（域、单位、形状）由 engine.plan 与契约测试负责——静态检查器证不了语义（§17.3）。

#pragma once

#include "dva/application/ports/OpCatalog.h"
#include "dva/domain/AnalysisTask.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace dva {
namespace bridge {

class OpCatalog
{
public:
    /// 从目录 JSON 文本加载。失败返回 false 并填 error（中文，可直接上屏）。
    /// 同一个实例可重复调用 load（旧内容被替换）。
    bool load(std::string_view json_text, std::string *error);

    /// 查一个算子；找不到返回 nullptr。
    const domain::OpSpecView *find(std::string_view op_id) const;

    /// 目录里的算子个数。
    std::size_t size() const noexcept { return specs_.size(); }

    /// 全部算子（顺序与目录一致）。
    const std::vector<domain::OpSpecView> &specs() const noexcept { return specs_; }

    /// 某算子的**输出单位声明**（G12 的传输层，T-APP-011）。
    ///
    /// 顺序与 `outputs[]` 严格一致（**含**最后的 `diagnostics`），长度 ==
    /// `spec.output_count`——因为 M11 的 `expected_output_count` 也是这么数的，
    /// 两边错一格就会让 `unit_missing` 随机出现在某一路输出上。
    ///
    /// 找不到算子返回 nullptr。`diagnostics` 这类文本输出没有单位字段，
    /// 这里补成"声明为无量纲"（`unit == ""`、`unknown == false`），
    /// 而不是留一个空洞——空洞在 `apply_catalog_units()` 里等于"没声明"。
    const std::vector<application::OutputUnit> *output_units(std::string_view op_id) const;

private:
    std::vector<domain::OpSpecView> specs_;
    std::vector<std::vector<application::OutputUnit>> units_; ///< 与 specs_ 同序
};

} // namespace bridge
} // namespace dva
