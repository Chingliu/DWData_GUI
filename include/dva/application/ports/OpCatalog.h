// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 算子目录端口（P5-S2-04，对应 P5 详细设计 §2.5、§10.5、T-APP-026）
//
// ## 为什么 application 不能直接用 `bridge::OpCatalog`
//
// P4 的目录读取在 `dva/bridge` 里（它要 include `json`），而 application 的
// `may_include` 只有 domain/application/store/std。这不是洁癖：一旦放开，
// "应用层"就变成什么都依赖的万能层，`arch_check` 从此对它失效（见
// `src/application/CMakeLists.txt` 开头的说明）。
//
// 所以目录以端口形式注入，适配器在 `apps/dva/adapters`。
//
// ## `OpCaps` 为什么是 P5 自己定义的类型
//
// §2.5 第 5 行写得很清楚：P4 的 `OpSpecView` **没有 `caps`**，而 T-APP-026
// （把 caps 抬进 `OpSpecView`）归 P4 契约维护、**未落地**。于是能力只能从
// `engine.catalog` 的 JSON 里读。既然它必然来自 JSON，就必须有一个 P5 侧的
// 结构去承载，否则每个调用点都要解析一遍 JSON 键名。
//
// **这不违反 A.7.9**：A.7.9 禁止的是 P5 重新定义 P4 **已有**的类型
// （`OutputBuffer` / `OperatorPlan` 等）。`OpCaps` 在 P4 里根本不存在
// （全仓 grep 零命中），所以它是新类型，不是第二份定义。
//
// ## `max_samples == 0` 的语义
//
// "目录未声明上限"。**不是**"无限制"：`decide_input_range` 会返回
// `no_declared_cap` 诊断并要求调用方显式处理。把它当无限制静默通过，
// 就是旧系统"截断 5 万但 UI 报全长"的翻版。

#pragma once

#include "dva/domain/AnalysisTask.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace dva {
namespace application {

/// 算子能力视图（`ops/catalog.json` 的 `caps`）。
struct OpCaps
{
    bool cancel = false; // 当前 28/28 为 false（m2c 未接 invoke_ex）
    bool thread_safe = false; // false ⇒ 该后端全局只能有 1 个在途调用
    std::uint64_t max_samples = 0; // 0 = 未声明上限
    std::uint32_t cost_hint = 0; // 0 = 未知
    /// 能力来源："catalog"（T-APP-026 未落地时的唯一路径）| "opspecview"（落地后）
    std::string source = "catalog";
};

/// 一条输出的单位声明（G12：单位是**数据契约**，不是绘图属性）。
///
/// 为什么需要这个结构而不是一个 `std::string`：目录必须能区分三种状态——
/// ① 声明了单位（`unit` 非空）；② **声明为无量纲/不适用**（`unit == ""`，
/// 例如 `_rows`/`_cols` 的元素个数）；③ **明确承认量纲未定**（`unknown`，
/// 例如轴心轨迹的位移量纲）。把 ② 和 ③ 压成空串，下游就只能靠猜，而
/// "猜单位"正是旧系统"图上写 Hz、坐标算成秒"那一类静默错误的起点。
///
/// ④ "压根没写" 不是合法状态：`tools/check_op_catalog.py --only units` 在
/// 构建期就判红，所以进不到这里。
struct OutputUnit
{
    std::string name; ///< 与目录 `outputs[].name` 全等
    std::string unit; ///< 单位符号；`""` = 无量纲/不适用（仅 unknown == false 时有意义）
    bool unknown = false; ///< 目录明确声明"量纲未定"
    std::string note; ///< unknown 时的理由（人读，不参与判据）
};

/// 目录项：P4 的 `OpSpecView`（值拷贝）+ P5 的 `OpCaps`。
struct CatalogEntry
{
    domain::OpSpecView spec;
    OpCaps caps;
    std::string algorithm_version; // 写进结果元数据（T-APP-010）
    /// 每路输出的单位声明，**顺序与 `outputs[]` 一致**（T-APP-011 的落点）。
    /// 空表示该目录项没带单位——`apply_catalog_units()` 会因此拒绝装配，
    /// 而不是让结果带着空单位发布出去。
    std::vector<OutputUnit> outputs;
};

struct IOpCatalog
{
    virtual ~IOpCatalog() = default;

    /// 找不到返回 `nullopt`——**不得**返回一个"默认能力"的条目：
    /// 那会让"算子未注册"变成"算子存在但不可取消"，而两者对用户的意义完全不同。
    virtual std::optional<CatalogEntry> find(const std::string &op_id) const = 0;

    /// 是否有可用引擎（`engines.has_backend(spec)`）。
    virtual bool has_backend(const std::string &op_id) const = 0;

    /// 目录是否已加载。未加载时**必须**拒绝所有分析请求（§2.5 第 4 行：
    /// "目录读不到 → 拒绝所有分析请求，不得当作无限制"）。
    virtual bool loaded() const = 0;
};

} // namespace application
} // namespace dva
