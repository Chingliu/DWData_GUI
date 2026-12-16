// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 子进程派生 + 退出码回收（P5-S2，DEV-012 的"两段式打开"底座）。
//
// ## 为什么这在 platform 层
//
// 它只跟操作系统说话（`CreateProcessA` / `fork` + `execv`），既不认识
// `domain`、`bridge`，也不认识 `.dxd`。放这里才能被 app 层直接用，
// 而不用把 `bridge` 拖进 `application`（`dependency-rules.json` 里
// application 只能 include domain/application/store/std）。
//
// ## 为什么只回退出码，不回标准输出
//
// 唯一的用途是"这一次调用有没有把进程打死"。把 stdout 也接过来会诱使调用方
// 去解析文本，而**文本不是契约，退出码才是**。子进程的诊断自己写 stderr，
// 需要时人工看，不参与判定。
//
// ## 为什么"崩了"与"退出了"必须分开
//
// `kCrashed`（异常终止：访问违例 / 段错误 / 被 TerminateProcess / 超时被我们杀）
// 与 `kExited` 是两个不同的事实。把崩溃折成"退出码非 0"，调用方就分不清
// 「文件不合法」（该拒文件）和「读它的代码崩了」（该报产品缺陷）——
// 这两种处置完全不同，混在一起就会把一个供应商 bug 记到用户头上。

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace dva {
namespace platform {

enum class ProcessOutcome {
    kExited, ///< 子进程自己退出（退出码见 `exit_code`）
    kCrashed, ///< 异常终止：崩溃 / 被信号杀死 / 超时被本函数终止
    kSpawnFailed, ///< 根本没起来（找不到可执行文件、权限不足）
};

struct ProcessResult
{
    ProcessOutcome outcome = ProcessOutcome::kSpawnFailed;
    int exit_code = -1;
    /// 超时被本函数强制终止。与"自己崩了"分开，因为前者是**我们**下的手。
    bool timed_out = false;
    /// 面向现场的中文原因；`kExited` 时为空。
    std::string why;
};

/// 派生一个子进程并等它结束。参数按原样逐个传递（不经 shell，不做引号解析）。
///
/// `timeout_ms` 到期时子进程被强制终止，结果记 `kCrashed` + `timed_out = true`。
/// 超时必须存在：被调方是不可信的原生库，"它能崩"和"它能挂住"是同一类风险。
ProcessResult run_and_wait(const std::string &executable, const std::vector<std::string> &args,
                           std::uint64_t timeout_ms);

/// 与**当前可执行文件**同目录的兄弟可执行文件路径；找不到返回空串。
///
/// `stem` 是不带扩展名的名字（如 `"dva_dxd_rehearsal"`），**后缀由本函数补**：
/// 调用方是平台中立代码，不该知道 Windows 要 `.exe`、Linux 不要。
///
/// 为什么不用 `PATH`：产品是以目录形式分发的，`dva.exe` 旁边就有
/// `dva_dxd_rehearsal.exe`。走 `PATH` 会让"机器上恰好装了另一个版本"
/// 变成难以复现的诡异行为。
std::string sibling_executable(const std::string &stem);

} // namespace platform
} // namespace dva
