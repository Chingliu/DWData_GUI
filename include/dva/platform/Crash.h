// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
#pragma once

// 崩溃转储（T-ENG-050，AGENTS §17.3）。
//
// 策略（framework-design v1.3 §4.6 / engineering-baseline §7）：
//   Windows：进程内 SetUnhandledExceptionFilter → MiniDumpWriteDump（本文件）；
//            `dva-watchdog` 外部兜底（栈溢出/堆损坏时崩溃线程自身不可靠）；
//            WER LocalDumps 是系统级最后一道（注册表配置，随发布包文档走）。
//   Linux：  信号处理器只写"最后遗言"（async-signal-safe，预打开 fd + write）；
//            core dump 交给 systemd-coredump / kernel core_pattern（OS 级，不重复造）。
//
// 两条硬规则：
//   - 崩溃路径上**禁止**调用 dva::log（堆可能已损坏，async logger 会死锁或二次崩）；
//     本文件只用预打开的 fd / Win32 API 直接写。
//   - dump 文件名 = <kind>-<build_id>-<UTC 基本格式时间戳>-<pid>[-<序号>].dmp，
//     使 dump 能与同次构建的 exe/PDB 对齐（manifest 由 dva-cli diag bundle 完成，
//     T-ENG-051）。crash dump 的时间戳是**会话启动**时刻（install 期生成），
//     hang dump 是转储时刻。Windows 崩溃路径不格式化字符串：三条路径在 install 期预生成。

namespace dva {
namespace platform {

// 安装崩溃处理器。crash_dir 是转储与最后遗言的目录（相对/绝对均可）。
// 尽力而为：目录建不出来时返回 false，进程照常运行——崩溃处理器装不上
// 不该阻止启动，但调用方要能看到（stdout/日志各记一条）。
// 幂等：重复调用以后一次为准。
bool install_crash_handler(const char *crash_dir) noexcept;

// 供 watchdog 与测试复用的外部转储：对**另一个**进程做 MiniDump（仅 Windows；
// 其它平台返回 false）。pid 是目标进程，out_path 是 .dmp 输出文件。
bool write_external_dump(unsigned long pid, const char *out_path) noexcept;

// 供 watchdog 的 --monitor 模式判定心跳超时；也是最后遗言里记录的统一格式。
// 返回写出的字节数（0 = 失败）。
unsigned long write_last_words(const char *crash_dir, const char *reason) noexcept;

// ---------------------------------------------------------------- watchdog 外部兜底（仅 Windows）
//
// 进程内的 SEH 钩子有个天花板：栈溢出、堆损坏、或"没崩但挂死"的时候，
// 崩溃线程自己调 MiniDumpWriteDump 不可靠。所以外部再放一个独立进程：
// 它盯着本进程的心跳文件，超时就对**活进程**做一次外部转储。
//
// 用法（宿主）：
//     platform::start_watchdog({watchdog_exe, "crash", 5000});
//     // GUI 构建：QApplication 之后由 **UI 线程的 QTimer** 每 1s 打一次
//     ... 长耗时操作在循环里自行打点 ...
//     platform::stop_watchdog();
//
// 心跳的语义：**必须由被监控的那条线程持续驱动**。GUI 宿主用 UI 线程的
// QTimer，于是只有「UI 线程卡住」才会停跳；只在阶段边界打点会把"等人点登录"
// 这种正常空闲在 stale_ms 后误判成挂死（2026-11-13 实测 82/82 次启动全中）。
// watchdog 转储后不退出：冷却期内不重复转储，心跳恢复后重新布防。
struct watchdog_options
{
    const char *exe_path = nullptr; // dva_watchdog 可执行文件的完整路径
    const char *out_dir = nullptr; // 转储落盘目录（与 crash_dir 一致即可）
    int stale_ms = 5000; // 心跳超过这个时长没更新即转储
    int cooldown_ms = 60000; // 持续挂死时两次转储的最小间隔（毫秒）
};

// 拉起 watchdog（monitor 模式）。失败返回 false 并保持宿主可用——
// 外部兜底装不上是能力降级，不是启动失败。
bool start_watchdog(const watchdog_options &options) noexcept;

// 更新心跳（无 watchdog 时是空操作，可无条件调用）。
void beat_watchdog() noexcept;

// 删除心跳文件并等待子进程退出。可重复调用。
void stop_watchdog() noexcept;

} // namespace platform
} // namespace dva
