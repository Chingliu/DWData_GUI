// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu

#include "dva/bridge/OpCatalog.h"

#include "dva/json/Json.h"

#include <string>
#include <utility>

namespace dva {
namespace bridge {

namespace {

/// 把 JSON 的 params 数组翻成领域视图。
void read_params(const json::Value &node, domain::OpSpecView *spec)
{
    for (std::size_t i = 0; i < node.size(); ++i) {
        const json::Value item = node.at(i);
        domain::OpParamSpec param;
        param.name = std::string(item.member("name").string());
        // required 缺省按 true 处理：宁可多要一个参数，也不要静默放过必填缺失。
        param.required = item.member("required").boolean(true);
        if (!param.name.empty()) {
            spec->params.push_back(std::move(param));
        }
    }
}

/// 把 JSON 的 outputs 数组翻成单位声明（G12 / T-APP-011 的传输层）。
///
/// 三种状态都保留：有单位 / 声明无量纲（`unit == ""`）/ 声明量纲未定
/// （`unit_unknown`，理由进 `note`）。**"压根没写" 也落成无量纲**——但那种
/// 目录在构建期就被 `check_op_catalog.py --only units` 判红了，走不到这里；
/// 运行期再猜一次"它可能忘了写"只会掩盖问题。
///
/// 长度必须等于 `outputs[]`（含 `diagnostics`），与 `spec.output_count` 对齐。
void read_output_units(const json::Value &node,
                       std::vector<std::vector<application::OutputUnit>> *all)
{
    std::vector<application::OutputUnit> units;
    for (std::size_t i = 0; i < node.size(); ++i) {
        const json::Value item = node.at(i);
        application::OutputUnit unit;
        unit.name = std::string(item.member("name").string());
        unit.unknown = item.member("unit_unknown").boolean(false);
        unit.unit = unit.unknown ? std::string() : std::string(item.member("unit").string());
        unit.note = std::string(item.member("unit_note").string());
        units.push_back(std::move(unit));
    }
    all->push_back(std::move(units));
}

} // namespace

bool OpCatalog::load(std::string_view json_text, std::string *error)
{
    specs_.clear();
    units_.clear();

    json::Document doc;
    json::ParseError parse_error;
    if (!doc.parse(json_text, &parse_error)) {
        if (error != nullptr) {
            *error = "算子目录解析失败：" + parse_error.message;
        }
        return false;
    }

    const json::Value root = doc.root();
    if (!root.is_object()) {
        if (error != nullptr) {
            *error = "算子目录顶层必须是对象";
        }
        return false;
    }
    if (root.member("schema_version").integer(0) != 1) {
        if (error != nullptr) {
            *error = "算子目录 schema_version 必须是 1";
        }
        return false;
    }

    const json::Value ops = root.member("ops");
    if (!ops.is_array() || ops.size() == 0) {
        if (error != nullptr) {
            *error = "算子目录的 ops 为空";
        }
        return false;
    }

    specs_.reserve(ops.size());
    units_.reserve(ops.size());
    for (std::size_t i = 0; i < ops.size(); ++i) {
        const json::Value item = ops.at(i);
        domain::OpSpecView spec;
        spec.op_id = std::string(item.member("op_id").string());
        if (spec.op_id.empty()) {
            if (error != nullptr) {
                *error = "算子目录第 " + std::to_string(i) + " 项缺 op_id";
            }
            specs_.clear();
            units_.clear();
            return false;
        }
        read_params(item.member("params"), &spec);
        const json::Value outputs = item.member("outputs");
        spec.output_count = static_cast<std::uint32_t>(outputs.is_array() ? outputs.size() : 0);
        read_output_units(outputs, &units_);
        specs_.push_back(std::move(spec));
    }
    return true;
}

const std::vector<application::OutputUnit> *OpCatalog::output_units(std::string_view op_id) const
{
    for (std::size_t i = 0; i < specs_.size(); ++i) {
        if (specs_[i].op_id == op_id) {
            return &units_[i];
        }
    }
    return nullptr;
}

const domain::OpSpecView *OpCatalog::find(std::string_view op_id) const
{
    for (const auto &spec : specs_) {
        if (spec.op_id == op_id) {
            return &spec;
        }
    }
    return nullptr;
}

} // namespace bridge
} // namespace dva
