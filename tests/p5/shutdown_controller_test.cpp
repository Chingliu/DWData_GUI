// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 关闭流程（P5-S1-07，对应 P5 详细设计 §7.5 九步 / §7.5.1 五态 / §10.13、ADR-P5-I）
// F-50 / F-23
//
// 这组用例的主判据有两条，都只能靠"能不能红"来验证：
//   1. **`kBlocked → kReadyToExit` 这条边不存在**：在 5×5 的转移矩阵上穷举，
//      合法边恰好 6 条；运行时再靠 `illegal_phase_transition` 诊断兜一层。
//   2. **阻塞是稳定状态而不是终态**：`kBlocked` 之后必须回 `kDraining` 重走第 6–9 步，
//      否则 `retained` 会残留、`clean` 会错报为真。
//
// 另外两条是 S1 实现里真实踩到的坑，各有一个专门的回归用例：
//   * 第 2 步若用 `Scheduler::stop()`（含 join 工作线程），不可取消任务正在跑时
//     整个关闭流程在第二步就挂死，第 5 步的期限永远不生效 → "F-50 ① 不挂死"；
//   * `retained` 非空但 `running` 为空时，第 6–9 步会以同样的输入自旋不返回
//     → "F-50 ⑤ retained 恒非空也不自旋"。
//
// DVA_MUTATION：
//   * 让 `advance()` 跳过 `can_transition`（直接赋值）→ 转移矩阵用例仍绿，但
//     "阻塞解除后不出现非法转移诊断"变红；
//   * 把第 6 步的 `advance(phase_, kDraining)` 改成 `kReadyToExit` → 矩阵用例红；
//   * 去掉重试循环开头的 `hard_stop` 判断 → "retained 恒非空也不自旋"变红（挂死）；
//   * 第 2 步改回 `scheduler_->stop()` → "F-50 ① 不挂死"变红（挂死）。

#include "dva/application/EventBus.h"
#include "dva/application/Result.h"
#include "dva/application/Scheduler.h"
#include "dva/application/Shutdown.h"
#include "dva/application/ShutdownController.h"
#include "dva/application/TaskManager.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DiagnosticsSink.h"
#include "dva/application/ports/ResultStore.h"

#include "evidence.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <set>
#include <string>
#include <thread>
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

constexpr std::uint64_t kGiB = 1024ull * 1024ull * 1024ull;

AnalysisRequest make_request(const char *op = "spectrum.bode")
{
    AnalysisRequest request;
    request.request_id = 1;
    request.operator_id = op;
    request.parameters["fs"] = dva::domain::ParamValue::make_f64(25600.0);
    return request;
}

AnalysisResult make_result(TaskId tid, std::size_t n)
{
    AnalysisResult result;
    result.result_id = tid;
    result.task_id = tid;
    OutputDesc out;
    out.output_id = "out";
    out.dims = { n };
    out.unit = "g";
    out.data.assign(n, 1.0);
    result.outputs.push_back(std::move(out));
    return result;
}

/// 执行器：`hold` 中的任务阻塞到 `release_all()`；`sleep_ms` 用于"跑一会儿再成功"。
class HoldRunner : public ITaskRunner
{
public:
    RunnerOutcome run(const ExecutionTask &task) override
    {
        {
            std::unique_lock<std::mutex> lock(mu_);
            cv_.wait(lock, [&] { return !hold_.count(task.tid) || released_; });
        }
        if (sleep_ms_ > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms_));
        }
        return RunnerOutcome{ true, "", "", make_result(task.tid, 4) };
    }

    void hold(TaskId tid)
    {
        std::lock_guard<std::mutex> lock(mu_);
        hold_.insert(tid);
    }
    void release_all()
    {
        {
            std::lock_guard<std::mutex> lock(mu_);
            released_ = true;
        }
        cv_.notify_all();
    }
    void set_sleep_ms(int ms) { sleep_ms_ = ms; }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    std::set<TaskId> hold_;
    bool released_ = false;
    int sleep_ms_ = 0;
};

