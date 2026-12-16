// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 诊断端口的日志适配器（P5-S1-08 / S1-01）
//
// ## 为什么这个文件只能在 `apps/dva/adapters/`
//
// `src/application` 的 `may_include` 只有 domain / application / store / std
// （`dependency-rules.json`）。`IDiagnosticsSink` 是端口，`platform::Log` 是适配器
// ——端口在 application，适配器在 app。把 `log::write` 写进 `src/application`
// 会让"应用层可测、不依赖平台"这条分层当场作废，而且 `arch_check` 会红。
//
// ## 为什么级别要显式映射
//
// `IDiagnosticsSink::note` 带 `DiagLevel`，`log::level` 有六级。这里只做**一一对应
// 的三档**（info/warn/error），不引入 trace/debug/critical：诊断不是调试输出，
// 它要么是"值得记一笔"、要么是"要人管"。多出来的档位没人用，只会让过滤规则
// 变成猜谜。
//
// ## 三条隐私硬规则在这里不需要额外处理
//
// `log::write` 内部已经做 `scrub_path()` 与敏感键替换。适配器**不**再拼路径、
// 不**再**写试验数据值——`detail` 由调用方保证只放统计量与形状。

#pragma once

#include "dva/application/ports/DiagnosticsSink.h"
#include "dva/platform/Log.h"

namespace dva {
namespace app {

/// 把 `IDiagnosticsSink::note` 落到 `dva::log`。
///
/// `note()` 可能从任意线程调用（事件总线投递线程、调度器工作线程），
/// 所以本类**不持有**任何可变状态：`log::write` 自己线程安全，级别映射是纯函数。
/// 少一层状态就少一处要证明的线程安全。
class LogDiagnosticsSink final : public application::IDiagnosticsSink {
public:
    void note(const char *subject, const char *code, const char *detail, std::int64_t seq,
              application::DiagLevel level) override
    {
        // `subject` 是"谁"，进 kv 而不是进 cat（cat 是分类，拿订阅者 id 当分类会污染过滤维度）。
        // channel 显式写 diag（§3.2 冻结）。
        //
        // `seq` 的归属：诊断事件里的 `seq` 是**事件总线的关联序号**（谁触发的），
        // 与 facade 顶层的 `seq`（本进程提交顺序）是两个不同概念，不能混写。
        // 因此这里把它放在 kv 的 `event_seq`（不叫 `seq`，避免与顶层语义混淆）；
        // 顶层 `seq` 由 facade 保留给提交顺序。
        const log::kv extra[2] = {
            log::kv_text("subject", subject == nullptr ? "" : subject),
            log::kv_int("event_seq", seq),
        };
        log::write_channel(log::channel::diag, to_log_level(level), "diag",
                           code == nullptr ? "diag.unknown" : code,
                           detail == nullptr ? "" : detail, extra, 2);
    }

    static log::level to_log_level(application::DiagLevel level) noexcept
    {
        switch (level) {
        case application::DiagLevel::kInfo:
            return log::level::info;
        case application::DiagLevel::kWarn:
            return log::level::warn;
        case application::DiagLevel::kError:
            return log::level::error;
        }
        return log::level::warn;
    }
};

} // namespace app
} // namespace dva
