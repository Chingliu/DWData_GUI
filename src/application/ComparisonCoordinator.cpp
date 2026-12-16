// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 对比协调器实现（P5-S5-02，对应 §3.6 / §10.7、F-10 / F-36）
//
// 三件事在这里被钉死：
//   1. `kind` 决定任务形态（1 个多输入任务 / 2 个独立任务），没有统一形态；
//   2. 两侧长度不一致在 `kAcrossChannels` 上**直接拒绝**，绝不截断（SC-08 ④）；
//   3. `failure_code` 按**提交顺序**取第一个失败，不按到达顺序——否则同一份输入
//      两次运行会给出不同的错误码。

#include "dva/application/ComparisonCoordinator.h"

#include "dva/application/Range.h"

#include <cstddef>
#include <utility>

namespace dva {
namespace application {

namespace {

/// 暂存表上限（见头文件 `pending_terminals_`）。32 远大于"一个对比最多 2 个子任务"，
/// 所以正常路径永远碰不到它——它存在只是因为"未知 task id"这条入口是调用方可控的。
constexpr std::size_t kMaxPendingTerminals = 32;

std::string span_text(std::uint64_t span)
{
    return std::to_string(span);
}

} // namespace

ComparisonCoordinator::ComparisonCoordinator(IRunRepository &repo, SubmitFn submit)
    : repo_(repo), submit_(std::move(submit))
{
}

void ComparisonCoordinator::set_on_terminal(TerminalFn fn)
{
    std::lock_guard<std::mutex> lock(mu_);
    on_terminal_ = std::move(fn);
}

// ---------------------------------------------------------------- 区间解析

ComparisonCoordinator::ResolvedSide ComparisonCoordinator::resolve_side(const InputRef &ref) const
{
    ResolvedSide side;

    const domain::TestRun *run = repo_.find(ref.run);
    if (run == nullptr) {
        side.error_code = submit_code::kNotFound;
        side.error_message = "TestRun " + std::to_string(ref.run) + " 不存在";
        return side;
    }

    const domain::Channel *channel = nullptr;
    for (const domain::Channel &ch : run->channels) {
        if (ch.id == ref.channel) {
            channel = &ch;
            break;
        }
    }
    if (channel == nullptr) {
        side.error_code = submit_code::kNotFound;
        side.error_message =
                "TestRun " + std::to_string(ref.run) + " 里没有通道 " + std::to_string(ref.channel);
        return side;
    }

    // ★ 区间展开只走 `resolve_range()`（GATE-P5-19）。这里若自己写
    //   `count == 0 ? sample_count - start : count`，就出现了第二份 `count == 0`
    //   的解释——那正是 §4.2.1 明令禁止的。
    const RangeResolution resolved = resolve_range(ref.start, ref.count, channel->sample_count);
    if (!resolved.ok) {
        // M5 的 8 个码里没有"区间错"这一档，它归 `invalid_request`
        // （`AnalysisService` 对越界区间也用这个码）。原始原因留在 message 里，
        // 不丢——丢掉的话用户只会看到"无效请求"而不知道为什么。
        side.error_code = submit_code::kInvalidRequest;
        side.error_message = resolved.error_message_zh.empty() ? std::string("区间非法")
                                                               : resolved.error_message_zh;
        return side;
    }

    InputRange range;
    range.start = resolved.start;
    range.count = ref.count; // 保留用户原值（`count == 0` 不改写）
    range.requested_span = resolved.span;
    range.original_count = channel->sample_count;
    range.analysed_count = 0; // 实际分析点数由 M11 回填（M7 不算这一步）
    range.policy = InputPolicy::kRejectIfExceeds;
    range.policy_source = "catalog";
    range.decision = "as_requested";
    side.ok = true;
    side.range = range;
    return side;
}

// ---------------------------------------------------------------- 提交

AnalysisRequest ComparisonCoordinator::make_request(const ComparisonPlan &plan,
                                                    const ParameterSet &params,
                                                    const std::vector<InputRef> &inputs,
                                                    RequestId request_id)
{
    AnalysisRequest request;
    request.request_id = request_id;
    request.inputs = inputs;
    request.operator_id = plan.operator_id;
    request.parameters = params;
    // 对比是用户在 UI 上点出来的，属交互类；不给批次号（它不是批次的一项）。
    request.options.priority = 1;
    request.options.input_policy = InputPolicy::kRejectIfExceeds;
    return request;
}

ComparisonCoordinator::StartResult ComparisonCoordinator::start(const ComparisonPlan &plan)
{
    StartResult out;

    // ---- 1. `kind` × 两侧关系（F-36）+ 对齐策略（F-10）----
    //
    // 这一步在解析区间之前：`kind` 与两侧关系不符时，"区间是否合法"没有意义
    // （用户写错了 kind，不是写错了区间）。先后顺序会影响用户看到的错误码，
    // 而 F-36 断言的就是"必须 InvalidRequest，不得自动改判成另一种 kind"。
    const std::string plan_error = validate_comparison_plan(plan);
    if (!plan_error.empty()) {
        out.error_code = plan_error;
        switch (plan.kind) {
        case ComparisonKind::kAcrossRuns:
            out.error_message = "跨文件对比要求两侧来自不同 TestRun";
            break;
        case ComparisonKind::kAcrossChannels:
            out.error_message = "通道对比要求同一 TestRun 的两个不同通道";
            break;
        case ComparisonKind::kAcrossParameters:
            out.error_message = "同参数对比要求同一 TestRun 的同一通道";
            break;
        }
        if (plan_error == submit_code::kAlignmentPolicyMissing) {
            out.error_message = "未声明对齐策略（不得默认「从 0 开始」）";
        }
        return out;
    }

    // ---- 2. 两侧区间 ----
    const ResolvedSide left = resolve_side(plan.left.input);
    if (!left.ok) {
        out.error_code = left.error_code;
        out.error_message = "左侧：" + left.error_message;
        return out;
    }
    const ResolvedSide right = resolve_side(plan.right.input);
    if (!right.ok) {
        out.error_code = right.error_code;
        out.error_message = "右侧：" + right.error_message;
        return out;
    }

    // ---- 3. `kAcrossChannels` 的长度一致性（SC-08 ④）----
    //
    // 只有这一种 kind 需要：多输入算子把两路**逐点配对**，长度不同就不是
    // "同一段信号的两个方向"。`kAcrossRuns` / `kAcrossParameters` 各自独立
    // 计算，长度不同正是它们存在的理由。
    if (plan.kind == ComparisonKind::kAcrossChannels
        && left.range.requested_span != right.range.requested_span) {
        out.error_code = "length_mismatch";
        out.error_message = "两路点数必须相同：左 " + span_text(left.range.requested_span)
                + " 点，右 " + span_text(right.range.requested_span)
                + " 点（不做截断——截到较短者会算出一条不存在的轨迹）";
        return out;
    }

    // ---- 4. 建骨架（先把记录放进去，终态通知才找得到它）----
    ComparisonId id = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        id = ++next_comparison_id_;
        Record record;
        record.plan = plan;
        record.result.comparison_id = id;
        record.result.kind = plan.kind;
        record.result.alignment_policy = plan.alignment_policy;
        record.result.left_range = left.range;
        record.result.right_range = right.range;
        record.result.left_run = plan.left.input.run;
        record.result.right_run = plan.right.input.run;
        record.result.complete = false;
        comparisons_.emplace(id, std::move(record));
    }

