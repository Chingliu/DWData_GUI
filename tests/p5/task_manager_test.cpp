// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 任务状态机与终态仲裁（P5-S1-02 / S1-03 / S1-04）
// 对应 P5 详细设计 §5.1–§5.6、§8.7、§6.7.5；F-11 / F-12 / F-13 / F-32 / F-48 / F-54
//
// 这组用例的核心不是"合法转换能过"，而是**四类拒绝路径都必须归还额度**：
// `kAlreadyTerminal` / `kIllegalTransition` / `kNotValidated` / 非成功终态。
// v2.2 的 `NotValidated` 分支直接 `return`，`kCandidateOutput` 就永久泄漏，
// 而且泄漏是静默的——所以 F-54 ④ 的 `before == after` 是这组用例的主判据。
//
// DVA_MUTATION（改回哪一行会红）：
//   * 删掉 `commit_terminal` 里 `kNotValidated` 分支的 `drop_staged_locked(tid)`
//     → "F-54 ③ 额度回基线"变红；
//   * 删掉非成功终态分支的 `drop_staged_locked(tid)` → "F-32 失败路径不泄漏"变红；
//   * 把 `promote_locked` 里"先 store 再 transfer"换成"先 transfer 再 store"
//     → "F-12 发布失败仍回基线"变红（票已转移且没有回头箭头）。

#include "dva/application/EventBus.h"
#include "dva/application/Result.h"
#include "dva/application/TaskManager.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DiagnosticsSink.h"
#include "dva/application/ports/ResultStore.h"

#include "evidence.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <utility>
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

constexpr std::uint64_t kMiB = 1024ull * 1024ull;
constexpr std::uint64_t kGiB = 1024ull * kMiB;

AnalysisRequest make_request(const char *op = "spectrum.bode")
{
    AnalysisRequest request;
    request.request_id = 1;
    request.operator_id = op;
    request.parameters["fs"] = dva::domain::ParamValue::make_f64(25600.0);
    return request;
}

/// 构造一个 `byte_size() == n * 8` 的结果。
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

/// 一个装配好的最小世界：账本 + 可控时钟 + 内存 store + 总线 + 任务管理。
struct Fixture
{
    ResourceLedger ledger{ kGiB };
    ManualClock clock;
    InMemoryResultStore store;
    RecordingDiagnosticsSink diag;
    EventBus bus{ diag, clock };
    TaskManager tm{ ledger, clock, store, &bus, &diag };

    TaskId make_task(std::uint64_t reserve = 1000, bool cancellable = false)
    {
        return tm.create(make_request(), TaskClass::kInteractive, std::nullopt, reserve,
                         cancellable);
    }

    std::uint64_t used_total() const { return ledger.snapshot().used_total; }
    std::uint64_t reserved_total() const { return ledger.snapshot().reserved_total; }
    std::uint64_t used_of(ResourceClass cls) const
    {
        return ledger.snapshot().used[static_cast<std::size_t>(cls)];
    }
};

/// 14 条合法转换（§5.1 + §5.4）。**表就是判据**，逐条断言。
struct LegalEdge
{
    TaskState from;
    TaskEvent event;
    TaskState to;
};

const LegalEdge kLegalEdges[] = {
    { TaskState::kCreated, TaskEvent::kEnqueue, TaskState::kQueued },
    { TaskState::kCreated, TaskEvent::kExecutionFailed, TaskState::kFailed },
    { TaskState::kCreated, TaskEvent::kCancelConfirmed, TaskState::kCancelled },
    { TaskState::kQueued, TaskEvent::kStart, TaskState::kRunning },
    { TaskState::kQueued, TaskEvent::kCancelConfirmed, TaskState::kCancelled },
    { TaskState::kQueued, TaskEvent::kExecutionFailed, TaskState::kFailed },
    { TaskState::kRunning, TaskEvent::kRequestCancel, TaskState::kCancelRequested },
    { TaskState::kRunning, TaskEvent::kExecutionSucceeded, TaskState::kSucceeded },
    { TaskState::kRunning, TaskEvent::kExecutionFailed, TaskState::kFailed },
    { TaskState::kRunning, TaskEvent::kTimeout, TaskState::kTimedOut },
    { TaskState::kCancelRequested, TaskEvent::kCancelConfirmed, TaskState::kCancelled },
    { TaskState::kCancelRequested, TaskEvent::kExecutionSucceeded, TaskState::kSucceeded },
    { TaskState::kCancelRequested, TaskEvent::kExecutionFailed, TaskState::kFailed },
    { TaskState::kCancelRequested, TaskEvent::kTimeout, TaskState::kTimedOut },
};

