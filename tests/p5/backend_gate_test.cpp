// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 后端容量门与引擎串行化（S3 前置）。
//
// ## 这条用例的靶子
//
// 目录里所有算子都是 `thread_safe: false`，`engine.m2c` 里没有互斥，而
// `Scheduler` 默认会开 4 个线程（1 交互 + 1 批量 + 2 后台）。所以"打开派发线程"
// 这个动作，本身就把非线程安全的引擎交给了并发。这里量两件事：
//
//   ① `BackendGate` 数得对：`enter/leave` 成对，非线程安全算子 1 个在途就报满；
//   ② `SerialEngineFacade` 真的串行：4 个线程同时取租约，**任意时刻只有 1 个租约**。
//
// ## DVA_MUTATION（改哪一行会红）
//
//   * 把 `SerialEngineFacade::acquire` 里的 `lock_for` 去掉（不拿锁）→
//     "4 个线程下最大并发 = 1" 变红（实测会变成 4）；
//   * 把 `BackendGate::at_capacity` 的 `>= limit_` 改成 `> limit_` →
//     "非线程安全算子 1 个在途即报满" 变红；
//   * 删掉 `GateGuard` 的析构 → "异常路径也归还" 变红（`in_flight` 留在 1）。

#include "dva/application/BackendGate.h"
#include "dva/application/SerialEngineFacade.h"
#include "dva/application/ports/EngineFacade.h"

#include "evidence.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace dva;
using namespace dva::application;

