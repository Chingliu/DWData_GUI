// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 读 P4 调研产出的 `*.qbin`（旧算法 m2c 的真实输出），供"用旧系统同数据出图"用。
//
// **这不是生产路径**：生产路径是「目录 → IOpCatalog/IEngineFacade → ResultAssembler」，
// 那条还没接（见 `docs/status/P6-real-data-and-compare.md`）。这里读的是
// m2c_qwt_probe 调研探针的输出目录里现成的数组，
// 它们由 `m2c_dump` 在 `fs=12000, N=12000` 下跑出来——**与旧系统那张伯德图同参数**。
//
// qbin 格式（实测）：magic "QWTB" + u32 version + u32 rows + u32 cols + 4×u32 保留
// + rows*cols 个 f64（小端），头 32 字节。

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace dva {
namespace probe {

struct QbinArray
{
    std::uint32_t rows = 0;
    std::uint32_t cols = 0;
    std::vector<double> data; // 行优先，长度 rows*cols
    bool ok() const { return rows > 0 && cols > 0 && data.size() == static_cast<std::size_t>(rows) * cols; }
};

/// 从内存解析（**推荐**）：Windows 上 `fopen` 打不开含中文的窄字符路径，
/// 所以调用方先用 Qt 的 `QFile` 读字节，再交给这里。
QbinArray parse_qbin(const void *bytes, std::size_t size, std::string *err);

/// 读一个 qbin 文件（仅 ASCII 路径可用；中文路径请走 `parse_qbin`）。
QbinArray read_qbin(const std::string &path, std::string *err);

} // namespace probe
} // namespace dva