    // ---- 5. 按 kind 提交 ----
    //
    // 提交**不持锁**：`SubmitFn` 是调用方注入的，它可能很慢（M5 要做八步校验、
    // 账本预留），也可能顺手记日志。把外部代码放在互斥量里，等于把死锁的可能
    // 留给下一个人。
    //
    // 代价是"终态可能早于 `children` 登记到达"。所以 `on_child_terminal` 对
    // 未知 task id 的处理是**暂存**而不是丢弃（见那里的注释）——丢弃会让
    // 一个秒失败的任务永远等不到终结，对比挂在 kRunning。
    std::vector<TaskId> submitted;
    std::string submit_error_code;
    std::string submit_error_message;

    if (plan.kind == ComparisonKind::kAcrossChannels) {
        // 单任务多输入：**顺序**是左、右，与 `ComparisonSide` 一一对应。
        // 轴心轨迹要的是 (x, y)，交换两路会得到一条镜像轨迹——而"镜像"
        // 在图上看起来同样合理，这是最难自查的一类错。
        RequestId rid = 0;
        {
            std::lock_guard<std::mutex> lock(mu_);
            rid = ++next_request_id_;
        }
        const ComparisonSubmitResult r = submit_(
                make_request(plan, plan.params, { plan.left.input, plan.right.input }, rid));
        if (!r.ok) {
            submit_error_code = r.error_code.empty() ? submit_code::kInvalidRequest : r.error_code;
            submit_error_message = r.error_message;
        } else {
            submitted.push_back(r.task_id);
        }
    } else {
        for (const ComparisonSide *side : { &plan.left, &plan.right }) {
            RequestId rid = 0;
            {
                std::lock_guard<std::mutex> lock(mu_);
                rid = ++next_request_id_;
            }
            // 两侧各自的参数（`kAcrossParameters` 靠它表达"两种窗长"；
            // 未填覆盖时回落到 `plan.params`，DEV-014）。
            const ParameterSet &params =
                    side->params_override.empty() ? plan.params : side->params_override;
            const ComparisonSubmitResult r =
                    submit_(make_request(plan, params, { side->input }, rid));
            if (!r.ok) {
                submit_error_code =
                        r.error_code.empty() ? submit_code::kInvalidRequest : r.error_code;
                submit_error_message = r.error_message;
                break;
            }
            submitted.push_back(r.task_id);
        }
    }