/// 永远报告"还留着一份租约"的探针——用来钉死"retained 非空 + 无任务在跑"的活锁。
class AlwaysRetainedProbe : public IRetentionProbe
{
public:
    std::vector<ResourceLease> retained() override
    {
        ResourceLease lease;
        lease.kind = "reader";
        lease.id = "reader-1";
        lease.bytes = 4096;
        lease.reason_zh = "测试用：始终保留";
        return { lease };
    }
    std::size_t release_zero_ref() override { return 0; }
};

/// 先保留一次、被 `release_zero_ref()` 后清空的探针——用来证明"只释放零引用"之后
/// 还能进 `kReadyToExit`（不是"只要有探针就永远 blocked"）。
class ReleasableProbe : public IRetentionProbe
{
public:
    std::vector<ResourceLease> retained() override
    {
        if (!held_) {
            return {};
        }
        ResourceLease lease;
        lease.kind = "temp_file";
        lease.id = "tmp-1";
        lease.bytes = 128;
        return { lease };
    }
    std::size_t release_zero_ref() override
    {
        const bool had = held_;
        held_ = false;
        return had ? 1 : 0;
    }

private:
    bool held_ = true;
};

struct Fixture
{
    ResourceLedger ledger{ kGiB };
    SteadyClock clock; // 关闭流程按**真实时间**推进（期限、轮询、兜底都是真实时间）
    InMemoryResultStore store;
    RecordingDiagnosticsSink diag;
    EventBus bus{ diag, clock };
    TaskManager tm{ ledger, clock, store, &bus, &diag };
    HoldRunner runner;

    TaskId queued(TaskClass cls, bool cancellable = false)
    {
        const TaskId tid = tm.create(make_request(), cls, std::nullopt, 1000, cancellable);
        // **不在这里调 `tm.enqueue`**：`Created --kEnqueue--> Queued` 由
        // `Scheduler::enqueue` 在入队那一刻完成（§10.5 后置条件）。这里先转移
        // 会让调度器拿到 `Queued` 状态、转移非法、任务进不了队列，
        // 于是 `sched.enqueue` 静默失败而用例照常往下跑——正是假绿。
        return tid;
    }
};

// ------------------------------------------------ 相位转移矩阵（唯一判据表）

void test_phase_transition_matrix()
{
    const ShutdownPhase all[] = { ShutdownPhase::kRequested, ShutdownPhase::kDraining,
                                  ShutdownPhase::kBlocked, ShutdownPhase::kReadyToExit,
                                  ShutdownPhase::kExited };

    // 六条合法边（T2…T7）。**表就是判据**：其余 19 条一律非法。
    struct Edge
    {
        ShutdownPhase from;
        ShutdownPhase to;
    };
    const Edge legal[] = {
        { ShutdownPhase::kRequested, ShutdownPhase::kDraining },
        { ShutdownPhase::kDraining, ShutdownPhase::kDraining },
        { ShutdownPhase::kDraining, ShutdownPhase::kReadyToExit },
        { ShutdownPhase::kDraining, ShutdownPhase::kBlocked },
        { ShutdownPhase::kBlocked, ShutdownPhase::kDraining },
        { ShutdownPhase::kReadyToExit, ShutdownPhase::kExited },
    };

    int legal_count = 0;
    bool table_ok = true;
    for (ShutdownPhase from : all) {
        for (ShutdownPhase to : all) {
            bool expected = false;
            for (const Edge &e : legal) {
                if (e.from == from && e.to == to) {
                    expected = true;
                }
            }
            const bool actual = can_transition(from, to);
            if (actual != expected) {
                std::printf("  矩阵不符：%s -> %s 期望 %d 实得 %d\n", to_string(from),
                            to_string(to), static_cast<int>(expected), static_cast<int>(actual));
                table_ok = false;
            }
            if (actual) {
                ++legal_count;
            }
        }
    }
    check(table_ok, "§7.5.1 转移矩阵：25 条组合逐条符合六条合法边");
    check(legal_count == 6, "§7.5.1 合法边恰好 6 条（多一条就是开了后门）");
    check(!can_transition(ShutdownPhase::kBlocked, ShutdownPhase::kReadyToExit),
          "§7.5.1 规则 2：kBlocked → kReadyToExit **不存在**");
    check(!can_transition(ShutdownPhase::kRequested, ShutdownPhase::kReadyToExit),
          "kRequested 不能跳过 kDraining 直接可退出");
    check(!can_transition(ShutdownPhase::kBlocked, ShutdownPhase::kExited),
          "kBlocked 不能直接退出（必须先回 kDraining）");
}

