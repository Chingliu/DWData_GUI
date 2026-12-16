// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `DVPY` 载荷文件（P7-A2 / 设计 §3.5）
//
// ```
// offset 0   4   magic "DVPY"
// offset 4   2   version (u16 LE, = 1)
// offset 6   2   elem_size (u16 LE, = 8)
// offset 8   8   element_count (u64 LE)
// offset 16      data（count × f64 LE）
// 末尾       4   crc32（IEEE，覆盖 offset 0 到载荷结束）
// ```
//
// ## 为什么 CRC 在末尾
//
// 写完才知道校验值。放头部就得"先写头、回头改头"，中途崩溃会留下**CRC 正确但内容
// 错误**的半个文件——比没有校验更糟：它会被当成好文件读进图里。
//
// ## 为什么载荷里不放元数据
//
// 元数据的唯一真值来源是数据库（`result_outputs` 行）。载荷是"哑块"，只有形状与
// 校验。放了元数据就有两个真值来源，而它们一定会分叉。
//
// ## 为什么写要 tmp → fsync → rename
//
// 三步缺一不可：
//   * 没有 tmp：写到一半崩溃，正式文件名下就是一个半截文件；
//   * 没有 fsync：rename 成功了，但内容还在页缓存里，断电后文件是空的；
//   * 没有 rename：读者可能读到"正在写"的文件（长度字段对、内容还没落）。
//
// **这里只负责"一个载荷文件怎么安全落地"**。多个载荷 + 数据库行的一致性由
// `ResultRepository` 的事务与启动恢复负责（§5.2 / §5.9）。

#pragma once

#include "dva/store/Database.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace dva {
namespace store {

/// 崩溃注入点（**只给测试用**）。
///
/// 为什么放在这里而不是"让调用方 return false 模拟"：设计 §5.9 要求真 kill——
/// 进程被 `_Exit` 掉之后**没有任何清理代码有机会执行**，这正是要验的前提。
/// 用返回值模拟，测到的是"我们写了清理代码"，不是"崩溃后数据仍然自洽"。
///
/// 生产路径永远传 `kNone`；`ResultRepository::insert` 把它透传下来。
enum class CrashPoint {
    kNone,
    kAfterTemp, ///< 临时文件已 fsync、还没 rename
    kAfterRename, ///< 正式载荷已就位、还没插行
    kAfterInsert, ///< 行已插入、事务还没提交
    kAfterCommit, ///< 已提交
};

struct PayloadInfo
{
    std::uint64_t count = 0; ///< 元素个数（f64）
    std::uint32_t crc32 = 0; ///< 文件尾的校验值
    std::uint64_t bytes = 0; ///< 文件总字节（16 + count*8 + 4）
};

/// IEEE 802.3 CRC32（与 zlib 同多项式 0xEDB88320，初值/异或均为 0xFFFFFFFF）。
///
/// 自己实现而不是引 zlib：一个 1 KB 的表 + 10 行循环，换掉一个依赖。
/// 与 `tools/dump_dvpy.py` 的 Python 实现互证（两份独立实现，同一个 bug 不会同时出现）。
std::uint32_t crc32_ieee(const void *data, std::size_t bytes);

/// 原子写入：`<path>.tmp` → fsync → rename 到 `<path>`。
///
/// `data` 为空且 `count == 0` 时写一个空载荷（合法的"无数据"表示，与"文件不存在"不同）。
StoreError write_payload(const std::string &utf8_path, const double *data, std::size_t count,
                         PayloadInfo *info, CrashPoint crash = CrashPoint::kNone);

/// 读并校验。任何一项不符都返回 `code::kPayloadBad`（不是 `kCorrupt`：那是数据库的错误码）。
StoreError read_payload(const std::string &utf8_path, std::vector<double> *out, PayloadInfo *info);

} // namespace store
} // namespace dva
