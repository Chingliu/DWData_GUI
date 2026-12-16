// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 前进性看门狗（P5-S1，对应 P5 详细设计 §6.5 / I-10、F-24）
//
// F-24 的三条断言，一条一个用例：
//   ① 阈值内报 stalled 并**给出卡住的任务 id**（不是只报"有任务卡了"）；
//   ② 其它任务继续完成（不被一个卡死的任务拖住）；
//   ③ 正常长任务不误报（用 progress 心跳区分，而不是用总运行时长）。
//
// 阈值边界单独钉一格：`now - last_beat == threshold` 必须**不报**。
// 少了这一格，"阈值 5000" 实际生效的会是 4999，而文档与实现从此差 1 ms
// ——这种偏差没人会去查，只会在现场变成"偶尔误报"。
//
// DVA_MUTATION：
//   * 把 `scan` 的 `<=` 改成 `<` → "恰好等于阈值不报"变红；
//   * 删掉 `reported` 的判定 → "同一个卡顿只报一次"变红；
//   * 把 `beat` 里的 `reported = false` 删掉 → "心跳恢复后再次卡住要再报"变红；
//   * 把判据从"距最后心跳"改成"距 watch" → "正常长任务不误报"变红。

#include "dva/application/ProgressWatchdog.h"
#include "dva/application/Result.h"
#include "dva/application/Scheduler.h"
#include "dva/application/TaskManager.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DiagnosticsSink.h"
#include "dva/application/ports/ResultStore.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "evidence.h"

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
constexpr std::int64_t kThreshold = 1000; // 用例里的阈值，比默认 5000 小便于读数

// ------------------------------------------------ 阈值、只报一次、心跳语义

void test_threshold_and_idempotence()
{
    RecordingDiagnosticsSink diag;
    ProgressWatchdog::Config config;
    config.stall_threshold_ms = kThreshold;
    ProgressWatchdog dog(nullptr, &diag, config);

    dog.watch(7, 0);
    check(dog.watching() == 1, "watch 之后在跟踪");

    check(dog.scan(kThreshold).empty(), "恰好等于阈值不判卡（边界归「未超」一侧）");
    check(!dog.is_stalled(7, kThreshold), "is_stalled 与 scan 边界一致");

    const std::vector<TaskId> fresh = dog.scan(kThreshold + 1);
    check(fresh.size() == 1 && fresh[0] == 7, "F-24 ① 超过阈值 → 报 stalled 并给出任务 id");
    check(diag.has_error("task_stalled"), "F-24 ① 诊断是 error 级（卡死要人管，不是提示）");
    check(dog.stall_reports() == 1, "报了 1 次");

    check(dog.scan(kThreshold + 2).empty(), "同一个卡顿只报一次（不淹没日志）");
    check(dog.stall_reports() == 1, "重复 scan 不增加报告数");
    check(dog.is_stalled(7, kThreshold + 2), "已报过的仍然是 stalled 状态");

    // 心跳恢复 → 再卡一次要再报
    dog.beat(7, kThreshold + 3);
    check(!dog.is_stalled(7, kThreshold + 3), "心跳之后不再 stalled");
    check(dog.scan(kThreshold + 4).empty(), "刚 beat 完不报");
    const std::vector<TaskId> again = dog.scan(kThreshold + 3 + kThreshold + 1);
    check(again.size() == 1 && again[0] == 7, "心跳恢复后再次卡住 → 再报一次");
    check(dog.stall_reports() == 2, "累计报告数 2");

    dog.forget(7);
    check(dog.watching() == 0, "forget 之后不再跟踪");
    check(!dog.is_stalled(7, kThreshold * 10), "终局的任务不会永远被算作卡住");
}

void test_diagnostic_content()
{
    RecordingDiagnosticsSink diag;
    ProgressWatchdog::Config config;
    config.stall_threshold_ms = 100;
    ProgressWatchdog dog(nullptr, &diag, config);

    dog.watch(42, 0);
    (void)dog.scan(350);
    const auto entries = diag.entries();
    bool found = false;
    for (const auto &e : entries) {
        if (e.code == "task_stalled") {
            found = true;
            check(e.subject == "t-42", "诊断 subject 指向具体任务（t-42）");
            check(e.detail.find("350") != std::string::npos,
                  "诊断 detail 带实际停顿时长（350 ms），不是只有阈值");
            check(e.seq == 42, "诊断 seq 回填任务 id，便于与其它日志对齐");
        }
    }
    check(found, "产生了 task_stalled 诊断");
}

// ------------------------------------------ F-24 ③ 正常长任务不误报

void test_long_task_with_heartbeat_not_stalled()
{
    RecordingDiagnosticsSink diag;
    ProgressWatchdog::Config config;
    config.stall_threshold_ms = kThreshold;
    ProgressWatchdog dog(nullptr, &diag, config);

    // 总运行 20 个阈值周期，但每半个阈值就报一次进度 → 从头到尾都不该被判卡。
    dog.watch(9, 0);
    std::int64_t now = 0;
    std::size_t reports = 0;
    for (int i = 0; i < 40; ++i) {
        now += kThreshold / 2;
        dog.beat(9, now);
        reports += dog.scan(now).size();
    }
    check(now == 20 * kThreshold, "长任务确实跑了 20 个阈值周期（4 倍于默认阈值）");
    check(reports == 0, "F-24 ③ 有进度心跳的长任务不误报（判据是距最后心跳，不是总时长）");
    check(!diag.has("task_stalled"), "全程没有 task_stalled 诊断");
}

