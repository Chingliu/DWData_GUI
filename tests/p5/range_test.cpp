// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 区间语义（P5-S0-11，对应 P5 详细设计 §4.2.1 的六个边界 + F-44/F-45/F-46 的单元版）
//
// 这组用例的价值全在"第 1 条"：v2.1 把 `start>0 && count==0` 判成非法，
// 而那正是"从第 N 点取到末尾"这个最常用写法。如果只测 `start=0`，缺陷永远不显形。
//
// DVA_MUTATION: 把 Range.cpp 的 `const std::uint64_t span = (count == 0) ? remain : count;`
// 改回 `if (count == 0 && start != 0) return {false,0,0,"InvalidRequest",...}` → 用例 1 变红。

#include "dva/application/Range.h"

#include "evidence.h"
#include <cstdint>
#include <cstdio>
#include <string>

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

bool contains(const std::string &haystack, const char *needle)
{
    return haystack.find(needle) != std::string::npos;
}

constexpr std::uint64_t kLen = 7'680'000; // R-01 振动通道的真实长度

} // namespace

int main()
{
    // ---- 边界 1（F-44 的单元版）：start>0 且 count==0 = 从 start 到末尾 ----------
    {
        const RangeResolution r = resolve_range(7'000'000, 0, kLen);
        check(r.ok, "边界1 start=7000000,count=0 必须被接受（v2.1 在此误拒）");
        check(r.span == 680'000, "边界1 requested_span == 680000");
        check(r.start == 7'000'000, "边界1 start 原样保留");
    }

    // ---- 边界 2：start=0,count=0 = 整个通道 ------------------------------------
    {
        const RangeResolution r = resolve_range(0, 0, kLen);
        check(r.ok && r.span == kLen, "边界2 start=0,count=0 覆盖整个通道");
    }

    // ---- 边界 3：start == sample_count（起点正好等于长度）----------------------
    {
        const RangeResolution r = resolve_range(kLen, 0, kLen);
        check(!r.ok, "边界3 start==len 被拒");
        check(r.error_code == "StartOutOfRange", "边界3 错误码 StartOutOfRange");
    }

    // ---- 边界 4（F-45）：start=2^64-1,count=2 不得因回绕变合法 -------------------
    {
        const std::uint64_t huge = UINT64_MAX;
        const RangeResolution r = resolve_range(huge, 2, kLen);
        check(!r.ok, "边界4 start=2^64-1 被拒（不得因 start+count 回绕通过）");
        check(r.error_code == "StartOutOfRange", "边界4 错误码 StartOutOfRange");
    }

    // ---- 边界 4b：count 极大但 start 合法 → 必须 SpanOutOfRange ----------------
    {
        const RangeResolution r = resolve_range(1, UINT64_MAX, kLen);
        check(!r.ok, "边界4b count=2^64-1 被拒");
        check(r.error_code == "SpanOutOfRange", "边界4b 错误码 SpanOutOfRange");
    }

    // ---- 边界 5：start+count > len，消息必须含"只剩 680000 点" ----------------
    {
        const RangeResolution r = resolve_range(7'000'000, 700'000, kLen);
        check(!r.ok, "边界5 start+count 越界被拒");
        check(r.error_code == "SpanOutOfRange", "边界5 错误码 SpanOutOfRange");
        check(contains(r.error_message_zh, "680000"), "边界5 消息含剩余点数 680000");
    }

    // ---- 边界 6（F-46）：区间合法性与能力上限是两个独立判断 -------------------
    {
        const RangeResolution r = resolve_range(7'000'000, 0, kLen);
        check(r.ok, "边界6 区间合法");

        // 6a：cap 大于请求 → 按请求执行
        const RangeDecision as_req =
                decide_input_range(r.span, 2'000'000, InputPolicy::kRejectIfExceeds);
        check(as_req.kind == RangeDecisionKind::kAsRequested, "边界6a cap>span → as_requested");

        // 6b：cap 小于请求且策略为拒绝 → CapabilityExceeded，但区间错误码仍为空
        const RangeDecision rej =
                decide_input_range(r.span, 600'000, InputPolicy::kRejectIfExceeds);
        check(rej.kind == RangeDecisionKind::kRejected, "边界6b cap<span → rejected");
        check(r.error_code.empty(), "边界6b 区间本身没有错误码（不得混报）");
        check(contains(rej.reject_reason_zh, "600000"), "边界6b 拒绝文案含 cap");

        // 6c：显式 kFirstN → 截断可见
        const RangeDecision first = decide_input_range(r.span, 600'000, InputPolicy::kFirstN);
        check(first.kind == RangeDecisionKind::kFirstN, "边界6c kFirstN → first_n");
        check(first.truncated, "边界6c truncated == true");
        check(first.analysed == 600'000, "边界6c analysed == cap");
    }

    // ---- 目录未声明上限：允许执行但必须留诊断 ----------------------------------
    {
        const RangeDecision d = decide_input_range(1'000, 0, InputPolicy::kRejectIfExceeds);
        check(d.kind == RangeDecisionKind::kAsRequested, "cap=0 → as_requested");
        check(d.warn == "no_declared_cap", "cap=0 必须带 no_declared_cap 诊断");
    }

    // ---- 通道长度未知是能力问题，不是区间问题 --------------------------------
    {
        const RangeResolution r = resolve_range(0, 10, 0);
        check(!r.ok && r.error_code == "LengthUnknown", "sample_count=0 → LengthUnknown");
    }

    // ---- decision_name() 写进 InputRange.decision，必须与元数据字段一致 -------
    {
        check(std::string(RangeDecision{}.decision_name()) == "as_requested",
              "decision_name 默认 as_requested");
        RangeDecision d;
        d.kind = RangeDecisionKind::kFirstN;
        check(std::string(d.decision_name()) == "first_n", "decision_name first_n");
        d.kind = RangeDecisionKind::kRejected;
        check(std::string(d.decision_name()) == "rejected", "decision_name rejected");
    }

    evidence.set_failures(failures);
    if (failures == 0) {
        std::printf("\nP5_RANGE_PASSED\n");
        return 0;
    }
    std::printf("\nP5_RANGE_FAILED: %d\n", failures);
    return 1;
}