    // ---- 6. 登记 / 回滚 ----
    std::vector<ComparisonResult> pending;
    if (!submit_error_code.empty()) {
        // 两侧只成功一个 → **整个对比放弃**。已提交那个进 `orphans` 由调用方
        // 叫停：协调器不替别人改终态（I-01），但也不能假装它没被提交过。
        std::lock_guard<std::mutex> lock(mu_);
        comparisons_.erase(id);
        for (const TaskId tid : submitted) {
            task_to_comparison_.erase(tid);
        }
        out.ok = false;
        out.id = 0;
        out.error_code = submit_error_code;
        out.error_message = submit_error_message;
        out.orphans = std::move(submitted);
        return out;
    }

    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = comparisons_.find(id);
        if (it == comparisons_.end()) {
            // 不该发生：记录刚建好且没人能删它。留一条显式分支而不是
            // `it->second` 直接解引用——越界解引用会崩，而"崩了"在现场
            // 只会表现为"点对比没反应"。
            out.ok = false;
            out.error_code = "internal_error";
            out.error_message = "对比记录在建骨架后被移除了";
            out.orphans = std::move(submitted);
            return out;
        }
        Record &record = it->second;
        record.children = submitted;
        for (const TaskId tid : submitted) {
            task_to_comparison_[tid] = id;
            record.result.children.push_back(tid);
        }
        if (record.children.size() == 1) {
            record.result.left_task = record.children[0];
            record.result.right_task = record.children[0]; // 单任务承担两侧
        } else if (record.children.size() == 2) {
            record.result.left_task = record.children[0];
            record.result.right_task = record.children[1];
        }

        // 回放"终态先到"的暂存通知（提交不持锁的代价，见头文件）。
        // 不回放的话，一个在 `submit()` 返回前就失败的任务会让对比永远等不到终结。
        for (const TaskId tid : submitted) {
            const auto stashed = pending_terminals_.find(tid);
            if (stashed == pending_terminals_.end()) {
                continue;
            }
            apply_terminal_locked(record, tid, stashed->second.state, stashed->second.result_id,
                                  stashed->second.code, stashed->second.message);
            pending_terminals_.erase(stashed);
        }

        commit_terminal_locked(record, &pending);
        out.ok = true;
        out.id = id;
        out.result = record.result;
    }

    // 回调在锁外（S1 的教训：持锁回调会让订阅者阻塞派发线程）。
    if (on_terminal_ != nullptr) {
        for (const ComparisonResult &res : pending) {
            on_terminal_(res);
        }
    }
    return out;
}

// ---------------------------------------------------------------- 终态

void ComparisonCoordinator::apply_terminal_locked(Record &record, TaskId task_id, TaskState state,
                                                  ResultId result_id, std::string error_code,
                                                  std::string error_message)
{
    if (record.states.count(task_id) != 0) {
        return; // 幂等：重复通知不重复计数
    }
    record.states[task_id] = state;
    if (result_id != 0) {
        record.result_ids[task_id] = result_id;
    }
    if (state != TaskState::kSucceeded) {
        record.failure_codes[task_id] = std::move(error_code);
        record.failure_messages[task_id] = std::move(error_message);
    }
}

