// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 引擎路由（T-UI-020，设计 §3.2）。**全仓唯一"该用哪个引擎"的判定点。**
//
// ## 为什么不是"在离线工作流里写个 if"
//
// 全仓只有一个 dispatch 点（`ExecutionBackend::execute` → `acquire(task.engine_id)`），
// 而 `task.engine_id` 由**调用方**填。今天只有离线工作流填它；在线分析将来会复用同一条
// 任务流水线（`SOURCE-DATA-ONLINE-PIPELINE-ANALYSIS.md` §7.5），那时它也要填。
// 把选择逻辑放进离线工作流，第二个消费者必然复制一份——两份逻辑迟早分叉，
// 而"分叉"的表现是"同一个算子在两个页面用不同引擎算"，几乎没人查得出来。
//
// ## 解析顺序
//
// `ops[op_id]` → `scopes[scope]` → `default`；随后做**能力校验**。
//
// 能力校验**不静默回退**：选中的引擎自报没有该 op 时，回退到 default 并把原因写进
// `note`。静默回退会让"我明明选了 MCR，为什么数值没变"变成一个查不出来的问题。

#pragma once

#include "settings.h"

#include <functional>
#include <string>
#include <string_view>

namespace dva {
namespace app {

/// 一次解析的结果。
struct EngineChoice
{
    std::string engine_id;   ///< 最终用哪个（插件 id）
    bool inherited = true;   ///< 是否完全来自 default（没有任何覆盖）
    std::string note;        ///< 覆盖/回退原因（写进任务诊断；空 = 无需说明）
};

class EngineRouter
{
public:
    /// `has_op(engine_id, op_id)`：该引擎此刻自报能不能算这个算子。
    /// 由装配方注入（生产实现读 `engine.catalog` 的自报结果），路由本身不碰插件。
    using CapabilityFn = std::function<bool(const std::string &, const std::string &)>;

    EngineRouter(Settings settings, CapabilityFn has_op);

    EngineChoice resolve(std::string_view op_id, EngineScope scope) const;

    /// 配置变了就换一份（设置页保存后调用）。**不缓存解析结果**：
    /// 缓存与配置的一致性要靠失效通知维护，而这里每次解析只是几次 map 查找。
    void update(Settings settings) { settings_ = std::move(settings); }

private:
    Settings settings_;
    CapabilityFn has_op_;
};

} // namespace app
} // namespace dva
