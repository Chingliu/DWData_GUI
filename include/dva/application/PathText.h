// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 路径文本的**唯一**编码约定（DEV-025）
//
// ## 问题
//
// 本工程 MSVC 带 `/utf-8`（`cmake/DvaOptions.cmake`），源码里的窄字符串字面量是
// **UTF-8 字节**；而 Windows 上 `std::filesystem::path(const std::string&)` 与
// `std::ifstream(const std::string&)` 都按 **ACP（简体中文 Windows 上是 GBK）**
// 解释这串字节。两者不一致时有两种后果：
//
//   1. 字节序列在 ACP 下**非法** → `MultiByteToWideChar` 失败 → CRT
//      `_invoke_watson` → `__fastfail` → **进程 0xC0000409 直接结束**
//      （不抛异常、来不及写日志、进不了崩溃处理）。实测：
//      `fs::path(root) / "先复制 再解析.dxd"` 必死，`/ fs::u8path("先复制 再解析.dxd")` 正常。
//   2. 字节序列在 ACP 下**合法但意思不同** → 落到一个**乱码文件名**上。
//      读写都用同一个错误解释时程序"能跑通"，只是文件名字节不对、跨机器不一致。
//      ——这种更危险：它不报错，测试也会绿。
//
// 现场文件名形如 `B790-XXX-耐久性试验_2025-06-09_153910.dxd`，所以这不是边角料。
//
// ## 约定
//
// **凡是跨越模块边界的 `std::string` 路径，一律是 UTF-8。**
// 转换只发生在文件系统边界，且只允许通过本文件的两个函数：
//
//   * `path_from_utf8(s)` —— UTF-8 文本 → `fs::path`（进入 `std::filesystem` / `fstream` 前）
//   * `path_to_utf8(p)`   —— `fs::path` → UTF-8 文本（离开文件系统、进入业务/JSON/日志前）
//
// **禁止**在业务代码里写 `fs::path(str)` / `std::ifstream(str)` / `path.string()`：
// 前两者按 ACP 解释，后者**产出** ACP 字节（`path::string()` 在 Windows 上是窄字符
// 转换，不是 UTF-8）。这三处正是 DEV-025 的全部入口。
//
// ## 为什么不是"全程宽字符"
//
// `std::wstring` 只在 Windows 上有意义，麒麟（GCC 9.3）上 `wchar_t` 是 4 字节、
// 且 `std::filesystem` 的原生编码是 UTF-8——全程宽字符会让跨平台代码出现两套分支。
// UTF-8 作为唯一交换格式，两端都由标准库负责转换。
//
// ## 失败语义
//
// `u8path` 在 C++17 没有 `error_code` 重载，遇到非法 UTF-8 会抛
// `filesystem_error`。本工程的两条约束要求这里**不能抛**：
//   * `ArchiveService` 声明"永不抛异常"；
//   * 一个文件名不该让整条流水线崩掉。
// 所以两个函数都在失败时返回**空**（空 `path` / 空 `string`），由调用方按
// "路径不可用"处理——比抛异常温和，比静默换成另一种解释诚实。

#pragma once

#include <filesystem>
#include <string>
#include <system_error>

namespace dva {
namespace application {

/// UTF-8 文本 → `fs::path`。非法 UTF-8 返回空 path（见文件头"失败语义"）。
inline std::filesystem::path path_from_utf8(const std::string &utf8)
{
    if (utf8.empty()) {
        return {};
    }
    try {
        return std::filesystem::u8path(utf8.begin(), utf8.end());
    } catch (const std::filesystem::filesystem_error &) {
        return {};
    }
}

/// `fs::path` → UTF-8 文本。转换失败返回空串（见文件头"失败语义"）。
inline std::string path_to_utf8(const std::filesystem::path &p)
{
    try {
        const std::string s = p.u8string();
        return s;
    } catch (const std::filesystem::filesystem_error &) {
        return {};
    }
}

/// 同上，但用 `/` 作分隔符（`generic` 形式）。
///
/// 用于**要跨模块比较或展示**的路径：`FileRow::path` 与 `FileRow::id` 都按
/// generic 形式拼，换成 `\` 会让"同一个文件的两个字符串"在 UI 上看起来不同，
/// 也会让 `id` 在 Windows/麒麟上不一致。
inline std::string path_to_utf8_generic(const std::filesystem::path &p)
{
    try {
        const std::string s = p.generic_u8string();
        return s;
    } catch (const std::filesystem::filesystem_error &) {
        return {};
    }
}

} // namespace application
} // namespace dva
