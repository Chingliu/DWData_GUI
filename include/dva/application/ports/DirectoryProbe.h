// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 目录/文件探测端口（P5-S2-02，对应 P5 详细设计 §A.6、§10.2、§10.3、F-01）
//
// ## 为什么 §A.6 的 `IDirectoryProbe` 不够用
//
// A.6 只给了 `exists(dir)` 与 `list(dir)`。但 M2 的准入判定要 `try_open_read(path)`，
// M3 的 T2/T3 夹逼要 `stat(path)` 拿到**准入时刻的 size + mtime 的当前值**。
// 两者都作用于**单个文件**，A.6 的两方法都作用于目录。
//
// 这里在同一个端口上补两个方法，而不是新开一个 `IFileProbe`：
//   - 目录与文件本来就是同一个事实源（`std::filesystem`），拆成两个端口会让
//     适配器里出现两份"路径规范化"逻辑；
//   - F-01（目录被移走再放回）与 F-33（文件在读期间被改写）**必须**用同一套
//     路径解析规则，否则"目录没了"与"文件没了"会给出互相矛盾的原因。
//
// ## `FileStat` 为什么不直接用 `std::filesystem::file_time_type`
//
// 领域侧只需要两个整数（size、mtime 纳秒），而 `file_time_type` 的纪元在
// C++17 里**未定义**（libstdc++ 与 MSVC 不同）。让纪元进到 `DiscoveryKey`
// 里，同一个文件在 Windows 与麒麟上就会算出不同的键——那正是 F-47
// "`key.str()` 前后逐字节相同"要防的反面。

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace dva {
namespace application {

/// 单个文件的元数据快照。`exists == false` 时其余字段无意义。
struct FileStat
{
    bool exists = false;
    std::uint64_t size = 0;
    std::int64_t mtime_unix_ns = 0;
    std::int64_t creation_unix_ns = 0; // 网络共享常为 0，**不得**用于去重（§8.3.2）
};

/// 目录与文件探测端口。实现方在 `src/application` 里用 `std::filesystem`
/// （`std` 属于 application 的合法依赖），需要注入故障时换实现即可。
struct IDirectoryProbe
{
    virtual ~IDirectoryProbe() = default;

    virtual bool exists(const std::string &dir, std::string *err) = 0;
    virtual std::vector<std::string> list(const std::string &dir, std::string *err) = 0;

    /// 取单个文件的 size/mtime。
    ///
    /// **"不存在"与"取不到"是两件事**，必须能从返回值上分开，不能靠读错误文本：
    ///   * 文件不存在 → 返回 **true** 且 `out->exists = false`
    ///     （"查清楚了，它不在"——文件被删/改名是正常结果）；
    ///   * 取不到（权限、介质、路径非法）→ 返回 **false** 且写 `err`。
    ///
    /// 为什么必须是 `true` + `exists=false` 而不是统一 false：
    /// `IngestionService` 的 T2 用 `if (!st2.exists) → kChangedSinceAdmission`
    /// （**可重试**）。两者都返回 false 时那条分支是死代码，用户看到的是
    /// `kInternal 读取文件属性失败`——一个不可重试的内部错误，
    /// 而实际上重扫一次就好。2026-10-28 实测确认过这条分支当时进不去。
    virtual bool stat_file(const std::string &path, FileStat *out, std::string *err) = 0;

    /// 试开一次只读句柄并立即关闭（`StabilityPolicy::require_readable` 用）。
    /// 只回答"现在能不能读"，不读内容、不留句柄。
    virtual bool try_open_read(const std::string &path, std::string *err) = 0;
};

/// `std::filesystem` 实现。
class NativeDirectoryProbe final : public IDirectoryProbe
{
public:
    bool exists(const std::string &dir, std::string *err) override;
    std::vector<std::string> list(const std::string &dir, std::string *err) override;
    bool stat_file(const std::string &path, FileStat *out, std::string *err) override;
    bool try_open_read(const std::string &path, std::string *err) override;
};

/// 把"`file_clock` 与 `system_clock` 的纪元差"对齐到整秒。
///
/// C++17 没有 `clock_cast`，那个差只能靠两次 `now()` 相减求出来；两次调用之间
/// 隔着一次系统调用，误差约 1 µs。而 `mtime_to_unix_us()` 随后把结果向下取整到
/// 微秒——误差只要跨过一个微秒边界，**同一个没被改动的文件**就会在不同进程里
/// 报出相差 1 µs 的 mtime，`DiscoveryKey`（`v1|path|size|mtime_ns`）随之分裂。
///
/// 2026-11-09 实测（`demo/share/my_data_zhongjian - 副本 (2) - 副本.dxd`）：
/// 磁盘真值 `…931567100`，15:17 的进程记成 `…567000`，15:29 的进程记成
/// `…566000`。同一个文件因此在"最近文件"里变成两行，其中一行还显示"待解析"。
///
/// 真实纪元差在 Windows 上是 1601→1970 的整数秒（`11644473600 s`），在 libstdc++
/// 上是 0——两者都是整秒，所以对齐到整秒能把它**精确还原**，同时把误差容限从
/// 1 µs 提到 0.5 s。若某个平台上的纪元差不是整秒，代价是一个**跨进程恒定**的
/// ≤0.5 s 偏差：不影响"同一个文件前后一致"，只影响绝对时刻的显示（本工程对外
/// 只显示 `discovered_unix_ns`，不显示 mtime）。
///
/// 公开（而不是留在匿名命名空间）是为了让这条不变量能被单测直接钉死：否则只能
/// 靠"起两个进程"来验，那是集成测试的成本。
std::int64_t snap_file_epoch_offset_ns(std::int64_t measured_offset_ns);

} // namespace application
} // namespace dva
