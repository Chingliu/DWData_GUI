// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 质量等级与诊断级别的字符串化（ADR-0034：从 application 下沉到 domain）。
//
// 词表是**契约**：`QUALITY-STATUS.md` 与 `check_quality_vocab.py` 逐字比对这四个
// 名字，改一个字母都会让门禁红。所以实现跟着类型走，不留在 application 里。

#include "dva/domain/Diagnostic.h"

namespace dva {
namespace domain {

const char *to_string(QualityLevel level) noexcept
{
    switch (level) {
    case QualityLevel::kExact:
        return "EXACT";
    case QualityLevel::kTolerated:
        return "TOLERATED";
    case QualityLevel::kDegraded:
        return "DEGRADED";
    case QualityLevel::kExperimental:
        return "EXPERIMENTAL";
    }
    return "EXPERIMENTAL";
}

const char *to_string(DiagLevel level) noexcept
{
    switch (level) {
    case DiagLevel::kInfo:
        return "info";
    case DiagLevel::kWarn:
        return "warn";
    case DiagLevel::kError:
        return "error";
    }
    return "warn";
}

} // namespace domain
} // namespace dva
