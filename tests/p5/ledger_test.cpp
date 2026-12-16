// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 资源账本（P5-S0-14，对应 P5 详细设计 §6.7.2 / §6.7.5、F-30 / F-48）
//
// 这组用例证明三件事：
//   I-A 不可超卖：两个"同时"申请的请求不会都通过；
//   I-B 预留与实占互斥计量，commit 之后 release 能回到零；
//   I-C kReclaimable 是影子计数，**不进** used_total（否则同一批字节计两次）。
//
// 关于 F-30 的数字：设计写"两个 400 MB × 预算 1 GB → 第二个必须被拒"，
// 但 400+400 = 800 MB < 1 GB，这条断言在任何正确实现上都不可能成立。
// 这里保留 400 MB 的用例（证明"都该通过"），并用 2×600 MB 覆盖它真正想证明的
// 性质——**并发接纳不超卖**。差异已登记到实施计划 §9.3。
//
// DVA_MUTATION: 把 Resource.cpp 的 `if (bytes > remain)` 改成 `if (false)` → 超卖用例变红。

#include "dva/application/Resource.h"

#include "evidence.h"
#include <cstdint>
#include <cstdio>
#include <utility>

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

constexpr std::uint64_t kMiB = 1024ull * 1024ull;
constexpr std::uint64_t kGiB = 1024ull * kMiB;

} // namespace

int main()
{
    // ---- 400 MB × 2 / 预算 1 GB：两个都合法，第三个被拒 ----------------------
    {
        ResourceLedger ledger(kGiB);
        auto a = ledger.reserve(400 * kMiB, ResourceClass::kParseResident);
        auto b = ledger.reserve(400 * kMiB, ResourceClass::kParseResident);
        auto c = ledger.reserve(400 * kMiB, ResourceClass::kParseResident);

        check(a.has_value(), "400 MB 第一笔预留通过");
        check(b.has_value(), "400 MB 第二笔预留通过（800 MB <= 1 GB，F-30 原文数字与预算不符）");
        check(!c.has_value(), "第三笔 400 MB 被拒（1200 MB > 1 GB）");
        check(ledger.invariant_holds(), "I-A：used+reserved <= budget 恒成立");
    }

    // ---- 真正的超卖防线：2 × 600 MB / 预算 1 GB → 第二个必须被拒 -------------
    {
        ResourceLedger ledger(kGiB);
        auto first = ledger.reserve(600 * kMiB, ResourceClass::kExecInput);
        auto second = ledger.reserve(600 * kMiB, ResourceClass::kExecInput);
        check(first.has_value(), "600 MB 第一笔通过");
        check(!second.has_value(), "600 MB 第二笔被拒（并发接纳不超卖）");
    }

    // ---- commit 按实测、release 回到零 --------------------------------------
    {
        ResourceLedger ledger(kGiB);
        {
            auto t = ledger.reserve(400 * kMiB, ResourceClass::kQueuedReserve);
            check(t.has_value(), "reserve 成功");
            ledger.commit(*t, 380 * kMiB); // 实测小于估算

            const LedgerSnapshot s = ledger.snapshot();
            check(s.reserved[static_cast<std::size_t>(ResourceClass::kQueuedReserve)] == 0,
                  "commit 后 reserved 归零（I-B：不两边都算）");
            check(s.used[static_cast<std::size_t>(ResourceClass::kQueuedReserve)] == 380 * kMiB,
                  "commit 后 used == 实测值");
            check(s.reserved_total == 0 && s.used_total == 380 * kMiB, "总量与分类计数一致");
        } // 票析构 → 自动 release

        const LedgerSnapshot after = ledger.snapshot();
        check(after.used_total == 0 && after.reserved_total == 0, "票析构后账本归零（RAII）");
        check(ledger.invariant_holds(), "归零后不变量仍成立");
    }

    // ---- transfer：总量不变、类别对、非法组合被拒 ----------------------------
    {
        ResourceLedger ledger(kGiB);
        auto cand = ledger.reserve(1000, ResourceClass::kCandidateOutput);
        ledger.commit(*cand, 900);
        const LedgerSnapshot before = ledger.snapshot();

        auto published = ledger.transfer(*cand, ResourceClass::kPublishedResult, 900);
        check(published.has_value(), "kCandidateOutput → kPublishedResult 合法");
        check(!cand->owns, "源票交出所有权（owns=false，防二次释放）");

        const LedgerSnapshot after = ledger.snapshot();
        check(after.used_total == before.used_total, "转移前后 used_total 不变（F-48 ②）");
        check(after.used[static_cast<std::size_t>(ResourceClass::kCandidateOutput)] == 0,
              "源类清零");
        check(after.used[static_cast<std::size_t>(ResourceClass::kPublishedResult)] == 900,
              "目标类等于实占");

        auto parse = ledger.reserve(100, ResourceClass::kParseResident);
        check(!ledger.transfer(*parse, ResourceClass::kExecInput, 100).has_value(),
              "kParseResident → kExecInput 被拒（不同物理对象不能互相顶账）");
        check(parse->owns, "非法转移不得消耗源票（不做部分转移）");
    }

    // ---- 引用归零 → 可回收是影子计数，不进 used_total -----------------------
    {
        ResourceLedger ledger(kGiB);
        auto t = ledger.reserve(900, ResourceClass::kPublishedResult);
        ledger.commit(*t, 900);

        ledger.on_result_ref_zero(900);
        const LedgerSnapshot s = ledger.snapshot();
        check(s.used_total == 0, "引用归零后 used_total 扣除");
        check(s.reclaimable == 900, "reclaimable 记录 900（F-48 ③）");
        check(s.used_total + s.reserved_total <= s.budget_total, "影子计数不进预算");

        ledger.on_actually_freed(900);
        check(ledger.snapshot().reclaimable == 0, "物理释放后 reclaimable 归零");
        // 票析构时 used 已是 0，减到 0 为止（不允许下溢成天文数字）。
        check(ledger.snapshot().used_total == 0, "延迟释放的票不会把账本减成负数");
    }

    // ---- 票只可移动：移动之后原票不再持有额度 ------------------------------
    {
        ResourceLedger ledger(kGiB);
        auto a = ledger.reserve(100, ResourceClass::kExecScratch);
        check(static_cast<bool>(*a), "原票持有额度");

        auto b = std::move(*a);
        check(!static_cast<bool>(*a), "移动后源票不再持有（否则两次释放）");
        check(static_cast<bool>(b), "目标票持有额度");

        const LedgerSnapshot s = ledger.snapshot();
        check(s.reserved_total == 100, "移动过程中没有提前释放（额度仍在）");
    }

    evidence.set_failures(failures);
    if (failures == 0) {
        std::printf("\nP5_LEDGER_PASSED\n");
        return 0;
    }
    std::printf("\nP5_LEDGER_FAILED: %d\n", failures);
    return 1;
}
