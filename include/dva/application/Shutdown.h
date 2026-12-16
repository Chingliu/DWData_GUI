// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 应用关闭五态（P5-S0-13，对应 P5 详细设计 §7.5 / §7.5.1 / ADR-P5-I）
//
// v2.1 只有 `kRequested` / `kCompleted`，而伪代码返回 `{phase: kCompleted,
// clean: false}` 同时要求"进程保持存活"——"已完成"却"还没结束"，调用方无法
// 据此决定能不能退。五态把"还在排空"和"已经放弃"分开。
//
// 关键规则（§7.5.1 规则 2）：**不存在 `kBlocked → kReadyToExit` 这条边**。
// 阻塞解除后必须回到 `kDraining` 重走第 7–9 步（释放零引用资源、重判 retained），
// 否则 retained 会残留、clean 会错报为真。

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace dva {
namespace application {

enum class ShutdownPhase {
    kRequested = 0, // 已收到关闭请求，尚未开始排空
    kDraining = 1, // 正在排空：已停生产者、已发取消请求、等待终局
    kBlocked = 2, // 排空超期且仍有不可取消任务在跑 → **进程必须存活**
    kReadyToExit = 3, // 无阻塞且资源已判定 → 可以退出
    kExited = 4, // 已退出（仅日志/审计，进程内不可观测）
};

const char *to_string(ShutdownPhase phase) noexcept;

struct BlockedTask
{
    std::uint64_t task_id = 0;
    std::string op_id;
    std::uint64_t running_ms = 0;
    std::vector<std::string> resource_classes; // "m2c_lease" / "sample_buffer" / ...
};

struct ResourceLease
{
    std::string kind; // "reader" | "plugin_lease" | "temp_file" | "buffer"
    std::string id;
    std::uint64_t bytes = 0;
    std::string reason_zh;
};

struct ShutdownResult
{
    ShutdownPhase phase = ShutdownPhase::kRequested;
    bool clean = false; // 仅当 phase==kReadyToExit 时为 true
    std::string blocked_reason; // "uncancellable_running" | "resource_retained" | ""
    std::vector<BlockedTask> blocked_tasks;
    std::vector<ResourceLease> retained;
    std::uint64_t elapsed_ms = 0;
};

/// 相位间转移的**唯一**判据表。六条合法转移（T2…T7）：
///
///   kRequested  → kDraining      （T2 启动排空）
///   kDraining   → kDraining      （T3 有任务终局但仍有在途，未过 deadline）
///   kDraining   → kReadyToExit   （T4 running==∅ 且 retained==∅）
///   kDraining   → kBlocked       （T5 过 deadline 且 running!=∅）
///   kBlocked    → kDraining      （T6 最后一个阻塞任务终局，必须重走第 7–9 步）
///   kReadyToExit→ kExited        （T7 退出路径完成）
///
/// T1（∅ → kRequested）是入口而不是相位间转移，由 `ShutdownController::request()`
/// 表达，不在本函数里。除此之外**全部非法**，尤其是 `kBlocked → kReadyToExit`。
bool can_transition(ShutdownPhase from, ShutdownPhase to) noexcept;

/// 只做"判据 → 目标相位"的推导，不碰任何资源（资源处置在 §10.13 的九步里）。
/// 返回 `kDraining` 表示"继续等"，`std::nullopt` 表示"条件不满足，不改相位"。
ShutdownPhase next_phase(ShutdownPhase current, bool running_empty, bool retained_empty,
                         bool deadline_reached) noexcept;

} // namespace application
} // namespace dva
