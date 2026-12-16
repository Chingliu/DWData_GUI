// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 领域层：质量等级、诊断条目、诊断级别（ADR-0034，2026-10-29 从 application 下沉）。
//
// ## 为什么这三个类型在 domain 而不在 application
//
// 它们是**纯值对象**：四个质量等级、一个 {code,message,truncated,missing} 的诊断、
// 三个诊断级别。没有 Qt、没有 IO、没有回调——放哪一层都不会引入依赖。
//
// 但 `PlotSpec`（P6）必须放在 domain：P7 的 `store` 层要持久化 `PlotSpecHeader`，
// 而 `store.may_include = ["domain","store","third_party","std"]`——Header 的类型
// 不在 domain，P7 就存不了它。而 Header 里的 `PlotTrace` 要携带这三个类型。
//
// 于是 `domain.may_include = ["domain","std"]` 与"PlotSpec 要 include 自己的字段类型"
// 直接冲突。三条路（见 ADR-0034）里只有"把纯值类型下沉"不改任何契约形状：
// ②在 P6 另造同名类型会触发 `Result.h` 的"同名不同类型"禁令（`ChannelQuality`
// 已经是第二个 quality 枚举，再来一个是第三个）；③把 `PlotSpec` 挪到 application
// 会让 P7 存不了 Header。
//
// ## 调用点零改动
//
// `application/Result.h` 与 `application/ports/DiagnosticsSink.h` 用 `using`
// 把这三个名字引入 `dva::application`，所以 P5 的既有代码（`QualityLevel::kExact`、
// `Diagnostic{...}`、`DiagLevel::kError`）**一个字都不用改**。
//
// ## 为什么 `truncated` / `missing` 是标志位而不是文案
//
// 旧系统"静默截断"之所以能长期存在，就是因为截断只写进了日志文本里，程序里
// 没有任何地方能查到"这次少算了"。标志位是给机器看的，文案是给人看的。

#pragma once

#include <cstdint>
#include <string>

namespace dva {
namespace domain {

/// 质量等级（P4 `ops/catalog.json` 的 `quality.level` 词表，§6.3.2）。
///
/// **不重新定义词表**：这四个名字来自设计 §6.3.2，`check_op_catalog.py` 的
/// `QUALITY_ALLOWED` 是它的机器判据。桥接层的 `bridge::validation_verdict`
/// 是**另一个维度**（验证结论，不是声明等级），两者不互相替代。
///
/// 与 `ChannelQuality`（`domain/Channel.h`，描述输入通道的可用性）是**不同维度**：
/// 前者说"这次计算结果有多可信"，后者说"这条输入通道本身好不好"。两者都叫
/// quality 是历史命名，**不得合并**。
enum class QualityLevel : std::uint8_t {
    kExact = 0, ///< 只允许 T0 判据
    kTolerated = 1, ///< T1/T2/T3
    kDegraded = 2, ///< T2/T3/C1/C4
    kExperimental = 3, ///< 任意判据，数值不可信
};

const char *to_string(QualityLevel level) noexcept;

/// 诊断条目（§8.2 的"诊断"一行）。
struct Diagnostic
{
    std::string code; ///< 稳定码
    std::string message; ///< 给人看
    bool truncated = false;
    bool missing = false;
};

/// 诊断级别（原 `application/ports/DiagnosticsSink.h`，ADR-0034 下沉）。
///
/// **必须由端口承载，不能由适配器猜**：设计里点名了几条 error 级诊断
/// （§9.5.1 规则 2 的 `terminal_delivery_degraded`、I-10 的 `executor_threw`），
/// 如果端口只有"记一条"，适配器只能全按 warn 落盘——那"error 级"这个要求
/// 就没有任何机器可验的落点，也就等于没要求。
enum class DiagLevel : std::uint8_t {
    kInfo = 0,
    kWarn = 1,
    kError = 2,
};

const char *to_string(DiagLevel level) noexcept;

} // namespace domain
} // namespace dva
