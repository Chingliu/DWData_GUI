// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `EngineFacadeAdapter` 与 `BridgeEngineLease` 的实现（规格：P9 详细设计 §8.7.3）

#include "adapters/engine_facade.h"

#include "dva/json/Json.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace dva {
namespace app {
namespace {

/// 目录里该 op 的某个参数是不是"数组型输入"（`f64_vec`）。
/// `inputs[i]` 的**名字**就靠它按目录顺序取——端口只给数组，不给名字。
int array_param_index(const OpMeta *meta, const std::string &name)
{
    if (meta == nullptr) {
        return -1;
    }
    for (std::size_t i = 0; i < meta->array_params.size(); ++i) {
        if (meta->array_params[i] == name) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

} // namespace

// ---------------------------------------------------------------- 租约

BridgeEngineLease::BridgeEngineLease(bridge::plugin_ref plugin, bridge::lease inner,
                                     const OpCatalogAdapter *catalog)
    : plugin_(std::move(plugin)), inner_(std::move(inner)), catalog_(catalog)
{
}

bool BridgeEngineLease::held() const noexcept
{
    return inner_.valid();
}

application::EngineReply BridgeEngineLease::invoke(
    const application::OperatorId &op_id, const application::ParameterSet &params,
    const std::vector<std::vector<double>> &inputs,
    const std::vector<std::uint64_t> &output_elements)
{
    application::EngineReply reply;
    reply.status = application::kEngineStatusInternalError;

    // 1) 名字从目录来（端口不给名字）。没有目录就没法拼 value——这是装配错误，
    //    不是运行期故障，用 internal_error + 明确文案区分开。
    const OpMeta *meta = catalog_ != nullptr ? catalog_->meta(op_id) : nullptr;
    if (meta == nullptr) {
        reply.error = "引擎适配器：算子 " + op_id + " 不在目录里，无法确定参数/输出名";
        return reply;
    }
    const auto entry = catalog_->find(op_id);
    if (!entry.has_value()) {
        reply.error = "引擎适配器：算子 " + op_id + " 的目录项不可用（缺 caps 或单位声明）";
        return reply;
    }

    // 2) 输入：按目录参数顺序拼，数组型参数按 `inputs[i]` 的顺序取。
    //    名字错 → 插件按契约拒绝（invalid_argument）；这里**不做别名兼容**。
    std::vector<bridge::value> in_values;
    in_values.reserve(entry->spec.params.size());
    // **标量必须活到 invoke 结束**：`bridge::value` 是**借用语义**（头注释：
    // "data 指向调用方持有的内存，生命周期 = 本次 invoke"）。第一版把标量放在
    // case 块的局部 `double` 里，拼完就出了作用域——`fs` 指向已释放的栈，插件读到
    // 垃圾后报"参数非法：需要 data(f64_vec)、fs(>0)"。症状是参数错误而不是崩溃，
    // 因为那块栈还没被复用。用 arena + 预留容量保证指针稳定。
    std::vector<double> scalar_arena;
    scalar_arena.reserve(entry->spec.params.size() + 1);
    for (const auto &spec_param : entry->spec.params) {
        const int array_index = array_param_index(meta, spec_param.name);
        if (array_index >= 0) {
            const std::size_t idx = static_cast<std::size_t>(array_index);
            if (idx < inputs.size() && !inputs[idx].empty()) {
                in_values.push_back(bridge::value::from_f64(
                    spec_param.name, inputs[idx].data(), inputs[idx].size()));
            }
            continue;
        }
        const auto it = params.find(spec_param.name);
        if (it == params.end()) {
            continue; // 可选参数没给：交给插件用它的默认值
        }
        switch (it->second.kind) {
        case domain::ParamValue::Kind::f64: {
            scalar_arena.push_back(it->second.scalar);
            in_values.push_back(
                bridge::value::from_f64(spec_param.name, &scalar_arena.back(), 1));
            break;
        }
        case domain::ParamValue::Kind::f64_vec:
            if (!it->second.vec.empty()) {
                in_values.push_back(bridge::value::from_f64(
                    spec_param.name, it->second.vec.data(), it->second.vec.size()));
            }
            break;
        case domain::ParamValue::Kind::utf8:
            // owned_utf8：from_utf8 借的是 string_view，这里 string 马上出作用域会悬垂。
            in_values.push_back(
                bridge::value::owned_utf8(spec_param.name, it->second.text));
            break;
        }
    }

    // 3) 输出：容量由调用方给（`output_elements`），文本输出按目录的 max_bytes 分配。
    //    缓冲必须活到 invoke 结束——放在这里的局部容器里，正是为此。
    const std::size_t out_count = meta->output_names.size();
    std::vector<std::vector<double>> f64_bufs(out_count);
    std::vector<std::string> text_bufs(out_count);
    std::vector<bridge::value> out_values;
    out_values.reserve(out_count);
    for (std::size_t i = 0; i < out_count; ++i) {
        const std::string &name = meta->output_names[i];
        const bool is_text = meta->output_is_text[i];
        if (is_text) {
            // 文本缓冲的容量 = max(目录的 max_bytes, 调用方给的元素数)。
            //
            // 为什么不能只信目录：`engine.catalog` 在目录里声明 `max_bytes: 8192`，
            // 而 m2c 的目录 JSON 实测 **71 KB**（28 个算子带 params/outputs）。
            // 只按 8192 分配的话，调用方即使按"所需值"重试也永远拿不到文本
            // （2026-10-31 实测：status=4、written=71402，重试也没用）。
            const std::size_t cap = std::max<std::size_t>(
                    meta->output_text_bytes[i],
                    i < output_elements.size() ? static_cast<std::size_t>(output_elements[i])
                                               : 0);
            text_bufs[i].assign(cap, '\0');
            out_values.push_back(
                bridge::value::writable_utf8(name, &text_bufs[i][0], cap));
        } else {
            const std::size_t cap =
                i < output_elements.size() ? static_cast<std::size_t>(output_elements[i]) : 0;
            f64_bufs[i].assign(cap, 0.0);
            out_values.push_back(bridge::value::writable_f64(
                name, f64_bufs[i].empty() ? nullptr : f64_bufs[i].data(), cap));
        }
    }

    // 4) 调用。
    //
    // **只在一种情况下重试一次**：`BUFFER_TOO_SMALL` **且**引擎对每一路非文本输出都
    // 报出了 > 0 的所需值。这不是"猜着重试"——ABI 规定 `BUFFER_TOO_SMALL` 时
    // `element_count` 报的就是所需值（`dva_abi.h` 的输出契约），引擎自己说了要多大，
    // 按它说的扩一次就对上。
    //
    // 为什么必须有这条：MATLAB 侧的输出尺寸依赖数据（EMD 的层数算完才知道），
    // `engine.plan` 又给不出精确值。没有它，`timefreq.freq_time` / `decomp.*` 这些
    // 矩阵型算子在离线路径上**首调必失败**（宿主按输入点数给的容量不够）。
    // 引擎侧（worker → 桥）有结果缓存，所以重试不会重跑 MATLAB。
    //
    // 其它失败**不重试**：`invalid_argument` 之类的重试只是把"参数错了"变成
    // "更慢的参数错了"。
    const auto t0 = std::chrono::steady_clock::now();
    bridge::invoke_reply r = bridge::invoke(plugin_, nullptr, op_id, in_values, out_values);
    if (r.status == application::kEngineStatusBufferTooSmall) {
        bool exact = true;
        bool any_grown = false;
        for (std::size_t i = 0; i < out_count; ++i) {
            if (meta->output_is_text[i]) {
                continue; // 文本按 max_bytes 分配，与容量协商无关
            }
            const std::size_t need =
                    (i < r.outputs.size()) ? r.outputs[i].element_count() : 0;
            if (need == 0) {
                exact = false; // 引擎没报出这一路要多大 → 扩不出来，别瞎猜
                break;
            }
            if (need > f64_bufs[i].size()) {
                f64_bufs[i].assign(need, 0.0);
                any_grown = true;
            }
        }
        if (exact && any_grown) {
            out_values.clear();
            for (std::size_t i = 0; i < out_count; ++i) {
                const std::string &name = meta->output_names[i];
                if (meta->output_is_text[i]) {
                    text_bufs[i].assign(meta->output_text_bytes[i], '\0');
                    out_values.push_back(bridge::value::writable_utf8(
                            name, &text_bufs[i][0], meta->output_text_bytes[i]));
                } else {
                    out_values.push_back(bridge::value::writable_f64(
                            name, f64_bufs[i].empty() ? nullptr : f64_bufs[i].data(),
                            f64_bufs[i].size()));
                }
            }
            r = bridge::invoke(plugin_, nullptr, op_id, in_values, out_values);
        }
    }
    const auto t1 = std::chrono::steady_clock::now();
    reply.elapsed_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count());

    reply.status = r.status;
    reply.error = r.error;
    reply.error_truncated = r.error_truncated;

    // 5) 回填：`written[i]` 用插件的 element_count（实际写入量），**不是容量**。
    reply.outputs.resize(out_count);
    reply.written.assign(out_count, 0);
    for (std::size_t i = 0; i < out_count; ++i) {
        if (meta->output_is_text[i]) {
            // 文本输出的 `written` 只在**失败**时回填（那时它是"所需字节数"，
            // ABI 的 `element_count` 语义），成功时必须保持 0——因为文本走
            // `reply.text`，`reply.outputs[i]` 是空的；把长度写进 `written` 会让
            // `ExecutionBackend` 组出 `dims={长度}` 而 `data.size()==0`，
            // 装配期直接 `count_dims`（2026-10-31 实测踩到）。
            if (reply.status != application::kEngineStatusOk) {
                reply.written[i] = (i < r.outputs.size()) ? r.outputs[i].element_count() : 0;
            }
            const std::string text = text_bufs[i].c_str();
            if (reply.status != application::kEngineStatusOk) {
                // 失败时文本就是诊断信息：放进 error，用户能直接看到引擎说了什么。
                if (!text.empty() && reply.error.empty()) {
                    reply.error = text;
                }
            } else if (i == 0 && !text.empty()) {
                // 成功时第 0 路文本走 `EngineReply::text`（`engine.catalog` 的目录 JSON
                // 就靠这条通道回到宿主——没有它，"能力来自引擎自报"根本读不到）。
                reply.text = text;
            }
            continue;
        }
        const std::size_t written =
            i < r.outputs.size() ? r.outputs[i].element_count() : 0;
        const std::size_t n = written < f64_bufs[i].size() ? written : f64_bufs[i].size();
        reply.outputs[i].assign(f64_bufs[i].begin(), f64_bufs[i].begin() + n);
        reply.written[i] = n;
    }
    return reply;
}

// ---------------------------------------------------------------- 门面

EngineFacadeAdapter::EngineFacadeAdapter(bridge::plugin_host &host,
                                        const OpCatalogAdapter &catalog)
    : host_(&host), catalog_(&catalog)
{
}

std::unique_ptr<application::IEngineLease> EngineFacadeAdapter::acquire(
    const std::string &engine_id, std::string *reason)
{
    if (reason != nullptr) {
        reason->clear();
    }
    if (host_ == nullptr) {
        if (reason != nullptr) {
            *reason = "引擎宿主未装配";
        }
        return nullptr;
    }
    const auto found = host_->find(engine_id);
    if (!found.has_value()) {
        if (reason != nullptr) {
            *reason = "没有该引擎：" + engine_id + "（插件未加载或 id 不匹配）";
        }
        return nullptr;
    }
    std::unique_ptr<bridge::lease> lease = found->try_acquire();
    if (!lease || !lease->valid()) {
        if (reason != nullptr) {
            // 用宿主给的诊断，而不是自己编一句——状态机拒绝的原因在那边。
            *reason = found->last_diagnostic().message;
            if (reason->empty()) {
                *reason = "引擎当前不可调用：" + engine_id;
            }
        }
        return nullptr;
    }
    // **不许**返回"恒失败租约"：那会让"没装配"看起来像"引擎报错"。
    return std::unique_ptr<application::IEngineLease>(
        new BridgeEngineLease(*found, std::move(*lease), catalog_));
}

bool EngineFacadeAdapter::available(const std::string &engine_id, std::string *reason) const
{
    if (reason != nullptr) {
        reason->clear();
    }
    if (host_ == nullptr) {
        if (reason != nullptr) {
            *reason = "引擎宿主未装配";
        }
        return false;
    }
    const auto found = host_->find(engine_id);
    if (!found.has_value()) {
        if (reason != nullptr) {
            *reason = "没有该引擎：" + engine_id;
        }
        return false;
    }
    const bridge::lifecycle_state state = found->state();
    if (state != bridge::lifecycle_state::ready) {
        if (reason != nullptr) {
            *reason = std::string("引擎状态为 ") + bridge::lifecycle_state_name(state)
                      + "，不可调用";
        }
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- engine.plan

std::vector<std::uint64_t> EngineFacadeAdapter::plan_capacity(
    const std::string &engine_id, const std::string &op_id,
    const std::map<std::string, double> &params, std::string *error) const
{
    if (error != nullptr) {
        error->clear();
    }
    auto fail_with = [error](std::string message) {
        if (error != nullptr) {
            *error = std::move(message);
        }
        return std::vector<std::uint64_t>{};
    };

    if (host_ == nullptr) {
        return fail_with("引擎宿主未装配");
    }
    const std::optional<bridge::plugin_ref> found = host_->find(engine_id);
    if (!found.has_value()) {
        return fail_with("没有该引擎：" + engine_id);
    }

    // 租约：`engine.plan` 也要走插件代码，调用期间不能被卸载。
    std::unique_ptr<bridge::lease> lease = found->try_acquire();
    if (!lease || !lease->valid()) {
        const auto diag = found->last_diagnostic();
        return fail_with(diag.message.empty() ? ("引擎当前不可调用：" + engine_id) : diag.message);
    }

    // params 只送**影响形状**的四个键（插件侧 `PlanParams` 就这几个）。
    // 送别的键是无害的冗余，但会让"计划用的参数"和"执行用的参数"看起来不一致。
    std::string params_json = "{";
    bool first = true;
    for (const char *key : { "n", "threshold", "k", "l" }) {
        const auto it = params.find(key);
        if (it == params.end()) {
            continue;
        }
        if (!first) {
            params_json += ',';
        }
        first = false;
        char number[64] = {};
        std::snprintf(number, sizeof(number), "%.17g", it->second);
        params_json += '"';
        params_json += key;
        params_json += "\":";
        params_json += number;
    }
    params_json += '}';

    std::vector<bridge::value> in_values;
    in_values.push_back(bridge::value::owned_utf8("op_id", op_id));
    in_values.push_back(bridge::value::owned_utf8("params", params_json));

    // 文本缓冲：`engine.plan` 的形状 JSON 随输出路数增长（`decomp.emd.all` 有 11 路，
    // 每路约 120 字节）。16 KB 对 28 个算子里最长的那个有 10 倍余量；给 4096
    // 在 `decomp.emd.all` 上会贴边——贴边的失败是 BUFFER_TOO_SMALL，
    // 而调用方看到的现象会是"这个算子没有形状信息"，方向就查错了。
    std::string shape_text(16384, '\0');
    double rows = 0.0;
    double cols = 0.0;
    std::vector<bridge::value> out_values;
    out_values.push_back(bridge::value::writable_utf8("", &shape_text[0], shape_text.size()));
    out_values.push_back(bridge::value::writable_f64("", &rows, 1));
    out_values.push_back(bridge::value::writable_f64("", &cols, 1));

    const bridge::invoke_reply reply =
        bridge::invoke(*found, nullptr, "engine.plan", in_values, out_values);
    if (reply.status != application::kEngineStatusOk) {
        const std::string text = shape_text.c_str();
        std::string message = "engine.plan 失败（状态 " + std::to_string(reply.status) + "）";
        if (!reply.error.empty()) {
            message += "：" + reply.error;
        } else if (!text.empty()) {
            message += "：" + text;
        }
        return fail_with(std::move(message));
    }

    // 解析形状 JSON。**不复用插件内部结构**：这里是跨进程/跨模块的公开面，
    // 只有 JSON 文本是契约。
    json::Document doc;
    json::ParseError parse_error;
    if (!doc.parse(std::string_view(shape_text.c_str()), &parse_error)) {
        return fail_with(std::string("engine.plan 返回的形状不是合法 JSON：")
                         + parse_error.message);
    }
    const json::Value outputs = doc.root().member("outputs");
    if (outputs.size() == 0) {
        return fail_with("engine.plan 返回的形状里没有 outputs[]");
    }

    std::vector<std::uint64_t> caps;
    caps.reserve(outputs.size());
    for (std::size_t i = 0; i < outputs.size(); ++i) {
        const json::Value item = outputs.at(i);
        const std::string kind(item.member("type").string());
        if (kind == "utf8") {
            // 文本输出：适配器按目录 `max_bytes` 自己分配，这个数组对它无意义。
            caps.push_back(0);
            continue;
        }
        const double elements = item.member("elements").number(0.0);
        if (!(elements >= 0.0) || !std::isfinite(elements)) {
            // NaN / Inf / 负数：插件算错了形状。**不猜**——猜一个值会让
            // "plan 坏了"变成"随机某个算子 buffer_too_small"。
            return fail_with("engine.plan 给的第 " + std::to_string(i) + " 路输出元素数非法");
        }
        caps.push_back(static_cast<std::uint64_t>(elements));
    }
    return caps;
}

} // namespace app
} // namespace dva