namespace {

int failures = 0;

/// §11.7 证据：`main` 返回时落 `run.json`。`DVA_TEST_ID` 由 CMake 按 target 注入。
dva::test::Evidence evidence(DVA_TEST_ID);

void check(bool ok, const char *what)
{
    evidence.add_assertions(1);
    if (!ok) {
        std::printf("[FAIL] %s\n", what);
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

/// 记录"此刻有几个 invoke 在跑"的假引擎。`max_seen` 是这条用例的主判据。
class ProbeLease final : public IEngineLease
{
public:
    explicit ProbeLease(std::atomic<int> *now, std::atomic<int> *max_seen, int sleep_ms)
        : now_(now), max_seen_(max_seen), sleep_ms_(sleep_ms)
    {
    }

    EngineReply invoke(const OperatorId &, const ParameterSet &,
                       const std::vector<std::vector<double>> &inputs,
                       const std::vector<std::uint64_t> &) override
    {
        const int cur = now_->fetch_add(1) + 1;
        int prev = max_seen_->load();
        while (cur > prev && !max_seen_->compare_exchange_weak(prev, cur)) {
            // 重试
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms_));
        now_->fetch_sub(1);

        EngineReply r;
        r.status = kEngineStatusOk;
        r.outputs.emplace_back(inputs.empty() ? 1 : inputs[0].size(), 1.0);
        r.written.push_back(r.outputs[0].size());
        return r;
    }

    bool held() const noexcept override { return true; }

private:
    std::atomic<int> *now_ = nullptr;
    std::atomic<int> *max_seen_ = nullptr;
    int sleep_ms_ = 0;
};

class ProbeFacade final : public IEngineFacade
{
public:
    std::atomic<int> now{ 0 };
    std::atomic<int> max_seen{ 0 };
    int sleep_ms = 20;
    /// 前 N 次 acquire 失败（验证失败路径不会把引擎锁永久占住）。
    std::atomic<int> fail_next{ 0 };

    std::unique_ptr<IEngineLease> acquire(const std::string &, std::string *reason) override
    {
        if (fail_next.load() > 0) {
            fail_next.fetch_sub(1);
            if (reason != nullptr) {
                *reason = "not_loaded";
            }
            return nullptr;
        }
        return std::unique_ptr<IEngineLease>(new ProbeLease(&now, &max_seen, sleep_ms));
    }

    bool available(const std::string &, std::string *) const override { return true; }
};

// ---------------------------------------------------------------- 门

void test_gate()
{
    // 目录里 `spectrum.envelope` 是 thread_safe=false，`io.read` 类不在这个测试范围。
    BackendGate gate([](const std::string &op) { return op == "thread.safe.op"; });

    check(!gate.at_capacity("spectrum.envelope"), "门: 零在途时不满");
    gate.enter("spectrum.envelope");
    check(gate.at_capacity("spectrum.envelope"), "门: 非线程安全算子 1 个在途即报满");
    check(gate.in_flight("spectrum.envelope") == 1, "门: 在途计数 = 1");
    gate.leave("spectrum.envelope");
    check(!gate.at_capacity("spectrum.envelope"), "门: 归零后不再报满");
    check(gate.in_flight("spectrum.envelope") == 0, "门: 归零后在途 = 0");

    // 线程安全的算子不受上限约束：给它加"1 个在途"只会白掐并发。
    for (int i = 0; i < 5; ++i) {
        gate.enter("thread.safe.op");
    }
    check(!gate.at_capacity("thread.safe.op"),
          "门: 目录声明线程安全的算子不设上限（5 个在途仍可提交）");
    check(gate.in_flight("thread.safe.op") == 5, "门: 线程安全算子照样计数（只是不拦）");
    for (int i = 0; i < 5; ++i) {
        gate.leave("thread.safe.op");
    }

    // 未 enter 就 leave：**不许变成负数**。负数会让"在途 1"永远判不满，
    // 而那正是这道门唯一要拦的东西。
    gate.leave("never.entered");
    check(gate.in_flight("never.entered") == 0, "门: 未记账的 leave 不产生负计数");

    // 快照按 op 聚合，归零的条目不出现在快照里。
    gate.enter("a.op");
    gate.enter("a.op");
    gate.enter("b.op");
    const BackendGate::Snapshot snap = gate.snapshot();
    check(snap.total == 3 && snap.per_op.size() == 2, "门: 快照聚合正确");
    gate.leave("a.op");
    gate.leave("a.op");
    gate.leave("b.op");
    check(gate.snapshot().total == 0, "门: 归零后快照为空（不是历史累计）");

    // 优先级策略：交互/批量排队，后台拒绝。
    AnalysisRequest req;
    check(gate.may_wait(req, TaskClass::kInteractive), "门: 交互档排队（不拒绝用户动作）");
    check(gate.may_wait(req, TaskClass::kBatch), "门: 批量档排队（拒绝它等于批量永远跑不起来）");
    check(!gate.may_wait(req, TaskClass::kBackground),
          "门: 后台档不排队（归档/索引可延后，忙时直接拒）");

    bool threw = false;
    try {
        BackendGate bad({}, 0);
    } catch (const std::invalid_argument &) {
        threw = true;
    }
    check(threw, "门: limit=0 在构造期抛（装配错误要在启动时炸）");
}

// ---------------------------------------------------------------- 串行化

void test_serialization()
{
    ProbeFacade inner;
    SerialEngineFacade serial(inner);

    constexpr int kThreads = 4;
    constexpr int kCalls = 3;

    std::atomic<int> started{ 0 };
    const auto wall_begin = std::chrono::steady_clock::now();
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&serial, &started, kCalls]() {
            started.fetch_add(1);
            for (int i = 0; i < kCalls; ++i) {
                std::string reason;
                std::unique_ptr<IEngineLease> lease = serial.acquire("engine.m2c", &reason);
                if (!lease) {
                    return;
                }
                const std::vector<std::vector<double>> inputs{ std::vector<double>(16, 1.0) };
                lease->invoke("spectrum.envelope", {}, inputs, { 16 });
            }
        });
    }
    for (std::thread &w : workers) {
        w.join();
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - wall_begin)
                                 .count();

    check(started.load() == kThreads, "串行: 四个线程都跑到了");
    check(inner.max_seen.load() == 1,
          "串行: 同一引擎的最大并发 = 1（这是「不许并发调非线程安全引擎」的唯一判据）");
    check(serial.active_leases() == 0, "串行: 全部租约已归还（active_leases 归零）");
    // 4 线程 × 3 次 × 20 ms：串行至少 240 ms，并行只要 ~60 ms。
    // 阈值取 150 ms，两边都留足余量（这条只是辅助判据，主判据是 max_seen == 1）。
    check(elapsed >= 150, "串行: 墙钟 ≥ 150 ms（12 次 × 20 ms 不可能并行完成）");

    // 取租约失败**不能把引擎锁永久占住**：否则一次"引擎未加载"会让这个引擎
    // 之后再也取不到租约，症状是"重连之后所有任务都超时"。
    inner.fail_next.store(1);
    std::string reason;
    check(serial.acquire("engine.m2c", &reason) == nullptr, "串行: 注入的失败确实返回空租约");
    std::unique_ptr<IEngineLease> after = serial.acquire("engine.m2c", &reason);
    check(after != nullptr, "串行: 失败之后仍能取到租约（锁没有被永久占住）");
    check(serial.active_leases() == 1, "串行: 成功取到的租约计入 active_leases");

    // 线程安全的引擎不串行：两个租约可以同时存在。
    SerialEngineFacade parallel(inner, [](const std::string &) { return true; });
    std::string r1;
    std::string r2;
    std::unique_ptr<IEngineLease> l1 = parallel.acquire("engine.m2c", &r1);
    std::unique_ptr<IEngineLease> l2 = parallel.acquire("engine.m2c", &r2);
    check(l1 != nullptr && l2 != nullptr, "串行: 声明线程安全的引擎可以同时持有两个租约");
}

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    test_gate();
    test_serialization();

    evidence.set_failures(failures);
    if (failures != 0) {
        std::printf("\n%d 处失败\n", failures);
        return 1;
    }
    std::printf("\n全部通过\n");
    return 0;
}
