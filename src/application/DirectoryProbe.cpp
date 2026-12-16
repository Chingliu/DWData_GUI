// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `IDirectoryProbe` 的 `std::filesystem` 实现（P5-S2-02）。
//
// ## mtime 为什么要取整到微秒
//
// C++17 没有 `clock_cast`，`file_time_type` 的纪元**未定义**（libstdc++ 与 MSVC
// 不同），所以换算到 unix 时间只能用"两个时钟的当前值相减"这个标准绕法。
//
// ★ 这里曾经写过一个**错的结论**，2026-10-28 被实测推翻，记在这里免得再犯：
//   原文说"取整到微秒把噪声压到远低于任何真实文件系统的 mtime 粒度"。
//   事实是取整**压不掉**噪声，只降低了它命中的概率。两次 `now()` 之间差几十
//   纳秒，只要换算结果落在微秒边界附近，取整就会在相邻两个微秒值之间跳——
//   同一个未改动的文件报出两个不同的 mtime，概率约 5%。
//   而 `decide()` 拿 mtime 相等当"文件没变"的判据，跳一次就判"还在写"。
//
// 真正起作用的是 `file_epoch_offset_ns()`：把那个纪元差当**平台常量**只采一次。
// 常量偏差不影响"变没变"的判断，随调用抖动的噪声才会。取整到微秒保留，
// 但它是"顺带收敛"，不是解决办法。

#include "dva/application/ports/DirectoryProbe.h"

#include "dva/application/PathText.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <system_error>

