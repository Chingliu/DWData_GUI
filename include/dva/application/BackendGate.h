// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 后端容量门的实现（`IBackendGate` 的第一个实现）。
//
// ## 这个类解决的是哪一件事
//
// `ops/catalog.json` 里每个算子都写着 `thread_safe: false`，而
// `plugins/engine.m2c` 里**一个 mutex 都没有**。同时 `Scheduler::Config` 的默认
// 并发是 `{1, 1, 2}`——交互 1 个、批量 1 个、后台 2 个线程。也就是说：只要派发线程
// 一开，"批量"与"后台"就可能同时进入同一个引擎。这不是理论风险，是把
// 非线程安全的代码并发调用。
//
// 所以本类只做两件事，**不假装能解决第三件事**：
//
//   ① 记账：`enter/leave` 数"此刻有几个任务正在用这个算子"；
//   ② 准入：`at_capacity` 把"非线程安全算子已有 1 个在途"这个事实告诉
//      `AnalysisService` 的第 5 步。
//
// 它**不负责**"让第二个调用等一等"——那是执行侧的事，由
// `SerialEngineFacade`（按引擎串行化）保证。两个类分工明确：
// 门管"要不要收这个任务"，串行化管"收了之后不许并发跑"。
//
// ## 为什么 `may_wait` 只有后台档返回 false
//
// 拒绝用户的交互请求是最差的选择：他点了"分析"，得到一个"引擎忙"。所以
// 交互与批量一律排队（`may_wait = true`），由队列提供背压；只有后台档
// （归档、索引重建这类可延后的工作）在引擎忙时被拒，稍后重试。
//
// **诚实说明**：生产路径目前只有交互提交（离线），批量与后台提交尚未接线，
// 因此 `backend_busy` 这个拒绝分支在今天的生产里不可达。它由
// `tests/p5/backend_gate_test.cpp` 直接驱动，接线上线后才真正生效。

#pragma once

#include "dva/application/AnalysisService.h"

#include <cstddef>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace dva {
namespace application {

class BackendGate final : public IBackendGate
{
public:
    /// `op_id` → 该算子是否线程安全。**必须来自目录**（`ops/catalog.json` 的
    /// `thread_safe`），不要在这里写死一张表：写死的那张表与目录漂移之后，
    /// 症状是"某个算子偶尔算错"，几乎不可能定位。
    using ThreadSafeFn = std::function<bool(const std::string &op_id)>;

    /// `limit` = 非线程安全算子的在途上限。默认 1；传 0 视为非法，构造时抛。
    explicit BackendGate(ThreadSafeFn thread_safe = {}, std::size_t limit = 1);

    bool at_capacity(const std::string &op_id) const override;
    bool may_wait(const AnalysisRequest &request, TaskClass cls) const override;
    void enter(const std::string &op_id) override;
    void leave(const std::string &op_id) override;
    std::size_t in_flight(const std::string &op_id) const override;

    /// 一次快照（诊断 / 界面用）。按 `op_id` 升序。
    struct Snapshot
    {
        std::size_t total = 0;
        std::vector<std::pair<std::string, std::size_t>> per_op;
    };
    Snapshot snapshot() const;

    std::size_t limit() const noexcept { return limit_; }

private:
    ThreadSafeFn thread_safe_;
    const std::size_t limit_;
    mutable std::mutex mu_;
    std::map<std::string, std::size_t> in_flight_;
};

} // namespace application
} // namespace dva
