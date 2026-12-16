// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 引擎路由的实现（T-UI-020）。

#include "engine_router.h"

#include <vector>

namespace dva {
namespace app {
namespace {

/// 某个作用域/算子上的名字是不是"完全来自 default"。
bool is_inherited(const Settings &settings, const std::string &op_id, EngineScope scope)
{
    const auto it = settings.engine_ops.find(op_id);
    if (it != settings.engine_ops.end() && !it->second.empty()) {
        return false;
    }
    return settings.scope_value(scope).empty();
}

} // namespace

EngineRouter::EngineRouter(Settings settings, CapabilityFn has_op)
    : settings_(std::move(settings)), has_op_(std::move(has_op))
{
}

EngineChoice EngineRouter::resolve(std::string_view op_id, EngineScope scope) const
{
    EngineChoice choice;
    const std::string op(op_id);
    const std::string name = settings_.name_for(op, scope);
    const std::string wanted = engine_id_from_name(name);
    const std::string default_id = engine_id_from_name(
            settings_.engine_default.empty() ? std::string("m2c") : settings_.engine_default);
    choice.engine_id = wanted.empty() ? default_id : wanted;
    choice.inherited = is_inherited(settings_, op, scope);

    if (wanted.empty() && !name.empty()) {
        choice.note = "配置里的引擎名「" + name + "」不认识，已回退到 "
                + engine_name_from_id(default_id);
        choice.inherited = true;
        return choice;
    }

    // 能力校验：引擎自报没有这个算子就不给它算。
    //
    // 为什么不让"选中的引擎"直接失败：那会让一个算子级的缺口变成"整张卡点了没反应"，
    // 用户不知道为什么。回退 + note 是"能用但说明白"，且 note 会进任务诊断留痕。
    if (!has_op_ || has_op_(choice.engine_id, op)) {
        return choice;
    }

    // 回退链：选中的 → default → m2c（内置基线）。
    //
    // 为什么第三个是 m2c 而不是"再试一次 default"：当 default 本身就是 MCR 时
    // （用户全选 MCR），只看 default 会把"MCR 没有、m2c 有"的算子判成"都不可用"，
    // 于是整张卡灰掉——而它明明能算。m2c 是随产品发布的内置引擎，是最后的兜底。
    std::vector<std::string> chain{ choice.engine_id, default_id, std::string(kEngineIdM2c) };
    for (const std::string &candidate : chain) {
        if (candidate == choice.engine_id || candidate.empty()) {
            continue;
        }
        if (!has_op_ || has_op_(candidate, op)) {
            choice.note = "「" + op + "」在 " + engine_name_from_id(choice.engine_id)
                    + " 上未实现，已回退到 " + engine_name_from_id(candidate);
            choice.engine_id = candidate;
            choice.inherited = false;
            return choice;
        }
    }
    // 都不行：仍然返回 default，让上层走它自己的"无后端"文案，
    // 而不是在这里编一句"不可用"（那句话该由目录/界面说）。
    choice.note = "该算子在所有引擎上都不可用";
    choice.engine_id = default_id;
    return choice;
}

} // namespace app
} // namespace dva
