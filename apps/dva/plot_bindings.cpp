// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu

#include "plot_bindings.h"

#include "dva/json/Json.h"

#include <cstddef>
#include <map>
#include <vector>

namespace dva {
namespace app {

namespace {

domain::PlotKind kind_from_name(const std::string &name)
{
    static const std::map<std::string, domain::PlotKind> table = {
        { "kTimeSeries", domain::PlotKind::kTimeSeries },
        { "kBode", domain::PlotKind::kBode },
        { "kEnvelope", domain::PlotKind::kEnvelope },
        { "kOrderSpectrum", domain::PlotKind::kOrderSpectrum },
        { "kOrderTrack", domain::PlotKind::kOrderTrack },
        { "kOrderRpm", domain::PlotKind::kOrderRpm },
        { "kFreqRpm", domain::PlotKind::kFreqRpm },
        { "kFreqTime", domain::PlotKind::kFreqTime },
        { "kWaterfall", domain::PlotKind::kWaterfall },
        { "kPolar", domain::PlotKind::kPolar },
        { "kOrbit", domain::PlotKind::kOrbit },
        { "kDecomposition", domain::PlotKind::kDecomposition },
        { "kMorphology", domain::PlotKind::kMorphology },
        { "kLttb", domain::PlotKind::kLttb },
        { "kFeature", domain::PlotKind::kFeature },
        { "kTrend", domain::PlotKind::kTrend },
    };
    const auto it = table.find(name);
    return it == table.end() ? domain::PlotKind::kOther : it->second;
}

domain::RenderForm form_from_name(const std::string &name)
{
    if (name == "kMultiPanelLine") {
        return domain::RenderForm::kMultiPanelLine;
    }
    if (name == "kHeatmap") {
        return domain::RenderForm::kHeatmap;
    }
    if (name == "kPolar") {
        return domain::RenderForm::kPolar;
    }
    if (name == "kParametric") {
        return domain::RenderForm::kParametric;
    }
    if (name == "kBar") {
        return domain::RenderForm::kBar;
    }
    return domain::RenderForm::kLine;
}

domain::DisplayMode display_from_name(const std::string &name)
{
    if (name == "kMinMaxBucket") {
        return domain::DisplayMode::kMinMaxBucket;
    }
    if (name == "kLttb") {
        return domain::DisplayMode::kLttb;
    }
    if (name == "kStride") {
        return domain::DisplayMode::kStride;
    }
    return domain::DisplayMode::kFull;
}

} // namespace

bool load_bindings(std::string_view bindings_json, std::string_view catalog_json,
                   ui::PlotBindingTable *out, std::string *err)
{
    if (out == nullptr) {
        if (err != nullptr) {
            *err = "输出为空";
        }
        return false;
    }
    out->bindings.clear();

    json::Document cat;
    json::ParseError pe;
    if (!cat.parse(catalog_json, &pe)) {
        if (err != nullptr) {
            *err = "catalog 解析失败：" + pe.message;
        }
        return false;
    }
    // 目录顺序 → 输出名列表；同时建 (op_id, 输出名) → 下标。
    std::map<std::string, std::map<std::string, std::size_t>> index;
    const json::Value cat_ops = cat.root().member("ops");
    for (std::size_t i = 0; i < cat_ops.size(); ++i) {
        const json::Value op = cat_ops.at(i);
        const std::string op_id(op.member("op_id").string());
        const json::Value outs = op.member("outputs");
        for (std::size_t k = 0; k < outs.size(); ++k) {
            index[op_id][std::string(outs.at(k).member("name").string())] = k;
        }
    }

    json::Document doc;
    if (!doc.parse(bindings_json, &pe)) {
        if (err != nullptr) {
            *err = "plot-bindings 解析失败：" + pe.message;
        }
        return false;
    }
    const json::Value arr = doc.root().member("bindings");
    if (!arr.is_array()) {
        if (err != nullptr) {
            *err = "plot-bindings 缺 bindings 数组";
        }
        return false;
    }

    for (std::size_t i = 0; i < arr.size(); ++i) {
        const json::Value b = arr.at(i);
        ui::PlotBinding binding;
        binding.op_id = std::string(b.member("op_id").string());
        binding.kind = kind_from_name(std::string(b.member("plot_kind").string()));
        binding.form = form_from_name(std::string(b.member("render_form").string()));
        binding.spec_split = std::string(b.member("spec_split").string());
        binding.display =
                display_from_name(std::string(b.member("display").member("mode").string()));

        const auto op_it0 = index.find(binding.op_id);
        if (op_it0 != index.end()) {
            binding.output_index = op_it0->second;
        }

        const json::Value claims = b.member("claims");
        for (std::size_t k = 0; k < claims.size(); ++k) {
            const json::Value c = claims.at(k);
            ui::BindingClaim claim;
            claim.output = std::string(c.member("output").string());
            claim.role = std::string(c.member("role").string());
            claim.panel = static_cast<std::uint8_t>(c.member("panel").number(0));
            // D1：显式声明 panel 的 x claim 只服务该面板（可重复）；没写的仍是
            // "全面板默认"。只在 role=="x" 上读——y claim 的 panel 永远是下标。
            claim.panel_explicit =
                    (c.member("role").string() == std::string("x")) && c.has("panel");
            claim.y_axis = static_cast<std::uint8_t>(c.member("y_axis").number(0));
            claim.axis = std::string(c.member("axis").string());
            claim.unit = std::string(c.member("unit").string());
            claim.label = std::string(c.member("label").string());
            claim.expand = std::string(c.member("expand").string());

            const auto op_it = index.find(binding.op_id);
            if (op_it != index.end()) {
                const auto out_it = op_it->second.find(claim.output);
                if (out_it != op_it->second.end()) {
                    claim.output_index = out_it->second;
                }
            }
            if (claim.output_index == static_cast<std::size_t>(-1) && err != nullptr) {
                *err = "绑定表里的输出不存在于目录：" + binding.op_id + "/" + claim.output;
                return false;
            }
            binding.claims.push_back(claim);
        }

        const json::Value m = b.member("matrix");
        if (m.is_object()) {
            binding.matrix.present = true;
            binding.matrix.values = std::string(m.member("values").string());
            binding.matrix.rows = std::string(m.member("rows").string());
            binding.matrix.cols = std::string(m.member("cols").string());
            binding.matrix.row_axis = std::string(m.member("row_axis").string());
            binding.matrix.col_axis = std::string(m.member("col_axis").string());
        }

        const json::Value ign = b.member("ignore");
        for (std::size_t k = 0; k < ign.size(); ++k) {
            binding.ignore.push_back(std::string(ign.at(k).string()));
        }

        out->bindings.push_back(std::move(binding));
    }
    return true;
}

} // namespace app
} // namespace dva
