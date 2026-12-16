// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 关闭控制器（P5-S1-07，对应 P5 详细设计 §7.5 / §7.5.1 / §10.13、ADR-P5-I）
//
// ## 顺序不可交换（§7.5）
//
// v2.0 的顺序是"等到期限 → 关 reader/删临时文件 → 再检查有没有阻塞"。这在语义上
// 是错的：**期限到了不等于资源安全**。m2c 算子 28/28 不可取消，到期限时它仍在读写
// 输入缓冲；此时 `close_readers()` 会关掉它正在用的文件句柄，`remove_temp_files()`
// 会删掉它可能引用的中间文件——这是 UAF 的直接来源，比"关不掉程序"严重得多。
//
// 所以九步的骨架是：**先判谁还在用，再决定释放什么**。
//
// ## `kBlocked` 是稳定状态，不是终态（§7.5.1 规则 1/2）
//
// 它表示"应用不能安全退出"，UI 必须显示阻塞清单。最后一个阻塞任务终局后必须
// **回到 `kDraining` 重走第 7–9 步**，然后才可能进 `kReadyToExit`。
// **不存在 `kBlocked → kReadyToExit` 这条边**——若实现成"阻塞解除即置可退出"，
// 等价于跳过 T6 的资源重判，`retained` 会残留、`clean` 会错报为真。
//
// ## S1 的两处缝（不是遗漏，是切片边界）
//
// * 资源登记：S1 没有 reader / 租约 / 临时文件（那是 S2/S3），所以第 7/8 步的
//   "谁被引用着"由 `IRetentionProbe` 提供。S1 的默认实现恒为空 → 第 7 步无事可做，
//   这是**如实**的，不是"假装清理完了"。
// * 阻塞解除通知：S1 用轮询（`block_poll_ms`）等阻塞任务终局，S6 接
//   `TaskManager` 的完成通知。轮询有 `hard_stop_ms` 兜底，不会无限等。

#pragma once

#include "dva/application/EventBus.h"
#include "dva/application/Scheduler.h"
#include "dva/application/Shutdown.h"
#include "dva/application/TaskManager.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DiagnosticsSink.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace dva {
namespace application {

/// 第 7/8 步的"谁还被引用着"。S2/S3 的实现会列出 reader / 租约 / 临时文件；
/// S1 的 `EmptyRetentionProbe` 恒为空——**不能**把"没有资源"说成"资源已清"。
struct IRetentionProbe
{
    virtual ~IRetentionProbe() = default;

    /// `refcount > 0` 的资源。它们**一律保留**并进 `ShutdownResult::retained`。
    virtual std::vector<ResourceLease> retained() = 0;

    /// 释放全部零引用资源（第 7/8 步的"只释放零引用"）。返回释放个数。
    virtual std::size_t release_zero_ref() = 0;
};

class EmptyRetentionProbe final : public IRetentionProbe
{
public:
    std::vector<ResourceLease> retained() override { return {}; }
    std::size_t release_zero_ref() override { return 0; }
};

class ShutdownController
{
public:
    struct Config
    {
        /// 第 5 步的期限：超过它仍有在途 → 进 `kBlocked`。
        std::int64_t drain_deadline_ms = 5000;
        /// `kBlocked` 期间轮询阻塞任务的间隔（真实时间，不是虚拟时钟）。
        std::int64_t block_poll_ms = 2;
        /// 兜底：`kBlocked` 最多等这么久就如实返回（**不强行清理**）。
        std::int64_t hard_stop_ms = 60000;
    };

    struct SubmitGate
    {
        bool accepted = false;
        std::string code; // "ok" | "shutting_down"
    };

    /// 两个重载而不是 `Config config = Config{}`：`Config` 带 NSDMI，GCC 9.3 拒绝在
    /// 类内默认实参里构造它（MSVC 放行）。麒麟是目标平台，写成可移植形式。
    ShutdownController(TaskManager &tasks, IClock &clock, Scheduler *scheduler = nullptr,
                       EventBus *bus = nullptr, IRetentionProbe *retention = nullptr,
                       IDiagnosticsSink *diag = nullptr);
    ShutdownController(TaskManager &tasks, IClock &clock, const Config &config,
                       Scheduler *scheduler = nullptr, EventBus *bus = nullptr,
                       IRetentionProbe *retention = nullptr, IDiagnosticsSink *diag = nullptr);

    /// 第 1 步：关闭接纳门。此后 `gate()` 一律返回 `shutting_down`。
    /// **可以提前调用**（收到关闭信号时），`run()` 会再次确保它是关的。
    void request();

    /// 跑完九步。**可重入一次**：若上次返回 `kBlocked`，再调一次会重走第 6–9 步
    /// （这正是 F-50 ② 要证明的"自动重评估"——S1 的 `run()` 内部已经循环，
    /// 这里保留再次调用的能力给"UI 重新点关闭"的场景）。
    ShutdownResult run();

    /// 接纳门状态。M5 的 `submit()` 第一步就该问它。
    SubmitGate gate() const;

    ShutdownPhase phase() const;

private:
    bool any_running() const;
    std::vector<BlockedTask> collect_blocked() const;
    void wait_ms(std::int64_t ms) const;

    /// F-38：关闭开始时**在途**的那些任务里，有没有以 `worker_crashed` 终结的。
    ///
    /// 为什么必须由关闭控制器自己判、而不是信任"任务都终局了所以干净"：
    /// 崩溃的任务**是终态**，它在 `blocked` 与 `retained` 里都不出现，
    /// 于是 `blocked.empty() && retained.empty()` 会成立、`clean` 会报真——
    /// 这就是"把 worker 崩溃记成正常关闭"。§7.4 明令"用户取消与 worker 崩溃
    /// 必须分开诊断"，`Cancelled` 与 `clean=true` 是两种最常见的伪装。
    ///
    /// 判据只看**关闭开始时在途**的任务（`inflight`），不看历史失败：
    /// 否则上一次崩溃会让之后每一次关闭都报不干净，那时 `clean` 就失去了区分力。
    bool any_worker_crash(const std::vector<TaskId> &inflight) const;

    /// 记住结论并返回。SC-11 ④ 要求"第二次关闭立即返回**同一**结果"——
    /// 若第二次重算，`clean` / `blocked_reason` / `retained` 都可能因为
    /// 期间发生的事（例如 worker 崩溃）与第一次不同，"幂等"就成了"再算一次"。
    ShutdownResult remember(ShutdownResult result);

    TaskManager &tasks_;
    IClock &clock_;
    Config config_;
    Scheduler *scheduler_ = nullptr;
    EventBus *bus_ = nullptr;
    IRetentionProbe *retention_ = nullptr;
    IDiagnosticsSink *diag_ = nullptr;

    mutable std::mutex mu_;
    ShutdownPhase phase_ = ShutdownPhase::kRequested;
    bool accepting_ = true;
    std::int64_t started_ms_ = 0;
    /// 上次 `run()` 的结论（受 `mu_` 保护）。见 `remember()`。
    ShutdownResult last_;
    bool have_last_ = false;
};

} // namespace application
} // namespace dva
