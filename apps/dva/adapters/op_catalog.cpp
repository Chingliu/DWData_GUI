// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `OpCatalogAdapter::load()` 的实现（规格：P9 详细设计 §8.7.2）

#include "adapters/op_catalog.h"

#include "dva/json/Json.h"

#include <cstdint>
#include <string>
#include <vector>

namespace dva {
namespace app {
namespace {

/// 从 `caps` 对象读能力。**缺 caps 不造默认值**——由调用方判 `nullopt`。
bool read_caps(const json::Value &caps, application::OpCaps *out)
{
    if (!caps.is_object()) {
        return false;
    }
    out->cancel = caps.member("cancel").boolean(false);
    out->thread_safe = caps.member("thread_safe").boolean(false);
    const long long max_samples = caps.member("max_samples").integer(0);
    out->max_samples = max_samples > 0 ? static_cast<std::uint64_t>(max_samples) : 0;
    const long long cost = caps.member("cost_hint_ms").integer(0);
    out->cost_hint = cost > 0 ? static_cast<std::uint32_t>(cost) : 0;
    // T-APP-026 未落地时，能力只能来自目录——如实标注来源，不冒充 opspecview。
    out->source = "catalog";
    return true;
}

} // namespace

bool OpCatalogAdapter::load(std::string_view json_text, std::string *error)
{
    // 先清空：加载失败时不能留下"半个目录"（`find` 会对上一版的数据返回成功）。
    meta_.clear();

    if (!bridge_.load(json_text, error)) {
        return false;
    }

    json::Document doc;
    json::ParseError perr;
    if (!doc.parse(json_text, &perr)) {
        if (error != nullptr) {
            *error = "算子目录 JSON 解析失败：" + perr.message;
        }
        return false;
    }

    const json::Value root = doc.root();
    const json::Value ops = root.member("ops");
    if (!ops.is_array() || ops.size() == 0) {
        if (error != nullptr) {
            *error = "算子目录里没有 ops 数组（或为空）——拒绝装配，不当作无限制";
        }
        return false;
    }

    for (std::size_t i = 0; i < ops.size(); ++i) {
        const json::Value op = ops.at(i);
        const std::string op_id{ op.member("op_id").string() };
        if (op_id.empty()) {
            if (error != nullptr) {
                *error = "算子目录第 " + std::to_string(i) + " 项没有 op_id";
            }
            meta_.clear();
            return false;
        }

        OpMeta m;
        // caps 缺失是**配置缺陷**：记下来但不阻断整份目录的加载——
        // `find(op_id)` 会对这一项返回 nullopt，UI 按"未注册"处理。
        read_caps(op.member("caps"), &m.caps);
        m.title.assign(op.member("title").string());
        m.impl.assign(op.member("impl").string());
        m.algorithm_version.assign(op.member("algorithm_version").string());

        const json::Value params = op.member("params");
        for (std::size_t p = 0; p < params.size(); ++p) {
            const json::Value param = params.at(p);
            ParamDecl decl;
            decl.name.assign(param.member("name").string());
            decl.type.assign(param.member("type").string());
            decl.required = param.member("required").boolean(true);
            if (param.has("default")) {
                decl.has_default = true;
                decl.default_value = param.member("default").number(0.0);
            }
            if (param.has("gt")) {
                decl.has_gt = true;
                decl.gt = param.member("gt").number(0.0);
            }
            decl.finite = param.member("finite").boolean(false);
            decl.min_len = static_cast<int>(param.member("min_len").integer(0));
            if (decl.type == "f64_vec") {
                m.array_params.push_back(decl.name);
            }
            m.params.push_back(std::move(decl));
        }

        const json::Value outputs = op.member("outputs");
        for (std::size_t o = 0; o < outputs.size(); ++o) {
            const json::Value out = outputs.at(o);
            m.output_names.emplace_back(out.member("name").string());
            const bool is_text = out.member("type").string() == "utf8";
            m.output_is_text.push_back(is_text);
            const long long max_bytes = out.member("max_bytes").integer(8192);
            m.output_text_bytes.push_back(
                max_bytes > 0 ? static_cast<std::uint32_t>(max_bytes) : 8192u);
        }

        meta_.emplace(op_id, std::move(m));
    }
    return true;
}

std::optional<application::CatalogEntry> OpCatalogAdapter::find(
    const std::string &op_id) const
{
    const auto meta_it = meta_.find(op_id);
    if (meta_it == meta_.end()) {
        return std::nullopt;
    }
    const OpMeta &m = meta_it->second;

    // 缺 caps：返回 nullopt，而不是一个"默认能力"条目。
    // `OpCatalog.h` 的原话是"不得返回一个默认能力条目：那会让『算子未注册』
    // 变成『算子存在但不可取消』，而两者对用户的意义完全不同"。
    if (m.caps.source.empty()) {
        return std::nullopt;
    }

    const domain::OpSpecView *spec = bridge_.find(op_id);
    if (spec == nullptr) {
        return std::nullopt;
    }
    const std::vector<application::OutputUnit> *units = bridge_.output_units(op_id);
    if (units == nullptr) {
        return std::nullopt;
    }

    application::CatalogEntry entry;
    entry.spec = *spec;
    entry.caps = m.caps;
    entry.algorithm_version = m.algorithm_version;
    entry.outputs = *units;
    return entry;
}

bool OpCatalogAdapter::has_backend(const std::string &op_id) const
{
    return has_backend(op_id, EngineScope::kOffline);
}

bool OpCatalogAdapter::has_backend(const std::string &op_id, EngineScope scope) const
{
    const auto meta_it = meta_.find(op_id);
    if (meta_it == meta_.end()) {
        return false;
    }
    // 注入了探针就以它为准：它内部是"路由解析 + 引擎自报能力"，
    // 也就是"选中的引擎此刻真的能算这个算子"。这是 T-UI-020 之后的主路径。
    if (backend_probe_) {
        return backend_probe_(op_id, scope);
    }
    // 未注入（测试 fake / 未装配）：保持旧行为，按目录的 impl 前缀映射引擎。
    if (!engine_available_) {
        return false;
    }
    const std::string engine = engine_id_for(meta_it->second.impl);
    if (engine.empty()) {
        return false;
    }
    return engine_available_(engine);
}

void OpCatalogAdapter::set_backend_probe(
        std::function<bool(const std::string &, EngineScope)> fn)
{
    backend_probe_ = std::move(fn);
}

bool OpCatalogAdapter::loaded() const
{
    // 两个条件都要：解析成功（meta_ 有内容）**且** bridge 那边也有东西。
    // 只看其中一个会出现"meta 有、spec 没有"的半加载态。
    return !meta_.empty() && bridge_.size() > 0;
}

const OpMeta *OpCatalogAdapter::meta(const std::string &op_id) const
{
    const auto it = meta_.find(op_id);
    return it == meta_.end() ? nullptr : &it->second;
}

std::string OpCatalogAdapter::engine_id_for(const std::string &impl)
{
    // 显式表。加引擎时在这里加一行，同时补 `has_backend` 的测试（§8.7.2 的已知缺口 4）。
    static const struct
    {
        const char *prefix;
        const char *engine_id;
    } kMap[] = {
        { "m2c::", "org.dva.engine.m2c" },
    };
    for (const auto &row : kMap) {
        const std::string prefix{ row.prefix };
        if (impl.compare(0, prefix.size(), prefix) == 0) {
            return row.engine_id;
        }
    }
    return {};
}

void OpCatalogAdapter::set_engine_available(std::function<bool(const std::string &)> fn)
{
    engine_available_ = std::move(fn);
}

std::size_t OpCatalogAdapter::size() const
{
    return meta_.size();
}

std::vector<std::string> OpCatalogAdapter::op_ids() const
{
    // `meta_` 是 `std::map`，遍历是字典序；方法卡的顺序应按目录顺序。
    // 目录顺序记在 `bridge::OpCatalog::specs()` 里（它保序），所以从那里取。
    std::vector<std::string> ids;
    ids.reserve(meta_.size());
    for (const domain::OpSpecView &spec : bridge_.specs()) {
        if (meta_.find(spec.op_id) != meta_.end()) {
            ids.push_back(spec.op_id);
        }
    }
    return ids;
}

} // namespace app
} // namespace dva
