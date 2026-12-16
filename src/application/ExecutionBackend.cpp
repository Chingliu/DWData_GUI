// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// M10 执行后端实现（P5-S2-05）。

#include "dva/application/ExecutionBackend.h"

#include "dva/application/AnalysisService.h" // IBackendGate 的完整定义（计数侧）

#include <utility>

namespace dva {
namespace application {

// ---------------------------------------------------------------- 判据表

EngineStatusMapping map_engine_status(std::uint32_t status) noexcept
{
    switch (status) {
    case kEngineStatusOk:
        return EngineStatusMapping{ true, "ok" };
    case kEngineStatusInvalidArgument:
        return EngineStatusMapping{ false, "invalid_argument" };
    case kEngineStatusAbiMismatch:
        return EngineStatusMapping{ false, "abi_mismatch" };
    case kEngineStatusUnsupported:
        return EngineStatusMapping{ false, "unsupported" };
    case kEngineStatusBufferTooSmall:
        return EngineStatusMapping{ false, "buffer_too_small" };
    case kEngineStatusInvalidValue:
        return EngineStatusMapping{ false, "invalid_value" };
    case kEngineStatusInternalError:
        return EngineStatusMapping{ false, "internal_error" };
    case kEngineStatusCancelled:
        return EngineStatusMapping{ false, "cancelled" };
    case kEngineStatusPartial:
        // 见头文件：分析算子的"部分输出"没有合法语义，当成功就是静默截断。
        return EngineStatusMapping{ false, "partial_output" };
    default:
        // ★ F-16 的核心：**未知码不得当成功**。`DVA_STATUS_MAX_KNOWN` 之外的值
        //   可能是新版插件引入的新语义，宿主不认识它，就不能替用户判断"这算成功"。
        return EngineStatusMapping{ false, "unknown_status_code" };
    }
}

bool ExecutionFailure::retryable() const noexcept
{
    return code == "no_lease";
}

// ---------------------------------------------------------------- 执行

namespace {

/// 租约的 RAII 持有者。**三个错误分支都必须经过它**——手写 release 的版本
/// 一定会在某个 `return` 上漏掉，而漏掉之后的症状是"插件永远排空不完"。
struct LeaseGuard
{
    std::unique_ptr<IEngineLease> lease;
    bool *leaked_flag = nullptr;
    bool released = false;

    ~LeaseGuard()
    {
        if (leaked_flag != nullptr) {
            // `lease` 非空却还留在这里 = 有人提前 return 而没走 release()。
            // 正常路径下 `release()` 会先把它置空。
            *leaked_flag = (lease != nullptr);
        }
    }

