// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 关闭五态（P5-S0-13，对应 P5 详细设计 §7.5.1）
//
// 这个文件只有两张表，但它是"关闭受阻可见"的唯一判据来源。图与规则曾经互相
// 矛盾（v2.2 画了 kBlocked → kReadyToExit 的边），所以判据只认这里的表，
// 不认任何注释里的箭头。

#include "dva/application/Shutdown.h"

namespace dva {
namespace application {

const char *to_string(ShutdownPhase phase) noexcept
{
    switch (phase) {
    case ShutdownPhase::kRequested:
        return "kRequested";
    case ShutdownPhase::kDraining:
        return "kDraining";
    case ShutdownPhase::kBlocked:
        return "kBlocked";
    case ShutdownPhase::kReadyToExit:
        return "kReadyToExit";
    case ShutdownPhase::kExited:
        return "kExited";
    }
    return "kRequested";
}

bool can_transition(ShutdownPhase from, ShutdownPhase to) noexcept
{
    switch (from) {
    case ShutdownPhase::kRequested:
        return to == ShutdownPhase::kDraining; // T2
    case ShutdownPhase::kDraining:
        // T3 自环（有任务终局但仍有在途）、T4 可退、T5 受阻
        return to == ShutdownPhase::kDraining || to == ShutdownPhase::kReadyToExit
                || to == ShutdownPhase::kBlocked;
    case ShutdownPhase::kBlocked:
        // T6：**只能**回到 kDraining。阻塞解除即置 kReadyToExit 等于跳过第 7–9 步，
        // retained 会残留、clean 会错报为真。
        return to == ShutdownPhase::kDraining;
    case ShutdownPhase::kReadyToExit:
        return to == ShutdownPhase::kExited; // T7
    case ShutdownPhase::kExited:
        return false; // 终态，无出边
    }
    return false;
}

ShutdownPhase next_phase(ShutdownPhase current, bool running_empty, bool retained_empty,
                         bool deadline_reached) noexcept
{
    switch (current) {
    case ShutdownPhase::kRequested:
        // T2：排空流程一旦启动就离开 kRequested。是否"启动"由调用方决定，
        // 本函数只回答"进入排空后应该停在哪"。
        return ShutdownPhase::kDraining;
    case ShutdownPhase::kDraining:
        if (running_empty && retained_empty) {
            return ShutdownPhase::kReadyToExit; // T4
        }
        if (deadline_reached && !running_empty) {
            return ShutdownPhase::kBlocked; // T5
        }
        return ShutdownPhase::kDraining; // T3
    case ShutdownPhase::kBlocked:
        // T6：阻塞任务终局后回到 kDraining，由调用方重走第 7–9 步再判 T4。
        if (running_empty) {
            return ShutdownPhase::kDraining;
        }
        return ShutdownPhase::kBlocked;
    case ShutdownPhase::kReadyToExit:
    case ShutdownPhase::kExited:
        return current; // T7 由退出路径显式触发，不由本函数推导
    }
    return current;
}

} // namespace application
} // namespace dva
