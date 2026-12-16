// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 诊断端口（P5-S1-08，对应 P5 详细设计 §A.6、ADR-0018 v2）
//
// **这是第 10 个端口，也是唯一一个在设计冻结之后补进来的**（ADR-0018 v2，
// 2026-10-28 accepted）。原因很具体：§10.12 的投递循环里有一句
// `diag.note(sub.id, "subscriber_threw", e.what(), p.ev.seq)`，而 `platform`
// 不在 `application` 的 `may_include` 里——没有这个端口，那句诊断就只能
// "写了但没接线"，F-42 断言的"`error` 级 `terminal_delivery_degraded`"也就
// 没有落点。
//
// 适配器在 `apps/dva/adapters`（`platform::Log` 的包装）。`src/application`
// **不得** include `platform/`——这是 `dependency-rules.json` 强制的。

#pragma once

#include "dva/domain/Diagnostic.h"

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace dva {
namespace application {

/// 诊断级别：**ADR-0034 已下沉到 `dva::domain`**（2026-10-29，与 `QualityLevel`
/// 一起，因为 `PlotSpec` 的 `PlotDiagnostic` 要携带它）。
///
/// 端口本身仍留在这里——下沉的是**值类型**，不是端口。
using domain::DiagLevel;
using domain::to_string;

struct IDiagnosticsSink
{
    virtual ~IDiagnosticsSink() = default;

    /// `subject`：谁产生的（订阅者 id / 任务 id / 模块名）
    /// `code`：稳定短码（"subscriber_threw" / "terminal_delivery_degraded"）
    /// `detail`：自由文本（异常 what()、参数快照）
    /// `seq`：关联的全局序号（无关联填 -1）
    /// `level`：默认 `kWarn`——"需要被看见但不是错误"是诊断的常态；
    ///          设计里点名为 error 的几条必须显式传 `kError`。
    virtual void note(const char *subject, const char *code, const char *detail, std::int64_t seq,
                      DiagLevel level = DiagLevel::kWarn) = 0;
};

/// 丢弃型实现：装配方不关心诊断时用（例如只跑逻辑单测）。
/// **不是"默认实现"**——生产装配必须显式选它，不允许因为"忘了注入"而静默丢弃。
class NullDiagnosticsSink final : public IDiagnosticsSink
{
public:
    void note(const char *, const char *, const char *, std::int64_t, DiagLevel) override { }
};

/// 记录型实现：测试用它断言"某条诊断真的产生了"，而不是断言"日志里有字"。
class RecordingDiagnosticsSink final : public IDiagnosticsSink
{
public:
    void note(const char *subject, const char *code, const char *detail, std::int64_t seq,
              DiagLevel level) override;

    struct Entry
    {
        std::string subject;
        std::string code;
        std::string detail;
        std::int64_t seq = -1;
        DiagLevel level = DiagLevel::kWarn;
    };

    std::vector<Entry> entries() const;
    std::size_t count_of(const std::string &code) const;
    bool has(const std::string &code) const { return count_of(code) > 0; }
    /// 该 code 是否以**至少 error 级**记过。断言"降级必须是 error"用它，
    /// 而不是靠人眼看日志级别——人眼不看 CI。
    bool has_error(const std::string &code) const;

private:
    mutable std::mutex mu_;
    std::vector<Entry> entries_;
};

} // namespace application
} // namespace dva