    void release()
    {
        lease.reset();
        released = true;
    }
};

} // namespace

namespace {

/// 在途计数的 RAII 守卫。**异常路径也必须归还**——`invoke` 抛出去之后
/// `in_flight` 不归零，`at_capacity` 就会永久为真，表现为"这个算子从此提交不了"。
class GateGuard
{
public:
    GateGuard(IBackendGate *gate, const std::string &op_id) : gate_(gate), op_(op_id)
    {
        if (gate_ != nullptr) {
            gate_->enter(op_);
        }
    }
    ~GateGuard()
    {
        if (gate_ != nullptr) {
            gate_->leave(op_);
        }
    }
    GateGuard(const GateGuard &) = delete;
    GateGuard &operator=(const GateGuard &) = delete;

private:
    IBackendGate *gate_ = nullptr;
    std::string op_;
};

} // namespace

ExecutionBackend::ExecutionBackend(IEngineFacade &engine, IClock *clock, IThreadProbe *probe,
                                   IDiagnosticsSink *diag, IBackendGate *gate)
    : engine_(engine), clock_(clock), probe_(probe), diag_(diag), gate_(gate)
{
}

ExecutionOutcome ExecutionBackend::execute(const ExecutionTask &task,
                                           const domain::OpSpecView &spec,
                                           const std::vector<std::uint64_t> &output_elements,
                                           const std::vector<std::string> *output_names)
{
    ExecutionOutcome out;

    // ---- ① 取租约，持有到本次调用结束 ----
    std::string reason;
    LeaseGuard guard;
    guard.leaked_flag = &lease_leaked_;
    guard.lease = engine_.acquire(task.engine_id, &reason);
    if (!guard.lease) {
        out.failure.code = "no_lease";
        out.failure.message = reason.empty() ? std::string("取不到引擎租约") : reason;
        if (diag_ != nullptr) {
            diag_->note("engine", "no_lease", out.failure.message.c_str(), -1, DiagLevel::kWarn);
        }
        return out; // guard 析构时 `lease` 为空 → leaked 为 false
    }

    // ---- ② 输出容量 ----
    //
    // 容量由 `engine.plan` 给出。缺失时用"第一路输入长度"作提示并**留痕**：
    // 猜容量猜小了会拿到 `buffer_too_small`（显式失败，可接受），
    // 猜大了只是浪费内存；真正危险的是"猜了却不说"，那会让 S2-08 的
    // 端到端断言无法区分"形状对"和"刚好凑对"。
    std::vector<std::uint64_t> capacity = output_elements;
    if (capacity.size() < task.expected_output_count) {
        const std::uint64_t hint = task.inputs.empty() ? 0 : task.inputs[0].size();
        capacity.resize(task.expected_output_count, hint);
        if (diag_ != nullptr) {
            diag_->note(spec.op_id.c_str(), "output_capacity_guessed",
                        "engine.plan 未给出元素数，按第一路输入长度作容量提示", 0,
                        DiagLevel::kWarn);
        }
    }

    // ---- ③ 输入：这就是本调用真正喂进去的那一份 ----
    //
    // **不复制、不裁剪**（§10.10："M10 不再二次裁剪"）。`args` 是引用，
    // 下面测 `fed_counts` 测的就是它——不是 `task.inputs` 这个名字，
    // 而是"交给后端的那一份"。将来若有人在这里插一句裁剪，`fed_counts`
    // 会自动跟着变，M11 的第 ⑧ 项断言才不会退化成自证。
    const std::vector<std::vector<double>> &args = task.inputs;

    // ---- ④ 调用 ----
    if (probe_ != nullptr) {
        // N-01：每次跨插件调用都记线程。`what` 用稳定短码，便于定位违规点。
        const std::string what = "engine.invoke:" + task.op_id;
        probe_->on_cross_plugin_call(what.c_str());
    }

    // 租约在手才允许调。这条判定放在这里而不是靠"忘了 acquire 就会崩"：
    // 崩是症状，不是判据；而"没有租约也调成功了"（后端没检查）会让
    // F-16 的第二半（租约期间不卸载）永远测不出来。
    if (!guard.lease->held()) {
        ++invoke_without_lease_;
        out.failure.code = "no_lease";
        out.failure.message = "租约在调用前已失效";
        if (diag_ != nullptr) {
            diag_->note("engine", "lease_lost", out.failure.message.c_str(), -1, DiagLevel::kError);
        }
        return out;
    }
    ++invoke_calls_;

    const std::int64_t t0 = (clock_ != nullptr) ? clock_->monotonic_ms() : 0;
    EngineReply reply;
    {
        // 计数区间 = **真正调用引擎的那一段**，不含 plan、不含组装。
        // 把区间放大到整个 `execute()` 会让"引擎忙"的判断混进排队时间。
        GateGuard gate_guard(gate_, task.op_id);
        reply = guard.lease->invoke(task.op_id, task.parameters, args, capacity);
    }
    const std::int64_t t1 = (clock_ != nullptr) ? clock_->monotonic_ms() : 0;

    // 租约用完立刻归还：它保护的是"调用期间插件不被卸载"，调用结束就没事了。
    // 多持有会让并发的卸载请求一直排在 DRAINING。
    guard.release();

    // ---- ⑤ 状态码映射（F-16） ----
    const EngineStatusMapping mapping = map_engine_status(reply.status);
    if (!mapping.ok) {
        out.failure.code = mapping.code;
        out.failure.message = reply.error;
        if (out.failure.message.empty()) {
            out.failure.message = std::string("引擎返回状态码 ") + std::to_string(reply.status)
                    + "（" + mapping.code + "）";
        }
        if (reply.error_truncated) {
            // 错误文本被截断是**独立的事实**：只看 message 的人会以为
            // "引擎就说了这么多"。标志位必须单独留痕（§8.2 对诊断的同一要求）。
            if (diag_ != nullptr) {
                diag_->note(spec.op_id.c_str(), "engine_error_truncated", "引擎错误文本被截断",
                            static_cast<int>(reply.status), DiagLevel::kWarn);
            }
        }
        if (diag_ != nullptr) {
            diag_->note(spec.op_id.c_str(), mapping.code, out.failure.message.c_str(),
                        static_cast<int>(reply.status), DiagLevel::kError);
        }
        return out;
    }

    // ---- ⑥ 路数一致性 ----
    //
    // 后端返回的路数与请求的不一致 = 插件违约。这**不是**用户参数错，
    // 所以不能用 `invalid_argument` 这类码；M11 的第 ① 项还会再查一次
    // （对着目录的 `output_count`），两道检查不是重复：这里查的是"后端回了几个"，
    // 那里查的是"目录要求几个"。
    if (reply.outputs.size() != task.expected_output_count) {
        out.failure.code = "output_count_mismatch";
        out.failure.message = "请求 " + std::to_string(task.expected_output_count)
                + " 路输出，后端返回 " + std::to_string(reply.outputs.size()) + " 路";
        if (diag_ != nullptr) {
            diag_->note(spec.op_id.c_str(), "output_count_mismatch", out.failure.message.c_str(),
                        -1, DiagLevel::kError);
        }
        return out;
    }

    // ---- ⑦ 组 Candidate ----
    //
    // `written[i]` 是实际写入量；后端没回填时退化为该路 data 的长度。
    // 两者不一致是插件 bug，但**不在这里判**——M11 的第 ② 项会用
    // `product(dims) == count` 抓住它，而这里多判一次只会让错误码有两处来源。
    Candidate candidate;
    candidate.outputs.reserve(reply.outputs.size());
    for (std::size_t i = 0; i < reply.outputs.size(); ++i) {
        OutputDesc desc;
        desc.output_id = spec.op_id + "#" + std::to_string(i);
        // 语义名单独保留：`output_id` 是按位置编的，目录输出名才是
        // "哪一路是 feature / time_series" 的唯一事实。
        if (output_names != nullptr && i < output_names->size()) {
            desc.semantic_id = (*output_names)[i];
        }
        const std::uint64_t written =
                (i < reply.written.size()) ? reply.written[i] : reply.outputs[i].size();
        // 形状：S2 只有一维事实（写入量）。真正的多维形状来自 `engine.plan`，
        // 由 M11 的第 ② 项对账——这里不编造维度，编造出来的维度会让
        // `product(dims) == count` 变成自证。
        desc.dims = { written };
        desc.data = std::move(reply.outputs[i]);
        desc.dim_labels = { "samples" };
        candidate.outputs.push_back(std::move(desc));
    }

    // ★ 实测喂入点数（FIX-13c）。取 `args`，不取 `task.inputs` 的名义值。
    candidate.fed_counts.reserve(args.size());
    for (const std::vector<double> &a : args) {
        candidate.fed_counts.push_back(static_cast<std::uint64_t>(a.size()));
    }

    candidate.elapsed_ms = reply.elapsed_ms;
    if (clock_ != nullptr && t1 >= t0) {
        const std::uint64_t measured = static_cast<std::uint64_t>(t1 - t0);
        // 后端自报值与宿主实测值不一致时**以实测为准**：自报值来自插件，
        // 一个算错时间的插件不该污染"这次跑了多久"这个事实。
        if (measured != candidate.elapsed_ms && diag_ != nullptr) {
            // 两个耗时都要落盘：只写自报值无法判断插件到底报偏了多少。
            // `seq` 是事件总线关联序号（DiagnosticsSink.h: 无关联填 -1），
            // 旧代码把自报耗时塞进这里，语义不对，一并纠正。
            const std::string detail = "自报 " + std::to_string(candidate.elapsed_ms)
                    + " ms / 实测 " + std::to_string(measured) + " ms，采用实测值";
            diag_->note(spec.op_id.c_str(), "elapsed_mismatch", detail.c_str(), -1,
                        DiagLevel::kWarn);
        }
        candidate.elapsed_ms = measured;
    }

    out.ok = true;
    out.candidate = std::move(candidate);
    return out;
}

} // namespace application
} // namespace dva
