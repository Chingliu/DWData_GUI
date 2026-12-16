// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
#pragma once

#include <cstddef>

namespace dva {
namespace platform {
// spdlog 可用性探针：把一行日志写到 path，返回写入字节数；失败返回 0。
//
// 它**不是** dva::log facade（那是 T-ENG-049，含 JSONL schema / 脱敏 / 丢弃计数）。
// 存在的理由只有一个：在**产品构建**里证明 vendored spdlog 真的能编译、链接、
// 运行——独立探针工程通过不等于产品构建通过（后者才是骨架验收要的）。
//
// 契约：不抛异常；path 为空返回 0；写不进去返回 0。
std::size_t log_probe_write(const char *path) noexcept;
} // namespace platform
} // namespace dva