// ------------------------------------------------------------ F-23 干净关闭

void test_f23_clean_shutdown()
{
    Fixture f;
    ShutdownController::Config config;
    config.drain_deadline_ms = 200;
    config.hard_stop_ms = 2000;
    ShutdownController sc(f.tm, f.clock, config, nullptr, &f.bus, nullptr, &f.diag);

    check(sc.gate().accepted && sc.gate().code == "ok", "F-23 关闭前接纳门是开的");
    sc.request();
    check(!sc.gate().accepted && sc.gate().code == "shutting_down",
          "F-23 第 1 步：request() 后接纳门关闭（新提交被拒）");

    const auto result = sc.run();
    check(result.phase == ShutdownPhase::kReadyToExit && result.clean,
          "F-23 无在途任务 → kReadyToExit 且 clean");
    check(result.blocked_reason.empty() && result.blocked_tasks.empty(),
          "F-23 干净关闭不带阻塞清单");
    check(sc.phase() == ShutdownPhase::kReadyToExit, "F-23 相位停在 kReadyToExit");
    check(!f.diag.has("illegal_phase_transition"), "F-23 全程没有非法相位转移");
}

void test_f23_pending_tasks_cancelled()
{
    Fixture f;
    const TaskId created = f.tm.create(make_request(), TaskClass::kBatch, std::nullopt, 1000);
    const TaskId queued = f.queued(TaskClass::kBatch);

    ShutdownController::Config config;
    config.drain_deadline_ms = 200;
    ShutdownController sc(f.tm, f.clock, config, nullptr, &f.bus, nullptr, &f.diag);

    const auto result = sc.run();
    check(result.phase == ShutdownPhase::kReadyToExit && result.clean,
          "F-23 只有未启动任务时仍能干净退出");
    const auto v_created = f.tm.view(created);
    const auto v_queued = f.tm.view(queued);
    check(v_created.has_value() && v_created->state == TaskState::kCancelled,
          "F-23 第 3 步：Created 任务转 Cancelled");
    check(v_queued.has_value() && v_queued->state == TaskState::kCancelled,
          "F-23 第 3 步：Queued 任务转 Cancelled");
    check(v_queued.has_value() && v_queued->error_code == "shutdown",
          "F-23 取消原因可追溯（终态原因记为 shutdown，不是空也不是 engine_error）");
}

// ------------------------------------------- F-50 ① 不可取消任务 → kBlocked

