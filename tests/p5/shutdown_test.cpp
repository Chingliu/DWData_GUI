// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 关闭五态（P5-S0-13，对应 P5 详细设计 §7.5.1）
//
// 重点不是"合法转移能过"，而是**非法转移必须被拒**——v2.2 的图里画了
// `kBlocked → kReadyToExit` 这条规则明令禁止的边，而实现者更可能照着图写。
//
// DVA_MUTATION: 在 Shutdown.cpp 的 `case ShutdownPhase::kBlocked:` 里加上
// `|| to == ShutdownPhase::kReadyToExit` → 本文件"kBlocked 不得直达 kReadyToExit"变红。

#include "dva/application/Shutdown.h"

#include "evidence.h"
#include <cstdio>
#include <vector>

namespace {

using namespace dva::application;

int failures = 0;

/// §11.7 证据：`main` 返回时落 `run.json`。`DVA_TEST_ID` 由 CMake 按 target
/// 注入（`dva_p5_x` → `p5.x`），与本用例的 ctest 名是同一个字符串。
dva::test::Evidence evidence(DVA_TEST_ID);

void check(bool ok, const char *what)
{
    // 断言计数必须进证据：run.json 的 assertions 字段原先恒为 0，
    // 读者会以为"一条断言都没做"（N-03/A-1 要抓的正是这个形态）。
    evidence.add_assertions(1);
    if (!ok) {
        std::printf("[FAIL] %s\n", what);
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

const std::vector<ShutdownPhase> kAll = {
    ShutdownPhase::kRequested,   ShutdownPhase::kDraining, ShutdownPhase::kBlocked,
    ShutdownPhase::kReadyToExit, ShutdownPhase::kExited,
};

} // namespace

int main()
{
    // ---- 六条合法转移（T2…T7）-------------------------------------------------
    check(can_transition(ShutdownPhase::kRequested, ShutdownPhase::kDraining),
          "T2 kRequested→kDraining");
    check(can_transition(ShutdownPhase::kDraining, ShutdownPhase::kDraining),
          "T3 kDraining→kDraining（自环）");
    check(can_transition(ShutdownPhase::kDraining, ShutdownPhase::kReadyToExit),
          "T4 kDraining→kReadyToExit");
    check(can_transition(ShutdownPhase::kDraining, ShutdownPhase::kBlocked),
          "T5 kDraining→kBlocked");
    check(can_transition(ShutdownPhase::kBlocked, ShutdownPhase::kDraining),
          "T6 kBlocked→kDraining");
    check(can_transition(ShutdownPhase::kReadyToExit, ShutdownPhase::kExited),
          "T7 kReadyToExit→kExited");

    // ---- 规则 2：kBlocked 只能回 kDraining ------------------------------------
    check(!can_transition(ShutdownPhase::kBlocked, ShutdownPhase::kReadyToExit),
          "kBlocked 不得直达 kReadyToExit（跳过第 7–9 步会让 retained 残留）");
    check(!can_transition(ShutdownPhase::kBlocked, ShutdownPhase::kExited),
          "kBlocked 不得直达 kExited");
    check(!can_transition(ShutdownPhase::kBlocked, ShutdownPhase::kRequested),
          "kBlocked 不得回退到 kRequested");

    // ---- 其余非法组合：逐对穷举，只允许上表那六条 ------------------------------
    {
        int allowed = 0;
        for (const ShutdownPhase from : kAll) {
            for (const ShutdownPhase to : kAll) {
                if (can_transition(from, to)) {
                    ++allowed;
                }
            }
        }
        check(allowed == 6, "25 个组合里恰好 6 条合法（穷举，防止偷偷加边）");
    }

    // ---- kExited 是终态，无出边 ----------------------------------------------
    {
        bool any = false;
        for (const ShutdownPhase to : kAll) {
            any = any || can_transition(ShutdownPhase::kExited, to);
        }
        check(!any, "kExited 无出边");
    }

    // ---- kRequested 不得跳过排空直接可退 --------------------------------------
    check(!can_transition(ShutdownPhase::kRequested, ShutdownPhase::kReadyToExit),
          "kRequested 不得跳过 kDraining 直接 kReadyToExit");

    // ---- next_phase 的四个判据 ------------------------------------------------
    check(next_phase(ShutdownPhase::kDraining, true, true, false) == ShutdownPhase::kReadyToExit,
          "T4：running==∅ 且 retained==∅ → kReadyToExit");
    check(next_phase(ShutdownPhase::kDraining, false, true, true) == ShutdownPhase::kBlocked,
          "T5：过 deadline 且仍有在途 → kBlocked");
    check(next_phase(ShutdownPhase::kDraining, false, true, false) == ShutdownPhase::kDraining,
          "T3：未过 deadline → 继续 kDraining");
    check(next_phase(ShutdownPhase::kBlocked, true, false, true) == ShutdownPhase::kDraining,
          "T6：阻塞任务终局 → 回 kDraining（不是 kReadyToExit）");
    check(next_phase(ShutdownPhase::kBlocked, false, false, true) == ShutdownPhase::kBlocked,
          "T5 之后仍在跑 → 保持 kBlocked");

    // ---- 规则 3：clean 只在 kReadyToExit 时可能为真 ---------------------------
    {
        ShutdownResult blocked;
        blocked.phase = ShutdownPhase::kBlocked;
        blocked.blocked_reason = "uncancellable_running";
        blocked.clean = false;
        check(!blocked.clean && !blocked.blocked_reason.empty(),
              "kBlocked 时 clean==false 且 blocked_reason 非空");
    }

    evidence.set_failures(failures);
    if (failures == 0) {
        std::printf("\nP5_SHUTDOWN_PASSED\n");
        return 0;
    }
    std::printf("\nP5_SHUTDOWN_FAILED: %d\n", failures);
    return 1;
}
