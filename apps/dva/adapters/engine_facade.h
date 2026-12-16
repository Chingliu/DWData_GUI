// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `application::IEngineFacade` 的生产实现（T-UI-013，规格：P9 详细设计 §8.7.3）
//
// ## 租约为什么必须由本适配器持有
//
// `IEngineLease` 的语义是"持有期间插件不会被卸载"。`bridge::invoke()` 内部自己
// 取一次租约（取→调→放），**只靠它挡不住** `acquire()` 与 `invoke()` 之间的窗口：
// 那段时间里插件可以被 `unload()`，`dlclose` 之后 `invoke` 会打到已释放的代码页。
// 所以 `BridgeLease` 自己持一个 `bridge::lease`，直到调用结束。
//
// ## 名字从哪来
//
// 端口的 `invoke(op, params, inputs, output_elements)` **没有名字**：`params` 是
// `map<string,ParamValue>`（有名字），而 `inputs` / `output_elements` 是**纯数组**。
// 插件侧 `bridge::value` 必须带名字（`io.*` 契约要求，`spectrum.bode` 也一样），
// 所以适配器要向目录适配器问"这个 op 的数组参数叫什么、输出叫什么"。
// 这就是 §8.7.3 那句"name 取目录 params 里对应输入的名字"的落地方式——
// 注入 `const OpCatalogAdapter*`，而不是在引擎侧猜命名规则。
//
// ## 文本输出（已知限制）
//
// `spectrum.bode` 的第四路输出是 `diagnostics`（`utf8`）。`EngineReply` 只有
// `outputs: vector<vector<double>>`，**没有承载文本的位置**。本适配器按 §8.7.3
// 分配 `writable_utf8` 缓冲（容量取目录的 `max_bytes`），调用结束后：
//   * 状态非 OK → 把文本放进 `EngineReply.error`（它本来就是诊断信息）；
//   * 状态 OK   → 文本被丢弃。
// 这是端口的表达能力缺口，不是实现偷懒；登记在 `docs/status/P9-S1-NOTES.md`，
// 修法需要给 `EngineReply` 加一个文本字段（契约变更，另走 ADR）。

#pragma once

#include "adapters/op_catalog.h"
#include "dva/application/ports/EngineFacade.h"
#include "dva/bridge/PluginHost.h"

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace dva {
namespace app {

/// 一次引擎调用的租约：持 `bridge::lease` 挡住 `dlclose`。
class BridgeEngineLease final : public application::IEngineLease
{
public:
    BridgeEngineLease(bridge::plugin_ref plugin, bridge::lease inner,
                      const OpCatalogAdapter *catalog);

    application::EngineReply invoke(const application::OperatorId &op_id,
                                    const application::ParameterSet &params,
                                    const std::vector<std::vector<double>> &inputs,
                                    const std::vector<std::uint64_t> &output_elements) override;

    bool held() const noexcept override;

private:
    bridge::plugin_ref plugin_;
    bridge::lease inner_;
    const OpCatalogAdapter *catalog_ = nullptr;
};

class EngineFacadeAdapter final : public application::IEngineFacade
{
public:
    /// `host` 与 `catalog` 都必须活过本对象（装配期由 `ShellContext` 持有）。
    EngineFacadeAdapter(bridge::plugin_host &host, const OpCatalogAdapter &catalog);

    std::unique_ptr<application::IEngineLease> acquire(const std::string &engine_id,
                                                      std::string *reason) override;
    bool available(const std::string &engine_id, std::string *reason) const override;

    /// 问引擎"每路输出需要多大的容量"（`engine.plan`，设计 §8.7.6 记的那个缺口）。
    ///
    /// ## 为什么不能"按输入点数给容量"
    ///
    /// `IEngineLease::invoke` 的 `output_elements[i]` 是**可写缓冲的元素数**，
    /// 给少了插件返回 `BUFFER_TOO_SMALL`。向量型算子（`spectrum.bode`）的输出
    /// 长度与输入同量级，按 `analysed_count` 给恰好够；**矩阵型算子不是**：
    ///   * `timefreq.freq_time` 的 `s` 是 2049×7（n=4096 时 STFT 的频率×帧数）；
    ///   * `decomp.emd.all` 的 `imf` 是 10×n（层数上界 × 点数）；
    ///   * `timefreq.order_rpm` 的 `mag` 是 rpm 档位 × 阶次。
    /// 按输入长度给容量在这些算子上**必然**失败，而用户看到的只是一句
    /// "组装失败：buffer_too_small"——既不知道缺多少，也不知道该不该重试。
    ///
    /// ## 返回值约定
    ///
    /// 与目录 `outputs[]` **同长、同序**（含末尾的 `diagnostics`）。文本输出给 0
    /// （适配器按目录 `max_bytes` 自己分配，不看这个数组）。`data_dependent`
    /// 形状给的是**容量上界**，不是精确值——所以调用方**不得**把它填进
    /// `ValidationContext::plan_elements`（那里要精确值，填上界会误判 shape_mismatch）。
    ///
    /// ★ **0 不表示"容量 0"，表示"不知道"**。两种情况都返回 0：文本输出、
    /// 以及 `shape_of()` 还没接线的算子（实测 `spectrum.order.fixed` 就是）。
    /// 把 0 当容量交给引擎，每一次调用都会 `buffer_too_small`；调用方必须对
    /// 非文本的 0 位置退回保守估算并留痕。
    ///
    /// 任何失败（无该引擎 / 未就绪 / op 不在目录 / params 非法）返回**空 vector**
    /// 并把原因写进 `*error`。空 vector 与"每路都是 0"是**不同**的两件事：
    /// 前者是"没问到"，后者是"问到了但没形状"。
    std::vector<std::uint64_t> plan_capacity(const std::string &engine_id,
                                             const std::string &op_id,
                                             const std::map<std::string, double> &params,
                                             std::string *error) const override;

private:
    bridge::plugin_host *host_ = nullptr;
    const OpCatalogAdapter *catalog_ = nullptr;
};

} // namespace app
} // namespace dva
