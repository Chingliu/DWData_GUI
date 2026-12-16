// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 批次计数与终态（P5-S0-10，对应 P5 详细设计 §3.3.1、F-08 的纯逻辑部分）
//
// 终态判定的顺序即优先级：先看"有没有被人叫停"，再看"结果好不好"。
// 顺序写反的后果不是数值错，而是用户取消一个还没成功的批次时看到"失败"，
// 让人以为系统故障。
//
// DVA_MUTATION: 把 Batch.cpp 里前两个 if 交换顺序 → "取消且无成功 → Cancelled" 变红。

#include "dva/application/Batch.h"

#include "evidence.h"
#include <cstdio>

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

BatchOutcome make(std::uint32_t planned, std::uint32_t accepted, std::uint32_t succeeded,
                  std::uint32_t failed, std::uint32_t cancelled, std::uint32_t rejected,
                  std::uint32_t skipped)
{
    BatchOutcome o;
    o.planned = planned;
    o.accepted = accepted;
    o.succeeded = succeeded;
    o.failed = failed;
    o.cancelled = cancelled;
    o.rejected = rejected;
    o.skipped = skipped;
    return o;
}

} // namespace

int main()
{
    // ---- 全成功 --------------------------------------------------------------
    {
        const BatchOutcome o = make(35, 35, 35, 0, 0, 0, 0);
        check(o.disposed(), "全成功：accepted+rejected+skipped == planned");
        check(o.all_succeeded(), "all_succeeded");
        check(o.finalize(false) == BatchState::kSucceeded, "全成功 → kSucceeded");
    }

    // ---- 部分成功（旧系统表达不了的那一种）----------------------------------
    {
        const BatchOutcome o = make(35, 35, 32, 3, 0, 0, 0);
        check(o.finalize(false) == BatchState::kPartiallySucceeded,
              "32 成功 3 失败 → kPartiallySucceeded");
        check(!o.all_succeeded(), "部分成功不得报成功");
    }

    // ---- 全部失败 ------------------------------------------------------------
    {
        const BatchOutcome o = make(35, 35, 0, 35, 0, 0, 0);
        check(o.finalize(false) == BatchState::kFailed, "全失败 → kFailed");
    }

    // ---- 全部被拒（F-09 的邻居：AllRejected）--------------------------------
    {
        const BatchOutcome o = make(35, 0, 0, 0, 0, 35, 0);
        check(o.disposed(), "全被拒：35 == 0+35+0");
        check(o.finalize(false) == BatchState::kFailed, "全被拒 → kFailed（不是 Cancelled）");
    }

    // ---- 取消：先看取消，再看结果 -------------------------------------------
    {
        const BatchOutcome none_ok = make(35, 10, 0, 0, 10, 0, 25);
        check(none_ok.finalize(true) == BatchState::kCancelled, "取消且无成功 → kCancelled");

        const BatchOutcome some_ok = make(35, 10, 4, 0, 6, 0, 25);
        check(some_ok.finalize(true) == BatchState::kPartiallySucceeded,
              "取消但已有成功 → kPartiallySucceeded（不得隐藏已成功结果）");
    }

    // ---- fail-fast 跳过的项计入 skipped，不触发 rejected -------------------
    {
        const BatchOutcome o = make(20, 5, 4, 1, 0, 0, 15);
        check(o.disposed(), "fail-fast：5+0+15 == 20");
        check(o.finalize(false) == BatchState::kPartiallySucceeded, "fail-fast 部分成功");
    }

    // ---- disposed() 的否定：还有计划项没着落 --------------------------------
    {
        const BatchOutcome o = make(35, 30, 30, 0, 0, 0, 0);
        check(!o.disposed(), "30+0+0 != 35 → 未处置完");
    }

    evidence.set_failures(failures);
    if (failures == 0) {
        std::printf("\nP5_BATCH_PASSED\n");
        return 0;
    }
    std::printf("\nP5_BATCH_FAILED: %d\n", failures);
    return 1;
}