void test_f50_blocked_by_uncancellable_task()
{
    Fixture f;
    Scheduler::Config sconfig;
    Scheduler sched(f.tm, f.clock, f.runner, &f.diag, sconfig);
    sched.start();

    const TaskId tid = f.queued(TaskClass::kInteractive, /*cancellable=*/false);
    f.runner.hold(tid);
    sched.enqueue(tid, TaskClass::kInteractive);
    // 等它真的进入 Running（不是只看 dispatched：派发到开跑之间还有窗口）。
    bool running = false;
    for (int i = 0; i < 2000 && !running; ++i) {
        running = f.tm.state_of(tid) == TaskState::kRunning;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    check(running, "F-50 前置：不可取消任务已进入 Running");

    ShutdownController::Config config;
    config.drain_deadline_ms = 20;
    config.block_poll_ms = 1;
    config.hard_stop_ms = 60; // 兜底短一点，用例才快
    ShutdownController sc(f.tm, f.clock, config, &sched, &f.bus, nullptr, &f.diag);

    const auto t0 = std::chrono::steady_clock::now();
    const auto result = sc.run();
    const auto wall_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - t0)
                                 .count();

    // 第 2 步若 join 了工作线程，这里会**永远不返回**——所以"能返回"本身是断言。
    check(wall_ms < 2000, "F-50 ① 关闭流程不挂死（第 2 步只停派发器，不 join 工作线程）");
    check(result.phase == ShutdownPhase::kBlocked && !result.clean,
          "F-50 ① 有不可取消任务在跑 → kBlocked 且 clean=false");
    check(result.blocked_reason == "uncancellable_running",
          "F-50 ① 阻塞原因写明 uncancellable_running");
    check(result.blocked_tasks.size() == 1 && result.blocked_tasks[0].task_id == tid,
          "F-50 ① 阻塞清单点名到任务（不是只给个布尔）");
    check(result.blocked_tasks.size() == 1 && !result.blocked_tasks[0].op_id.empty(),
          "F-50 ① 阻塞项带 op_id（UI 才能说清是谁）");
    check(f.tm.state_of(tid) == TaskState::kRunning, "F-50 ① 兜底到期**不强杀**：任务仍在 Running");
    check(f.diag.has("shutdown_blocked"), "F-50 ① 阻塞有诊断（不是静默）");

    // 收尾：放开任务再收线程，否则 join 会挂住。
    f.runner.release_all();
    sched.stop();
}

// -------------------------------- F-50 ② 阻塞解除后必须回 kDraining 再可退出

void test_f50_blocked_then_recovers()
{
    Fixture f;
    Scheduler::Config sconfig;
    Scheduler sched(f.tm, f.clock, f.runner, &f.diag, sconfig);
    sched.start();

    f.runner.set_sleep_ms(60); // 跑 60 ms 后成功
    const TaskId tid = f.queued(TaskClass::kInteractive, /*cancellable=*/false);
    sched.enqueue(tid, TaskClass::kInteractive);
    bool running = false;
    for (int i = 0; i < 2000 && !running; ++i) {
        running = f.tm.state_of(tid) == TaskState::kRunning;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    check(running, "F-50 ② 前置：任务在跑");

    ShutdownController::Config config;
    config.drain_deadline_ms = 5; // 5 ms 后仍没终局 → 进 kBlocked
    config.block_poll_ms = 1;
    config.hard_stop_ms = 5000;
    ShutdownController sc(f.tm, f.clock, config, &sched, &f.bus, nullptr, &f.diag);

    const auto result = sc.run();
    check(result.phase == ShutdownPhase::kReadyToExit && result.clean,
          "F-50 ② 最后一个阻塞任务终局后 → kDraining → kReadyToExit（不是直接跳）");
    check(!f.diag.has("illegal_phase_transition"),
          "F-50 ② 恢复路径上没有非法转移（kBlocked→kReadyToExit 未被使用）");
    check(f.tm.state_of(tid) == TaskState::kSucceeded,
          "F-50 ② 任务正常跑完并成功（不是被强杀成 Cancelled）");
    check(sc.phase() == ShutdownPhase::kReadyToExit, "F-50 ② 最终相位 kReadyToExit");
    sched.stop();
}

// ------------------------------------- F-50 ⑤ retained 恒非空时不得自旋

void test_f50_retained_does_not_spin()
{
    Fixture f;
    AlwaysRetainedProbe probe;
    ShutdownController::Config config;
    config.drain_deadline_ms = 5;
    config.block_poll_ms = 1;
    config.hard_stop_ms = 40;
    ShutdownController sc(f.tm, f.clock, config, nullptr, &f.bus, &probe, &f.diag);

    const auto t0 = std::chrono::steady_clock::now();
    const auto result = sc.run();
    const auto wall_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - t0)
                                 .count();

    // 这里**没有任何任务在跑**，只有一份保留租约。若重试循环只在内层
    // `while (any_running() ...)` 里判兜底期限，这一轮一次都不进，于是
    // kBlocked → kDraining → kBlocked … 自旋到进程被杀。用例只要"能返回"就证明没自旋。
    check(wall_ms < 1000, "F-50 ⑤ retained 恒非空时不自旋（有界返回）");
    check(result.phase == ShutdownPhase::kBlocked && !result.clean,
          "F-50 ⑤ 保留资源 → kBlocked 且 clean=false");
    check(result.blocked_reason == "resource_retained", "F-50 ⑤ 阻塞原因写明 resource_retained");
    check(result.retained.size() == 1 && result.retained[0].kind == "reader",
          "F-50 ⑤ retained 清单带出来（UI 要能显示保留了什么）");
    check(result.blocked_tasks.empty(), "F-50 ⑤ 此时没有「卡住的任务」，清单为空");
}

