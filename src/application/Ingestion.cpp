// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 解析错误码的稳定字符串（P5-S2-03）。
//
// 为什么错误码要有 `to_string`：诊断、结果元数据、测试断言三处都要写它。
// 三处各写一遍字符串字面量，就会出现"日志里是 changed_during_read、测试里
// 断言 changedDuringRead"这种永远红不了也永远绿不了的错配。

#include "dva/application/Ingestion.h"

namespace dva {
namespace application {

const char *to_string(IngestErrorCode code) noexcept
{
    switch (code) {
    case IngestErrorCode::kChangedSinceAdmission:
        return "changed_since_admission";
    case IngestErrorCode::kChangedDuringRead:
        return "changed_during_read";
    case IngestErrorCode::kUnsupportedFormat:
        return "unsupported_format";
    case IngestErrorCode::kOpenFailed:
        return "open_failed";
    case IngestErrorCode::kNoChannel:
        return "no_channel";
    case IngestErrorCode::kNoUsableChannel:
        return "no_usable_channel";
    case IngestErrorCode::kResourceExhausted:
        return "resource_exhausted";
    case IngestErrorCode::kCancelled:
        return "cancelled";
    case IngestErrorCode::kInternal:
        return "internal";
    }
    return "internal";
}

} // namespace application
} // namespace dva
