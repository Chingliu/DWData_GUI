// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 分析服务实现（P5-S2-04）。

#include "dva/application/AnalysisService.h"

#include "dva/application/Range.h"

#include <utility>

namespace dva {
namespace application {

namespace {

/// 输入路数上限（§10.5 第 1 步）。P4 的算子最多要两路（orbit 的 x+y、
/// order.variable 的 data+rpm），留一倍余量到 4；再多就说明有人在把
/// "多个 run 拼进一个任务"（ADR-P5-F 明令禁止）。
constexpr std::size_t kMaxInputs = 4;

} // namespace

AnalysisService::AnalysisService(IRunRepository &repo, const IOpCatalog &catalog,
                                 TaskManager &tasks, Scheduler &scheduler, ResourceLedger &ledger,
                                 IClock &clock, IDiagnosticsSink *diag, IBackendGate *gate)
    : repo_(repo),
      catalog_(catalog),
      tasks_(tasks),
      scheduler_(scheduler),
      ledger_(ledger),
      clock_(clock),
      diag_(diag),
      gate_(gate)
{
}

void AnalysisService::set_plan_peak(PlanPeakFn fn)
{
    plan_peak_ = std::move(fn);
}

SubmitError AnalysisService::fail(const char *code, std::string message_zh, std::string detail)
{
    SubmitError err;
    err.code = code;
    err.message_zh = std::move(message_zh);
    err.detail = std::move(detail);
    trace_.push_back(std::string("fail:") + code);
    if (diag_ != nullptr) {
        std::string diagnostic_detail = err.code;
        if (!err.detail.empty()) {
            diagnostic_detail += " detail=" + err.detail;
        }
        if (!err.message_zh.empty()) {
            diagnostic_detail += " message=" + err.message_zh;
        }
        // 事件码必须稳定；具体提交错误码与上下文放入 detail。
        diag_->note("submit", "submit_rejected", diagnostic_detail.c_str(), 0, DiagLevel::kWarn);
    }
    return err;
}

SubmitOutcome AnalysisService::submit(const AnalysisRequest &request, TaskClass cls)
{
    SubmitOutcome out;
    trace_.clear();

    // ================= 第 1 步：结构 =================
    //
    // 只查"结构性非法"。**不解释 `count == 0`**——那是第 4 步 `resolve_range()`
    // 的唯一职权（§10.5 的 R2 修复）。在这里拦 `count==0 && start>0` 会把
    // "从 start 取到末尾"这个最常用写法拒掉，F-44 直接抓这条。
    if (request.inputs.empty()) {
        out.error = fail(submit_code::kInvalidRequest, "输入为空");
        return out;
    }
    if (request.operator_id.empty()) {
        out.error = fail(submit_code::kInvalidRequest, "缺少算子标识");
        return out;
    }
    if (request.inputs.size() > kMaxInputs) {
        out.error = fail(submit_code::kInvalidRequest,
                         "输入路数超限（最多 " + std::to_string(kMaxInputs) + " 路）",
                         std::to_string(request.inputs.size()));
        return out;
    }
    trace_.push_back("ok:structure");

    // ================= 第 2 步：引用 =================
    const TestRunId first_run = request.inputs[0].run;
    const domain::TestRun *run = repo_.find(first_run);
    if (run == nullptr) {
        out.error = fail(submit_code::kNotFound, "数据集不存在", std::to_string(first_run));
        return out;
    }
    for (const InputRef &in : request.inputs) {
        if (in.run != first_run) {
            // P4 的不变量 I-1：同一任务的所有输入必须属于同一 TestRun。
            // 跨 run 的组合只能走 `ComparisonPlan`（ADR-P5-F）——那是 S5 的事，
            // 在这里放行会造出"两个不同采集时刻的通道拼进一次分析"。
            out.error = fail(submit_code::kInvalidRequest,
                             "输入必须属于同一数据集（跨数据集组合请用对比分析）",
                             std::to_string(in.run));
            return out;
        }
        const domain::Channel *ch = run->find(in.channel);
        if (ch == nullptr) {
            out.error = fail(submit_code::kNotFound,
                             "通道不存在（下标 " + std::to_string(in.channel) + "）");
            return out;
        }
        if (ch->sample_count == 0) {
            // 长度未知就无法校验区间，也就无法保证"分析的点数 == 声明的点数"。
            // 这不是"参数错"，是"这个通道现在不能算"。
            out.error = fail(submit_code::kUnsupportedCapability, "通道长度未知，无法校验区间",
                             std::to_string(in.channel));
            return out;
        }
    }
    trace_.push_back("ok:reference");

    // ================= 第 3 步：能力 =================
    if (!catalog_.loaded()) {
        // §2.5 第 4 行：目录读不到 → 拒绝所有分析请求，**不得**当作无限制。
        out.error = fail(submit_code::kUnsupportedCapability, "算子目录未加载");
        return out;
    }
    const std::optional<CatalogEntry> entry = catalog_.find(request.operator_id);
    if (!entry.has_value()) {
        out.error = fail(submit_code::kUnsupportedCapability, "算子未注册", request.operator_id);
        return out;
    }
    if (!catalog_.has_backend(request.operator_id)) {
        out.error = fail(submit_code::kUnsupportedCapability, "没有可执行该算子的引擎",
                         request.operator_id);
        return out;
    }
    if (request.options.require_cancellable && !entry->caps.cancel) {
        // 当前 28/28 都是 cancel=false（m2c 未接 invoke_ex）。这条分支在 S2
        // 几乎必然命中——它是**如实拒绝**，不是"假装可取消然后取消不掉"。
        out.error = fail(submit_code::kUnsupportedCapability, "该算子当前不可取消",
                         request.operator_id);
        return out;
    }
    trace_.push_back("ok:capability");

    // ================= 第 4 步：区间 =================
    //
    // 唯一入口是 `resolve_range()`（GATE-P5-19）。这里**不重算**任何
    // `count == 0` 的展开，也不做 `start + count > len` 的比较（会回绕，F-45）。
    std::vector<InputRange> ranges;
    ranges.reserve(request.inputs.size());
    for (const InputRef &in : request.inputs) {
        const domain::Channel *ch = run->find(in.channel);
        const RangeResolution rr = resolve_range(in.start, in.count, ch->sample_count);
        if (!rr.ok) {
            // 区间错 → invalid_request（**不是** capability_exceeded）。
            // 混报会让用户以为"算子能力不够"，去换个算子重试，而真正的问题是
            // 他给的区间越界了。F-46 抓这条。
            out.error = fail(submit_code::kInvalidRequest, rr.error_message_zh, rr.error_code);
            return out;
        }
        const RangeDecision rd =
                decide_input_range(rr.span, entry->caps.max_samples, request.options.input_policy);
        if (rd.kind == RangeDecisionKind::kRejected) {
            // 合法区间但超算子上限 → capability_exceeded。
            out.error = fail(submit_code::kCapabilityExceeded,
                             "算子单次上限 " + std::to_string(entry->caps.max_samples)
                                     + " 点，本次请求 " + std::to_string(rr.span) + " 点",
                             "op=" + request.operator_id);
            return out;
        }
        if (!rd.warn.empty() && diag_ != nullptr) {
            // 常态诊断：算子未声明 cap 时每次分析都会产。降为 info，避免 10 分钟刷出
            // 几十条 warn 把真正的异常淹掉。code 与 detail 一字不改，既有断言与
            // Viewer 过滤口径不受影响（Viewer 六级全可选，默认 info）。
            diag_->note(request.operator_id.c_str(), "input_policy_warning", rd.warn.c_str(), 0,
                        DiagLevel::kInfo);
        }

        InputRange r;
        r.start = rr.start;
        r.count = in.count; // 保留用户原值（可追溯，E2E-2）
        r.requested_span = rr.span;
        r.original_count = ch->sample_count;
        r.analysed_count = rd.analysed;
        r.policy = request.options.input_policy;
        r.cap_samples = entry->caps.max_samples;
        r.policy_source = entry->caps.source;
        r.decision = rd.decision_name();
        ranges.push_back(std::move(r));
    }
    trace_.push_back("ok:range");

    // ================= 第 5 步：资源 =================
    std::uint64_t need = 0;
    if (plan_peak_) {
        need = plan_peak_(entry->spec, request);
    }
    if (need == 0) {
        // 估算缺失**不得当 0 放过**（否则"需要 0 字节"永远通过预留）。
        // 用输入点数 × 8 作为下界，并记诊断——下界不是估算，但比 0 诚实。
        std::uint64_t floor_bytes = 0;
        for (const InputRange &r : ranges) {
            floor_bytes += r.analysed_count * 8ULL;
        }
        need = floor_bytes;
        if (diag_ != nullptr) {
            // 同上：engine.plan 未给估算是常态降级（按输入下界预留），不是告警。
            diag_->note(request.operator_id.c_str(), "plan_peak_unknown",
                        "engine.plan 未给出估算，按输入下界预留", 0, DiagLevel::kInfo);
        }
    }

    // 后端容量门（S2-05 的 m2c 实现：`thread_safe == false` 的算子全局 1 个在途）。
    // 它**在预留之前**判：容量满时连额度都不该占，否则一个被拒的请求会短暂
    // 占用预算，把并发的合法请求挤掉。
    if (gate_ != nullptr && gate_->at_capacity(request.operator_id)
        && !gate_->may_wait(request, cls)) {
        out.error = fail(submit_code::kBackendBusy, "后端并发已满", request.operator_id);
        return out;
    }
    trace_.push_back("ok:resource");

    // ================= 第 6 步：建记录 + 入队（原子） =================
    //
    // **这里不再单独 `ledger_.reserve`**（§10.5 的伪代码在第 5 步留了一张票）。
    // 理由：`TaskManager::create` 的 `reserve_bytes` 参数就是"建记录时预留"，
    // 它内部已经 reserve + commit。若外面再留一张，同一个需求会被计两次
    // （`reserved_total` 翻倍，后续合法请求被误拒），而 `create` 之后
    // 那张外层票还得手工 release——两条释放路径并存正是双重释放的来源。
    //
    // 区分度没有损失：`create` 返回 0 只可能是"预留失败"，那就是
    // `resource_exhausted`；`enqueue` 失败只可能是队列满/关闭中，那就是
    // `queue_full`。两个错误码仍然各归各因。
    const TaskId tid = tasks_.create(request, cls, request.options.batch, need,
                                     entry->caps.cancel || request.options.require_cancellable);
    if (tid == 0) {
        out.error = fail(submit_code::kResourceExhausted, "预算不足，无法建任务",
                         "需要 " + std::to_string(need >> 20) + " MB");
        return out;
    }

    const Scheduler::EnqueueResult enq = scheduler_.enqueue(tid, cls);
    if (!enq.ok) {
        // 回滚：`erase` 析构 TaskRecord → 票自动释放（A.7.7 的 RAII 语义）。
        // **不允许留下一个"已建但没入队"的任务**：它会永远停在 Created，
        // 而关闭流程会把它当成"在途任务"等下去（§7.5 第 6 步的阻塞登记）。
        tasks_.erase(tid);
        out.error = fail(submit_code::kQueueFull,
                         "入队失败（" + enq.code + "，水位 " + std::to_string(enq.depth) + "/"
                                 + std::to_string(enq.capacity) + "）",
                         enq.code);
        return out;
    }
    trace_.push_back("ok:enqueued");

    out.ok = true;
    out.task.tid = tid;
    out.task.run = first_run;
    out.task.ranges = std::move(ranges);
    out.task.spec = entry->spec;
    out.task.caps = entry->caps;
    out.task.plan_peak_bytes = need;
    return out;
}

} // namespace application
} // namespace dva