void ComparisonCoordinator::commit_terminal_locked(Record &record,
                                                   std::vector<ComparisonResult> *pending)
{
    if (record.terminal_committed) {
        return;
    }
    if (record.children.empty() || record.states.size() != record.children.size()) {
        return; // 还有子任务没终结
    }

    bool all_ok = true;
    std::string first_code;
    std::string first_message;
    for (const TaskId tid : record.children) {
        const auto st = record.states.find(tid);
        if (st == record.states.end()) {
            return; // 理论上不可达：states.size() 已等于 children.size()
        }
        if (st->second == TaskState::kSucceeded) {
            const auto rid = record.result_ids.find(tid);
            const ResultId result_id = (rid == record.result_ids.end()) ? 0 : rid->second;
            if (tid == record.result.left_task) {
                record.result.left_result_id = result_id;
            }
            if (tid == record.result.right_task) {
                record.result.right_result_id = result_id;
            }
            continue;
        }
        all_ok = false;
        // ★ 按**提交顺序**取第一个失败。按到达顺序取会让 `failure_code`
        //   依赖调度，同一份输入两次运行给出不同错误码。
        if (first_code.empty()) {
            const auto code = record.failure_codes.find(tid);
            first_code = (code == record.failure_codes.end() || code->second.empty())
                    ? std::string("child_failed")
                    : code->second;
            const auto msg = record.failure_messages.find(tid);
            first_message = (msg == record.failure_messages.end()) ? std::string() : msg->second;
        }
    }

    record.result.complete = all_ok;
    if (!all_ok) {
        record.result.failure_code = first_code;
        record.result.failure_message_zh = first_message;
        // ★ 这里**不**把成功侧的结果 id 清零。
        //
        // "任一侧失败 → 不得输出半边对比"约束的是 `complete`（§3.6 规则 5），
        // 而不是"抹掉另一侧算完了这个事实"。那个 `AnalysisResult` 已经发布到
        // 结果存储里、可被单独查询，把它在对比对象里抹掉只会让"为什么左边
        // 有图右边没有"变成无法追溯的谜。
        //
        // 代价是消费方**必须**先看 `complete`：`complete == false` 时
        // `left_result_id` / `right_result_id` 任何一个非零都只表示"那一侧
        // 算完了"，不表示"可以拿来比"。这条写进头文件，并由
        // `p5.scenario_s5` 的 SC-07 ③ 正面断言（失败侧 id 为 0、`complete`
        // 为 false、且成功侧 id 仍可查）。
    }
    record.terminal_committed = true;
    pending->push_back(record.result);
}

void ComparisonCoordinator::on_child_terminal(TaskId task_id, TaskState state, ResultId result_id,
                                              std::string error_code, std::string error_message)
{
    switch (state) {
    case TaskState::kSucceeded:
    case TaskState::kFailed:
    case TaskState::kCancelled:
    case TaskState::kTimedOut:
        break;
    default:
        return; // 非终态通知一律忽略（与 BatchCoordinator 同一条纪律）
    }

    std::vector<ComparisonResult> pending;
    {
        std::lock_guard<std::mutex> lock(mu_);
        const auto link = task_to_comparison_.find(task_id);
        if (link == task_to_comparison_.end()) {
            // **未知 task id**：可能是一侧提交失败后回滚掉的任务，迟到的终态；
            // 也可能是"提交还没返回、终态先到"。两种情况都**不能**当成错误，
            // 也都不能静默丢弃：前者的正确处置是忽略（对比已放弃），后者要求
            // 暂存。`start()` 登记 `children` 时会回放暂存表。
            if (pending_terminals_.size() >= kMaxPendingTerminals) {
                // 防御性上限：调用方若把**别人的** task 终态也喂进来，无上限的
                // 表会随运行时长无限增长。丢最旧的一条，并且这是唯一一处
                // "悄悄丢东西"的地方——所以它必须被写下来，而不是只写在代码里。
                pending_terminals_.erase(pending_terminals_.begin());
            }
            pending_terminals_[task_id] = StashedTerminal{ state, result_id, std::move(error_code),
                                                           std::move(error_message) };
            return;
        }
        auto it = comparisons_.find(link->second);
        if (it == comparisons_.end()) {
            return;
        }
        Record &record = it->second;
        apply_terminal_locked(record, task_id, state, result_id, std::move(error_code),
                              std::move(error_message));
        commit_terminal_locked(record, &pending);
    }

    if (on_terminal_ != nullptr) {
        for (const ComparisonResult &res : pending) {
            on_terminal_(res);
        }
    }
}

bool ComparisonCoordinator::find(ComparisonId id, ComparisonResult *out) const
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = comparisons_.find(id);
    if (it == comparisons_.end()) {
        return false;
    }
    if (out != nullptr) {
        *out = it->second.result;
    }
    return true;
}

std::size_t ComparisonCoordinator::live() const
{
    std::lock_guard<std::mutex> lock(mu_);
    std::size_t n = 0;
    for (const auto &kv : comparisons_) {
        if (!kv.second.terminal_committed) {
            ++n;
        }
    }
    return n;
}

} // namespace application
} // namespace dva