// ------------------------------- F-24 ② 卡死的任务不拖住其它任务

class BlockingRunner : public ITaskRunner
{
public:
    RunnerOutcome run(const ExecutionTask &task) override
    {
        {
            std::unique_lock<std::mutex> lock(mu_);
            cv_.wait(lock, [&] { return !blocked_.count(task.tid) || released_; });
        }
        AnalysisResult result;
        result.result_id = task.tid;
        result.task_id = task.tid;
        OutputDesc out;
        out.output_id = "out";
        out.dims = { 4 };
        out.unit = "g";
        out.data.assign(4, 1.0);
        result.outputs.push_back(std::move(out));
        return RunnerOutcome{ true, "", "", std::move(result) };
    }
    void block(TaskId tid)
    {
        std::lock_guard<std::mutex> lock(mu_);
        blocked_.insert(tid);
    }
    void release_all()
    {
        {
            std::lock_guard<std::mutex> lock(mu_);
            released_ = true;
        }
        cv_.notify_all();
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    std::set<TaskId> blocked_;
    bool released_ = false;
};

AnalysisRequest make_request()
{
    AnalysisRequest request;
    request.request_id = 1;
    request.operator_id = "spectrum.bode";
    request.parameters["fs"] = dva::domain::ParamValue::make_f64(25600.0);
    return request;
}

void test_stalled_task_does_not_block_others()
{
    ResourceLedger ledger{ kGiB };
    SteadyClock clock;
    InMemoryResultStore store;
    RecordingDiagnosticsSink diag;
    TaskManager tm{ ledger, clock, store, nullptr, &diag };
    BlockingRunner runner;
    Scheduler::Config sconfig;
    sconfig.concurrency[0] = 2; // 交互类两个槽：一个被占死，另一个照常干活
    sconfig.concurrency[1] = 2;
    Scheduler sched(tm, clock, runner, &diag, sconfig);

    ProgressWatchdog::Config wconfig;
    wconfig.stall_threshold_ms = 20;
    ProgressWatchdog dog(&clock, &diag, wconfig);
    // ★ 由调度器驱动 watch/forget，用例**不手工 watch**——否则"看门狗真的被接上了"
    //   这件事没有任何证据，而它正是 F-24 在 S1 最容易变成摆设的地方。
    sched.attach_watchdog(&dog);
    sched.start();

    const TaskId stuck = tm.create(make_request(), TaskClass::kInteractive, std::nullopt, 1000);
    // `Created --> Queued` 由 `Scheduler::enqueue` 完成，这里不重复转移。
    runner.block(stuck);
    sched.enqueue(stuck, TaskClass::kInteractive);

    // 等它真的进入 Running 再开始计时（否则"排队时间"会被算成"没进展"）。
    bool running = false;
    for (int i = 0; i < 2000 && !running; ++i) {
        running = tm.state_of(stuck) == TaskState::kRunning;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    check(running, "F-24 ② 前置：一个任务卡在 Running");
    check(dog.watching() == 1, "调度器在任务进入 Running 时已自动 watch（不是用例手工接的）");

    // 同时继续提交别的任务，它们必须照常完成。
    std::vector<TaskId> others;
    for (int i = 0; i < 5; ++i) {
        const TaskId tid = tm.create(make_request(), TaskClass::kInteractive, std::nullopt, 1000);
        others.push_back(tid);
        sched.enqueue(tid, TaskClass::kInteractive);
    }
    bool all_done = false;
    for (int i = 0; i < 5000 && !all_done; ++i) {
        all_done = true;
        for (TaskId tid : others) {
            const auto v = tm.view(tid);
            if (!v.has_value() || v->state != TaskState::kSucceeded) {
                all_done = false;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    check(all_done, "F-24 ② 卡死任务之外的 5 个任务全部完成（不被拖住）");

    // 等过了阈值再扫：只有被 watch 的那个卡住的任务被报出来。
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    const std::vector<TaskId> fresh = dog.scan(clock.monotonic_ms());
    check(fresh.size() == 1 && fresh[0] == stuck, "F-24 ① 只报卡住的那个任务");
    check(dog.watching() == 1, "只有被 watch 的任务在跟踪（没 watch 过的不会凭空出现）");

    runner.release_all();
    dog.forget(stuck);
    sched.stop();
}

} // namespace

int main()
{
    test_threshold_and_idempotence();
    test_diagnostic_content();
    test_long_task_with_heartbeat_not_stalled();
    test_stalled_task_does_not_block_others();

    evidence.set_failures(failures);
    if (failures != 0) {
        std::printf("\n%d 处失败\n", failures);
        return 1;
    }
    std::printf("\n全部通过\n");
    return 0;
}