namespace dva {
namespace application {

namespace {

namespace fs = std::filesystem;

/// `file_clock` 与 `system_clock` 的纪元差，**只采样一次**。
///
/// C++17 没有 `clock_cast`，`file_time_type` 的纪元未定义（libstdc++ 与 MSVC
/// 不同），只能靠"两个时钟的当前值相减"求这个差。关键是：这个差是**平台常量**，
/// 不是每次都要重新测的量。
///
/// 每调用一次就重采样一次，就会把两次 `now()` 之间几十纳秒的间隔当成噪声注入
/// 结果——同一个**没被改动**的文件于是会报出两个不同的 mtime。实测抖动 1 µs，
/// 命中率约 5%（`scenario_s2_test.cpp` 的 stat 自检断言在 8 份文件 × 16 轮里
/// 稳定抓到）。而 `FileAdmission::decide()` 正是用
/// `cand.mtime_unix_ns != observe.mtime_unix_ns` 判断"文件还在变"——抖一次就判
/// 还在写，那个文件永远等不到稳定窗口，监控会话处理 0 个文件。
///
/// 只采一次得到的值带有一次性的几十纳秒偏差，但那是**常量偏差**：不影响
/// "同一个文件变没变"这个判断（NTFS 的 mtime 粒度是 100 ns），也不再随调用抖动。
std::int64_t file_epoch_offset_ns()
{
    static const std::int64_t kOffsetNs = [] {
        const auto sys = std::chrono::system_clock::now().time_since_epoch();
        const auto fil = fs::file_time_type::clock::now().time_since_epoch();
        const std::int64_t raw =
                std::chrono::duration_cast<std::chrono::nanoseconds>(sys).count()
                - std::chrono::duration_cast<std::chrono::nanoseconds>(fil).count();
        // **只采一次还不够**：这一次采样本身带约 1 µs 的误差（两次 now() 之间隔着
        // 一次系统调用），而它是**每个进程各自**的一次性误差。mtime 随后被向下
        // 取整到微秒，误差跨过微秒边界就换个值——同一个文件在两个进程里得到两个
        // `identity_key`。对齐到整秒把误差容限提到 0.5 s（详见头文件）。
        return snap_file_epoch_offset_ns(raw);
    }();
    return kOffsetNs;
}

/// 换算到 unix 微秒（见文件头）。
std::int64_t mtime_to_unix_us(const fs::path &p, std::error_code &ec)
{
    const fs::file_time_type ft = fs::last_write_time(p, ec);
    if (ec) {
        return 0;
    }
    const std::int64_t ft_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(ft.time_since_epoch()).count();
    const std::int64_t unix_ns = ft_ns + file_epoch_offset_ns();
    // 向下取整。`duration_cast` 是**向零**取整，对 1970 之前的负值会错一个单位，
    // 所以这里手动做 floor——mtime 现在不会是负数，但"现在不会"不是理由。
    std::int64_t us = unix_ns / 1000;
    if ((unix_ns % 1000) != 0 && unix_ns < 0) {
        --us;
    }
    return us;
}

std::string describe(const std::error_code &ec)
{
    return ec.message();
}

} // namespace

std::int64_t snap_file_epoch_offset_ns(std::int64_t measured_offset_ns)
{
    constexpr std::int64_t kSecondNs = 1000000000LL;
    // 四舍五入到最近的整秒。**不能**用截断：截断在正数上等价于向下取整，
    // 误差恒为负，而实测误差是双向的（两个 now() 谁先谁后不确定）。
    return ((measured_offset_ns + kSecondNs / 2) / kSecondNs) * kSecondNs;
}

bool NativeDirectoryProbe::exists(const std::string &dir, std::string *err)
{
    std::error_code ec;
    const bool ok = fs::is_directory(path_from_utf8(dir), ec);
    if (ec) {
        if (err != nullptr) {
            *err = "无法访问目录：" + describe(ec);
        }
        return false;
    }
    if (!ok && err != nullptr) {
        *err = "路径不是目录";
    }
    return ok;
}

std::vector<std::string> NativeDirectoryProbe::list(const std::string &dir, std::string *err)
{
    std::vector<std::string> out;
    std::error_code ec;
    fs::directory_iterator it(path_from_utf8(dir), ec);
    if (ec) {
        if (err != nullptr) {
            *err = "无法枚举目录：" + describe(ec);
        }
        return out;
    }
    const fs::directory_iterator end;
    for (; it != end; it.increment(ec)) {
        if (ec) {
            if (err != nullptr) {
                *err = "枚举中途失败：" + describe(ec);
            }
            break;
        }
        std::error_code fec;
        if (!it->is_regular_file(fec) || fec) {
            continue; // 目录/符号链接不参与准入（符号链接会让同一文件有两个路径）
        }
        out.push_back(path_to_utf8(it->path()));
    }
    // **排序**：目录枚举顺序不保证稳定，而 M1 的时间窗/顺序断言依赖它。
    // 不排序时"最后一个文件"会随文件系统实现变化——F-02 恰好要断言
    // "末位不构成豁免"，顺序不稳会让这条断言时绿时红。
    std::sort(out.begin(), out.end());
    return out;
}

bool NativeDirectoryProbe::stat_file(const std::string &path, FileStat *out, std::string *err)
{
    if (out == nullptr) {
        if (err != nullptr) {
            *err = "stat_file 需要非空输出";
        }
        return false;
    }
    *out = FileStat{};

    std::error_code ec;
    const fs::path p = path_from_utf8(path);
    const fs::file_status st = fs::status(p, ec);
    if (ec) {
        // ---- "不存在"是**正常结果**，不是错误 ----
        //
        // 这里曾经用 `fs::is_regular_file(p, ec)` 判：它对不存在的路径**会置 ec**，
        // 于是 ENOENT 走进"取不到"分支返回 false，与"权限/介质错误"完全同形。
        // 后果不是文案不好看，而是 `IngestionService` 里那条
        // `if (!st2.exists) → kChangedSinceAdmission（可重试）` **永远进不去**：
        // 文件在准入后被删，用户看到的是 `kInternal 读取文件属性失败`——
        // 一个不可重试的内部错误，而实际上重扫一次就好。
        //
        // 所以判据改成 `fs::status` + 单独识别 ENOENT：
        //   不存在   → 返回 **true**，`exists = false`（"查清楚了，它不在"）
        //   取不到   → 返回 false + 原因（权限、介质、路径非法）
        // 两者从返回值上就能分开，调用方不需要读错误文本。
        if (ec == std::errc::no_such_file_or_directory) {
            out->exists = false;
            return true;
        }
        if (err != nullptr) {
            *err = "无法读取文件属性：" + describe(ec);
        }
        return false;
    }
    if (!fs::is_regular_file(st)) {
        // 目录、符号链接、设备：参与准入的不是普通文件。
        // 同样不是错误——"查清楚了，它不该被当成数据文件"。
        out->exists = false;
        return true;
    }

    std::error_code sec;
    const std::uintmax_t size = fs::file_size(p, sec);
    if (sec) {
        if (err != nullptr) {
            *err = "无法读取文件大小：" + describe(sec);
        }
        return false;
    }
    std::error_code tec;
    const std::int64_t mtime_us = mtime_to_unix_us(p, tec);
    if (tec) {
        if (err != nullptr) {
            *err = "无法读取修改时间：" + describe(tec);
        }
        return false;
    }

    out->exists = true;
    out->size = static_cast<std::uint64_t>(size);
    out->mtime_unix_ns = mtime_us * 1000LL;
    // creation_unix_ns 留 0：std::filesystem 在 C++17 里**没有**创建时间接口，
    // 而且 §8.3.2 明令不得用它做去重（网络共享上常为 0）。
    out->creation_unix_ns = 0;
    return true;
}

bool NativeDirectoryProbe::try_open_read(const std::string &path, std::string *err)
{
    std::error_code ec;
    // 用 `std::ifstream` 而不是 filesystem：`fs::exists` 只查元数据，
    // "存在但打不开"（权限、被独占、介质错误）它答不出来，而后者正是
    // 半成品文件最常见的形态。
    std::ifstream in(path_from_utf8(path), std::ios::binary);
    if (!in) {
        if (err != nullptr) {
            *err = "文件存在但无法打开（权限或被占用）";
        }
        return false;
    }
    // 读一个字节确认不是"能打开但读不了"（网络共享断开时常出现）。
    char probe = 0;
    in.read(&probe, 1);
    if (in.bad()) {
        if (err != nullptr) {
            *err = "文件可打开但读取失败";
        }
        return false;
    }
    return true;
}

} // namespace application
} // namespace dva