bool is_legal_edge(TaskState from, TaskEvent event)
{
    for (const LegalEdge &edge : kLegalEdges) {
        if (edge.from == from && edge.event == event) {
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------- 状态机

void test_state_machine()
{
    // ① 14 条合法转换逐条成立，且目标状态唯一。
    bool all_legal_ok = true;
    for (const LegalEdge &edge : kLegalEdges) {
        const TransitionResult tr = transition(edge.from, edge.event);
        if (!tr.ok || tr.next != edge.to) {
            std::printf("  -> %s + %s 期望 %s，实得 ok=%d next=%s\n", to_string(edge.from),
                        to_string(edge.event), to_string(edge.to), static_cast<int>(tr.ok),
                        to_string(tr.next));
            all_legal_ok = false;
        }
    }
    check(all_legal_ok, "§5.6-1 14 条合法转换逐条成立且目标唯一");

    // ② 全矩阵：合法数恰好 14，其余 42 种一律拒绝（8×7 = 56）。
    int legal_count = 0;
    int wrong = 0;
    for (std::size_t s = 0; s < kTaskStateCount; ++s) {
        for (std::size_t e = 0; e < kTaskEventCount; ++e) {
            const TaskState state = static_cast<TaskState>(s);
            const TaskEvent event = static_cast<TaskEvent>(e);
            const TransitionResult tr = transition(state, event);
            const bool expected = is_legal_edge(state, event);
            if (tr.ok != expected) {
                ++wrong;
            }
            if (tr.ok) {
                ++legal_count;
            }
        }
    }
    check(wrong == 0, "§5.6-2 8×7 全矩阵与转移表逐格一致");
    check(legal_count == 14, "§5.6-2 合法转换恰好 14 条（多一条少一条都算错）");

    // ③ 终态不可逆：4 个终态 × 7 个事件全部 already_terminal（28 格）。
    int terminal_ok = 0;
    const TaskState terminals[] = { TaskState::kSucceeded, TaskState::kFailed,
                                    TaskState::kCancelled, TaskState::kTimedOut };
    for (TaskState state : terminals) {
        for (std::size_t e = 0; e < kTaskEventCount; ++e) {
            const TransitionResult tr = transition(state, static_cast<TaskEvent>(e));
            if (!tr.ok && tr.reason == "already_terminal" && tr.next == state) {
                ++terminal_ok;
            }
        }
    }
    check(terminal_ok == 28, "§5.6-3 终态 × 7 事件 = 28 格全部拒绝且不改状态");

    // ④ 每种状态的非法事件：抽 6 个典型（不是全矩阵，全矩阵已在 ② 覆盖）。
    check(!transition(TaskState::kCreated, TaskEvent::kStart).ok,
          "§5.6-4 Created + Start 非法（必须先入队）");
    check(!transition(TaskState::kCreated, TaskEvent::kRequestCancel).ok,
          "§5.6-4 Created + RequestCancel 非法（没跑就谈不上取消请求）");
    check(!transition(TaskState::kQueued, TaskEvent::kTimeout).ok,
          "§5.6-4 Queued + Timeout 非法（还没开始跑）");
    check(!transition(TaskState::kRunning, TaskEvent::kEnqueue).ok,
          "§5.6-4 Running + Enqueue 非法（不回退）");
    check(!transition(TaskState::kCancelRequested, TaskEvent::kRequestCancel).ok,
          "§5.6-4 CancelRequested + RequestCancel 非法（重复取消不是新事件）");
    check(!transition(TaskState::kQueued, TaskEvent::kExecutionSucceeded).ok,
          "§5.6-4 Queued + Succeeded 非法（跳过 Running）");

    // ⑤ 每个终态都能由 event_for_terminal 反推回唯一事件。
    // 注意 `Cancelled` 的前驱是 `CancelRequested` 而不是 `Running`（§5.1 表：
    // Running 只能先到 CancelRequested）——这里用"能到达它的那个状态"验证，
    // 而不是一律用 Running，否则会把一条合法边测成非法。
    const std::pair<TaskState, TaskState> reverse_cases[] = {
        { TaskState::kRunning, TaskState::kSucceeded },
        { TaskState::kRunning, TaskState::kFailed },
        { TaskState::kRunning, TaskState::kTimedOut },
        { TaskState::kCancelRequested, TaskState::kCancelled },
    };
    bool reverse_ok = true;
    for (const auto &pair : reverse_cases) {
        const TransitionResult tr = transition(pair.first, event_for_terminal(pair.second));
        if (!tr.ok || tr.next != pair.second) {
            reverse_ok = false;
        }
    }
    check(reverse_ok, "§5.6-5 event_for_terminal 与正向表一致");
}

// ---------------------------------------------------------- 终态唯一（F-11）

void test_terminal_race()
{
    Fixture f;
    // 必须可取消：F-11 的前提是"取消请求能被后端接受"。不可取消算子会先被
    // `request_cancel` 拒掉（§5.4），于是取消路径永远走不到 CancelRequested，
    // 直接提交 Cancelled 又成了非法转换——那样测的就不是"竞争"，而是"两条路都错"。
    const TaskId tid = f.make_task(1000, /*cancellable=*/true);
    check(tid != 0, "F-11 建任务成功");
    f.tm.enqueue(tid);
    f.tm.start(tid);
    check(static_cast<bool>(f.tm.stage(tid, make_result(tid, 16))), "F-11 暂存成功");

    std::atomic<int> committed{ 0 };
    std::atomic<int> already{ 0 };
    std::atomic<bool> go{ false };

    std::thread success([&] {
        while (!go.load()) { }
        TerminalCandidate candidate;
        candidate.state = TaskState::kSucceeded;
        candidate.result = tid;
        const CommitResult result = f.tm.commit_terminal(tid, candidate);
        if (result.is_committed()) {
            ++committed;
        } else if (result.kind == CommitOutcome::kAlreadyTerminal) {
            // 两条路径都要统计"输家拿到什么"。只在取消线程里统计的话，
            // "取消先赢"那一半的执行序列会让 already==0，用例就变成抛硬币。
            ++already;
        }
    });
    std::thread cancel([&] {
        while (!go.load()) { }
        // §5.1：Running 不能直达 Cancelled——必须先 request_cancel（Running →
        // CancelRequested）再提交 Cancelled。直接提交是**非法转换**，而且会顺手
        // 丢掉暂存（这条路径本身是对的，但让 F-11 变成"两个都失败"）。
        (void)f.tm.request_cancel(tid);
        TerminalCandidate candidate;
        candidate.state = TaskState::kCancelled;
        candidate.reason = "user_cancel";
        const CommitResult result = f.tm.commit_terminal(tid, candidate);
        if (result.is_committed()) {
            ++committed;
        } else if (result.kind == CommitOutcome::kAlreadyTerminal) {
            ++already;
        }
    });
    go.store(true);
    success.join();
    cancel.join();

    check(committed.load() == 1, "F-11 双终态竞争只有一个赢家");
    check(already.load() == 1, "F-11 输家拿到 AlreadyTerminal（不是静默失败）");
    check(f.tm.is_terminal(tid), "F-11 任务确实进入终态");
    check(f.tm.view(tid)->seq == 1, "F-11 只推进一次序号");
    check(f.used_of(ResourceClass::kCandidateOutput) == 0,
          "F-11 竞争结束后 kCandidateOutput 归零（输家路径也归还）");
    check(f.used_of(ResourceClass::kExecInput) == 0, "F-11 输入票已释放");
}

// ------------------------------------------------------------ F-54 三条拒绝

void test_f54_rejections()
{
    // ① 已终态再提交 → kAlreadyTerminal
    {
        Fixture f;
        const TaskId tid = f.make_task();
        f.tm.enqueue(tid);
        f.tm.start(tid);
        TerminalCandidate fail;
        fail.state = TaskState::kFailed;
        fail.reason = "boom";
        check(f.tm.commit_terminal(tid, fail).is_committed(), "F-54 ① 首次 Failed 提交成功");

        const std::uint64_t seq_before = f.tm.view(tid)->seq;
        const std::uint64_t before = f.used_total();
        TerminalCandidate again;
        again.state = TaskState::kCancelled;
        const CommitResult second = f.tm.commit_terminal(tid, again);
        check(second.kind == CommitOutcome::kAlreadyTerminal, "F-54 ① 已终态 → kAlreadyTerminal");
        check(f.tm.view(tid)->seq == seq_before, "F-54 ⑤ 拒绝不推进 seq");
        check(f.used_total() == before, "F-54 ④ 拒绝路径额度回到基线");
    }

    // ② Created 直接提交 Succeeded（跳过 Running）→ kIllegalTransition
    {
        Fixture f;
        const TaskId tid = f.make_task();
        const std::uint64_t before = f.used_total();
        TerminalCandidate candidate;
        candidate.state = TaskState::kSucceeded;
        candidate.result = tid;
        const CommitResult result = f.tm.commit_terminal(tid, candidate);
        check(result.kind == CommitOutcome::kIllegalTransition,
              "F-54 ② Created → Succeeded 判非法转换");
        check(f.tm.view(tid)->seq == 0, "F-54 ⑤ 非法转换不推进 seq");
        check(f.used_total() == before, "F-54 ④ 非法转换额度回基线");
    }

    // ③ Succeeded 但暂存区无票 → kNotValidated，且额度回基线（v2.2 在此泄漏）
    {
        Fixture f;
        const TaskId tid = f.make_task();
        f.tm.enqueue(tid);
        f.tm.start(tid);
        const std::uint64_t before = f.used_total();
        TerminalCandidate candidate;
        candidate.state = TaskState::kSucceeded;
        candidate.result = tid;
        const CommitResult result = f.tm.commit_terminal(tid, candidate);
        check(result.kind == CommitOutcome::kNotValidated, "F-54 ③ 无暂存 → kNotValidated");
        check(f.tm.view(tid)->seq == 0, "F-54 ⑤ kNotValidated 不推进 seq");
        check(f.used_total() == before, "F-54 ④ kNotValidated 额度回基线（v2.2 会泄漏）");
    }

    // ③' 暂存过但已被丢弃 → 同样 kNotValidated
    {
        Fixture f;
        const TaskId tid = f.make_task();
        f.tm.enqueue(tid);
        f.tm.start(tid);
        const std::uint64_t before = f.used_total();
        check(static_cast<bool>(f.tm.stage(tid, make_result(tid, 32))), "F-54 ③' 先暂存");
        f.tm.drop_staged(tid);
        TerminalCandidate candidate;
        candidate.state = TaskState::kSucceeded;
        candidate.result = tid;
        check(f.tm.commit_terminal(tid, candidate).kind == CommitOutcome::kNotValidated,
              "F-54 ③' 暂存已丢 → kNotValidated");
        check(f.used_total() == before, "F-54 ④ 丢弃后再拒绝，额度仍回基线");
    }
}

// -------------------------------------------------- F-32 非成功终态不泄漏

void test_f32_non_success_paths()
{
    Fixture f;
    const TaskId tid = f.make_task();
    f.tm.enqueue(tid);
    f.tm.start(tid);
    const std::uint64_t before = f.used_total();

    check(static_cast<bool>(f.tm.stage(tid, make_result(tid, 64))), "F-32 暂存成功");
    check(f.used_of(ResourceClass::kCandidateOutput) == std::uint64_t{ 64 } * 8,
          "F-32 暂存后 kCandidateOutput 计入");

    (void)before;
    TerminalCandidate candidate;
    candidate.state = TaskState::kFailed;
    candidate.reason = "engine_error";
    check(f.tm.commit_terminal(tid, candidate).is_committed(), "F-32 失败终态提交成功");
    check(f.used_of(ResourceClass::kCandidateOutput) == 0,
          "F-32 非成功终态必须丢弃暂存（v2.2 只在两条路径丢弃）");
    check(f.ledger.snapshot().used_total == 0, "F-32 失败路径额度全部归零（暂存 + 输入票）");
    check(f.store.size() == 0, "F-32 失败的任务不产生可见结果");

    f.tm.drop_staged(tid); // 幂等：已 promote/drop 之后再调是空操作
    check(f.ledger.snapshot().used_total == 0, "F-32 drop_staged 幂等（二次调用不再释放）");
}

// ------------------------------------------------------ F-12 发布失败 → Failed

void test_f12_publish_failure()
{
    Fixture f;
    const TaskId tid = f.make_task();
    f.tm.enqueue(tid);
    f.tm.start(tid);
    const std::uint64_t before = f.used_total();
    (void)before;

    check(static_cast<bool>(f.tm.stage(tid, make_result(tid, 128))), "F-12 暂存成功");
    f.store.fail_next_commit(); // 注入"写 store 失败"

    TerminalCandidate candidate;
    candidate.state = TaskState::kSucceeded;
    candidate.result = tid;
    const CommitResult result = f.tm.commit_terminal(tid, candidate);

    check(result.is_committed(), "F-12 发布失败仍要有一个终态（不能悬空）");
    check(result.committed_state == TaskState::kFailed, "F-12 终态是 Failed 而不是 Succeeded");
    check(f.tm.view(tid)->error_code == "publish_failed", "F-12 原因码 publish_failed");
    check(f.store.size() == 0, "F-12 发布失败不产生可见结果");
    check(f.used_of(ResourceClass::kCandidateOutput) == 0, "F-12 发布失败后暂存额度归零");
    check(f.ledger.snapshot().used_total == 0, "F-12 发布失败额度全部回基线");
    check(f.diag.has("publish_failed"), "F-12 发布失败有诊断（不是静默）");
}

// ------------------------------------------------- F-13 迟到事件被丢弃

void test_f13_late_events()
{
    Fixture f;
    const TaskId tid = f.make_task();
    f.tm.enqueue(tid);
    f.tm.start(tid);
    TerminalCandidate candidate;
    candidate.state = TaskState::kFailed;
    candidate.reason = "engine_error";
    check(f.tm.commit_terminal(tid, candidate).is_committed(), "F-13 先提交终态");

    const std::uint64_t seq_after = f.tm.view(tid)->seq;

    // 终态之后还来 stage：必须被拒（否则额度会挂在暂存区里等一个永不到来的仲裁）
    const StageResult late = f.tm.stage(tid, make_result(tid, 8));
    check(!static_cast<bool>(late), "F-13 终态后的 stage 被拒");
    check(late.reject_reason == "already_terminal", "F-13 拒绝原因是 already_terminal");

    // 终态之后还来终态：被拒且不改状态
    TerminalCandidate late_terminal;
    late_terminal.state = TaskState::kSucceeded;
    late_terminal.result = tid;
    check(f.tm.commit_terminal(tid, late_terminal).kind == CommitOutcome::kAlreadyTerminal,
          "F-13 终态后的终态提交被拒");
    check(f.tm.state_of(tid) == TaskState::kFailed, "F-13 终态不被改写");
    check(f.tm.view(tid)->seq == seq_after, "F-13 迟到事件不推进 seq");
}

// ---------------------------------------------------------- F-48 全链路守恒

void test_f48_full_chain()
{
    Fixture f;
    const std::uint64_t input_bytes = 4 * kMiB;
    const TaskId tid = f.make_task(input_bytes);
    check(tid != 0, "F-48 建任务（预留输入额度）");
    check(f.used_of(ResourceClass::kQueuedReserve) == input_bytes,
          "F-48 ① 建任务后 kQueuedReserve 计入");

    f.tm.enqueue(tid);
    f.tm.start(tid);
    check(f.used_of(ResourceClass::kQueuedReserve) == 0, "F-48 start 后队列额度转出");
    check(f.used_of(ResourceClass::kExecInput) == input_bytes, "F-48 start 后 kExecInput 计入");

    const std::size_t n = 1024;
    check(static_cast<bool>(f.tm.stage(tid, make_result(tid, n))), "F-48 暂存候选输出");
    const std::uint64_t out_bytes = n * 8;
    check(f.used_of(ResourceClass::kCandidateOutput) == out_bytes,
          "F-48 stage 后 kCandidateOutput 计入");

    // ② 转移前后总量不变：只看这两个类之和。
    const std::uint64_t before_transfer =
            f.used_of(ResourceClass::kCandidateOutput) + f.used_of(ResourceClass::kPublishedResult);

    TerminalCandidate candidate;
    candidate.state = TaskState::kSucceeded;
    candidate.result = tid;
    check(f.tm.commit_terminal(tid, candidate).is_committed(), "F-48 成功终态提交");

    const std::uint64_t after_transfer =
            f.used_of(ResourceClass::kCandidateOutput) + f.used_of(ResourceClass::kPublishedResult);
    check(after_transfer == before_transfer, "F-48 ② kCandidateOutput → kPublishedResult 总量不变");
    check(f.used_of(ResourceClass::kCandidateOutput) == 0, "F-48 ② 源类归零");
    check(f.used_of(ResourceClass::kPublishedResult) == out_bytes, "F-48 ② 目标类接管");
    check(f.used_of(ResourceClass::kExecInput) == 0, "F-48 终态后输入票释放");
    check(f.store.size() == 1, "F-48 结果进入可查询集合");

    AnalysisResult queried;
    check(f.store.query(tid, &queried), "F-48 结果可查询");
    check(queried.result_id == tid, "F-48 查询到的是同一结果");

    // ③④ 引用归零 → 影子计数；物理释放 → 归零。
    f.tm.release_published(tid);
    const LedgerSnapshot after_zero = f.ledger.snapshot();
    check(after_zero.used[static_cast<std::size_t>(ResourceClass::kPublishedResult)] == 0,
          "F-48 ③ 引用归零后 kPublishedResult 归零");
    check(after_zero.reclaimable == out_bytes, "F-48 ③ 影子计数 reclaimable 记账");
    check(after_zero.used_total == 0,
          "F-48 ③ kReclaimable **不计入** used_total（否则同一批字节计两次）");

    f.tm.on_published_freed(out_bytes);
    check(f.ledger.snapshot().reclaimable == 0, "F-48 ④ 物理释放后 reclaimable 归零");
    check(f.ledger.invariant_holds(), "F-48 ① used+reserved <= budget 恒成立");
}

// -------------------------------------------------------------- 取消语义

void test_cancel()
{
    // 不可取消算子：拒绝且不改终态（§5.4）
    {
        Fixture f;
        const TaskId tid = f.make_task(1000, /*cancellable=*/false);
        f.tm.enqueue(tid);
        f.tm.start(tid);
        const CancelResult result = f.tm.request_cancel(tid);
        check(!result.accepted, "§5.4 不可取消算子拒绝取消");
        check(result.code == "unsupported_capability", "§5.4 返回 UnsupportedCapability");
        check(f.tm.state_of(tid) == TaskState::kRunning, "§5.4 拒绝取消**不改终态**");
        check(f.diag.has("cancel_rejected_unsupported"), "§5.4 拒绝取消记诊断（不静默）");
    }

    // 可取消算子：接受后进入 kCancelRequested，但仍不是终态
    {
        Fixture f;
        const TaskId tid = f.make_task(1000, /*cancellable=*/true);
        f.tm.enqueue(tid);
        f.tm.start(tid);
        const CancelResult result = f.tm.request_cancel(tid);
        check(result.accepted, "§5.4 可取消算子接受取消请求");
        check(f.tm.state_of(tid) == TaskState::kCancelRequested,
              "§5.4 接受取消后是 CancelRequested，**不是** Cancelled");
        check(!f.tm.is_terminal(tid), "§5.4 取消请求不是终态（I-04）");
        const CancelResult again = f.tm.request_cancel(tid);
        check(!again.accepted && again.code == "not_running", "§5.4 重复取消不再接受");
    }

    // 已终态后再取消：AlreadyTerminal（§8.7.1 交错 A）
    {
        Fixture f;
        const TaskId tid = f.make_task(1000, true);
        f.tm.enqueue(tid);
        f.tm.start(tid);
        TerminalCandidate candidate;
        candidate.state = TaskState::kFailed;
        candidate.reason = "boom";
        f.tm.commit_terminal(tid, candidate);
        const CancelResult result = f.tm.request_cancel(tid);
        check(!result.accepted && result.code == "already_terminal",
              "§8.7.1-A 终态后取消返回 AlreadyTerminal");
    }

    // 排队中取消：不是"请求取消"，调用方应直接 commit Cancelled
    {
        Fixture f;
        const TaskId tid = f.make_task(1000, true);
        f.tm.enqueue(tid);
        const CancelResult result = f.tm.request_cancel(tid);
        check(!result.accepted && result.code == "not_running",
              "§7.5-3 未启动任务的取消走 commit Cancelled，不走请求取消");
        TerminalCandidate candidate;
        candidate.state = TaskState::kCancelled;
        candidate.reason = "shutdown";
        check(f.tm.commit_terminal(tid, candidate).is_committed(),
              "§7.5-3 Queued 任务可直接提交 Cancelled");
    }
}

// -------------------------------------------------------- 并发压力与一致性

void test_concurrent_stress()
{
    Fixture f;
    constexpr int kThreads = 4;
    constexpr int kPerThread = 50;
    std::atomic<int> created{ 0 };
    std::atomic<int> committed{ 0 };
    std::vector<std::thread> workers;

    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&] {
            for (int i = 0; i < kPerThread; ++i) {
                const TaskId tid =
                        f.tm.create(make_request(), TaskClass::kBatch, std::nullopt, 256, true);
                if (tid == 0) {
                    continue;
                }
                ++created;
                f.tm.enqueue(tid);
                f.tm.start(tid);
                if (i % 2 == 0) {
                    (void)f.tm.stage(tid, make_result(tid, 8));
                    TerminalCandidate candidate;
                    candidate.state = TaskState::kSucceeded;
                    candidate.result = tid;
                    if (f.tm.commit_terminal(tid, candidate).is_committed()) {
                        ++committed;
                        f.tm.release_published(tid);
                        f.tm.on_published_freed(64);
                    }
                } else {
                    TerminalCandidate candidate;
                    candidate.state = TaskState::kFailed;
                    candidate.reason = "stress";
                    if (f.tm.commit_terminal(tid, candidate).is_committed()) {
                        ++committed;
                    }
                }
            }
        });
    }
    for (std::thread &worker : workers) {
        worker.join();
    }

    check(created.load() == kThreads * kPerThread, "§5.6-并发 全部任务创建成功");
    check(committed.load() == created.load(), "§5.6-并发 每个任务恰好一个终态");
    check(f.ledger.snapshot().used_total == 0, "§5.6-并发 结束后 used_total 归零");
    check(f.ledger.snapshot().reserved_total == 0, "§5.6-并发 结束后 reserved_total 归零");
    check(f.ledger.snapshot().reclaimable == 0, "§5.6-并发 结束后 reclaimable 归零");
    check(f.ledger.invariant_holds(), "§5.6-并发 账本不变量始终成立");
}