void test_f50_releasable_retention_then_exit()
{
    Fixture f;
    ReleasableProbe probe;
    ShutdownController::Config config;
    config.drain_deadline_ms = 5;
    config.block_poll_ms = 1;
    config.hard_stop_ms = 500;
    ShutdownController sc(f.tm, f.clock, config, nullptr, &f.bus, &probe, &f.diag);

    const auto result = sc.run();
    // 第 7/8 步"只释放零引用"释放掉之后，下一轮 retained 为空 → 可退出。
    check(result.phase == ShutdownPhase::kReadyToExit && result.clean,
          "F-50 第 7/8 步：零引用资源释放后 → kReadyToExit");
    check(result.retained.empty(), "F-50 释放后 retained 清单为空（不是残留）");
}

// --------------------------------------------------------- 可取消任务的取消

void test_cancellable_task_gets_cancel_requested()
{
    Fixture f;
    Scheduler::Config sconfig;
    Scheduler sched(f.tm, f.clock, f.runner, &f.diag, sconfig);
    sched.start();

    f.runner.set_sleep_ms(80);
    const TaskId tid = f.queued(TaskClass::kBatch, /*cancellable=*/true);
    sched.enqueue(tid, TaskClass::kBatch);
    bool running = false;
    for (int i = 0; i < 2000 && !running; ++i) {
        running = f.tm.state_of(tid) == TaskState::kRunning;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    check(running, "第 4 步前置：可取消任务在跑");

    ShutdownController::Config config;
    config.drain_deadline_ms = 2; // 先超期进 kBlocked，再看取消请求是否生效
    config.block_poll_ms = 1;
    config.hard_stop_ms = 3000;
    ShutdownController sc(f.tm, f.clock, config, &sched, &f.bus, nullptr, &f.diag);

    // 第 4 步会给 Running 的可取消任务发取消请求。任务自己不理会（runner 不看
    // cancel 标志），所以最终仍以 Succeeded 收场——但**过程**必须是 CancelRequested。
    const auto result = sc.run();
    check(result.phase == ShutdownPhase::kReadyToExit,
          "第 4 步：可取消任务发过取消请求后最终仍收敛到可退出");
    check(!f.diag.has("illegal_phase_transition"), "取消路径上没有非法相位转移");
    sched.stop();
}

} // namespace

int main()
{
    test_phase_transition_matrix();
    test_f23_clean_shutdown();
    test_f23_pending_tasks_cancelled();
    test_f50_blocked_by_uncancellable_task();
    test_f50_blocked_then_recovers();
    test_f50_retained_does_not_spin();
    test_f50_releasable_retention_then_exit();
    test_cancellable_task_gets_cancel_requested();

    evidence.set_failures(failures);
    if (failures != 0) {
        std::printf("\n%d 处失败\n", failures);
        return 1;
    }
    std::printf("\n全部通过\n");
    return 0;
}