// ============================================================ 等待终态（S3 前置）
//
// `wait_terminal` 是"离线 submit 后等终态"的唯一等待点。它的判据不是"能等到"，
// 而是**三个边界**：超时不是终态、终态立即返回、记录被删要能退出。
//
// DVA_MUTATION：
//   * 把 `wait_for` 的谓词改成 `return false`（永远等满超时）→ "并发提交被唤醒"
//     变红（耗时 ≈ 超时，而不是 ≈ 提交延迟）；
//   * 把"记录不存在"当成终态返回 true → "erase 后等待返回 false" 变红。
void test_wait_terminal()
{
    Fixture f;

    // ---- ① 未入队时没有入队时刻 ----
    const TaskId t0 = f.make_task();
    check(t0 != 0, "wait: 任务已创建");
    const std::optional<TaskView> v0 = f.tm.view(t0);
    check(v0.has_value() && v0->enqueued_monotonic_ms == 0,
          "wait: 未入队的任务 enqueued_monotonic_ms == 0（不能凭默认值假装入过队）");

    // ---- ② 入队时刻就是入队那一刻 ----
    f.clock.set(1234);
    check(f.tm.enqueue(t0), "wait: 入队成功");
    const std::optional<TaskView> v1 = f.tm.view(t0);
    check(v1.has_value() && v1->enqueued_monotonic_ms == 1234,
          "wait: enqueued_monotonic_ms 取自入队那一刻的时钟");

    // ---- ③ 未终结时等待超时返回 false（不是"等到了"）----
    TaskView out;
    const bool timed_out = f.tm.wait_terminal(t0, 30, &out);
    check(!timed_out, "wait: 未终结时超时返回 false（超时 ≠ 终态）");

    // ---- ④ 已终结时立即返回 true，且能算出排队时长 ----
    f.clock.advance(500);
    check(f.tm.start(t0), "wait: 进入 Running");
    check(f.tm.try_commit(t0, TaskState::kFailed, "boom"), "wait: 提交失败终态");
    TaskView done;
    const bool immediate = f.tm.wait_terminal(t0, 3000, &done);
    check(immediate, "wait: 已是终态时立即返回 true");
    check(done.state == TaskState::kFailed, "wait: 带出的终态是 Failed");
    check(done.enqueued_monotonic_ms == 1234 && done.started_monotonic_ms == 1734,
          "wait: started - enqueued 可算（这是「交互等待上界」的唯一度量）");

    // ---- ⑤ 并发提交能被唤醒（不是等满超时）----
    {
        const TaskId t1 = f.make_task();
        check(f.tm.enqueue(t1), "wait: 第二个任务入队");
        std::thread committer([&f, t1]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            f.tm.start(t1);
            f.tm.try_commit(t1, TaskState::kFailed, "late");
        });
        const std::int64_t t_begin = f.clock.monotonic_ms();
        const auto wall_begin = std::chrono::steady_clock::now();
        TaskView woken;
        const bool ok = f.tm.wait_terminal(t1, 3000, &woken);
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now() - wall_begin)
                                     .count();
        committer.join();
        check(ok, "wait: 并发提交能唤醒等待方");
        // **墙钟**是这里唯一有效的判据：`ManualClock` 不推进，所以"靠超时醒来"
        // 与"被通知唤醒"在它眼里完全一样。没有这条，删掉 `notify_all()` 也全绿。
        check(elapsed < 1000, "wait: 唤醒是通知驱动的（墙钟 < 1 s，不是等满 3 s 超时）");
        check(f.clock.monotonic_ms() == t_begin, "wait: ManualClock 未推进即返回");
    }

    // ---- ⑥ 记录被删要能退出，且不当成终态 ----
    {
        const TaskId t2 = f.make_task();
        std::thread eraser([&f, t2]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            f.tm.erase(t2);
        });
        const auto wall_begin = std::chrono::steady_clock::now();
        TaskView gone;
        const bool ok = f.tm.wait_terminal(t2, 3000, &gone);
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now() - wall_begin)
                                     .count();
        eraser.join();
        check(!ok, "wait: 记录被删时返回 false（删除不是终态）");
        check(elapsed < 1000, "wait: erase 也走通知（墙钟 < 1 s）");
    }
}

} // namespace

int main()
{
    test_state_machine();
    test_terminal_race();
    test_f54_rejections();
    test_f32_non_success_paths();
    test_f12_publish_failure();
    test_f13_late_events();
    test_f48_full_chain();
    test_cancel();
    test_concurrent_stress();
    test_wait_terminal();

    evidence.set_failures(failures);
    if (failures != 0) {
        std::printf("\n%d 处失败\n", failures);
        return 1;
    }
    std::printf("\n全部通过\n");
    return 0;
}
