// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 注入端口的默认实现与 stub（P5-S1-08）
//
// 为什么所有端口的实现挤在一个 .cpp 里：它们各自只有几行，按端口拆成五个文件
// 会让 `src/application` 多出五个"只包含一个 3 行函数"的翻译单元，编译期与
// 审查成本都上升。**端口本身仍然是分开的头**（谁依赖哪个端口一目了然），
// 只有实现放在一起。
//
// 纪律：本文件**不得** include `platform/`、`bridge/`、`json/`。
// 真实适配器在 `apps/dva/adapters`（`LogDiagnosticsSink`）。

#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DiagnosticsSink.h"
#include "dva/application/ports/EngineFacade.h"
#include "dva/application/ports/ReaderFactory.h"
#include "dva/application/ports/ResultStore.h"
#include "dva/application/ports/ThreadProbe.h"
#include "dva/application/ports/WorkerLauncher.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <memory>
#include <thread>
#include <utility>

namespace dva {
namespace application {

// ------------------------------------------------------- IReaderFactory

ReaderLifecycleCounters &reader_lifecycle_counters() noexcept
{
    // 函数内静态：第一次调用时构造，析构在进程退出时。**不用单例类**——
    // 单例会诱导别人写 `ReaderFactory::instance()` 再把状态挂上去，而这里
    // 需要的是"进程级的三个计数器"，不是"一个全局对象"。
    static ReaderLifecycleCounters counters;
    return counters;
}

// ------------------------------------------------------------------ IClock

std::int64_t SteadyClock::monotonic_ms() const
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
}

std::int64_t SteadyClock::wallclock_unix_ms() const
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
}

// ------------------------------------------------------------ IThreadProbe

std::uint64_t RecordingThreadProbe::current_thread_id()
{
    return static_cast<std::uint64_t>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
}

RecordingThreadProbe::RecordingThreadProbe(std::uint64_t ui_thread_id) : ui_thread_id_(ui_thread_id)
{
}

void RecordingThreadProbe::on_cross_plugin_call(const char *what)
{
    const std::uint64_t tid = current_thread_id();
    std::lock_guard<std::mutex> lock(mu_);
    calls_.push_back(Call{ what == nullptr ? "" : what, tid, tid == ui_thread_id_ });
}

bool RecordingThreadProbe::all_calls_off_ui_thread() const
{
    std::lock_guard<std::mutex> lock(mu_);
    for (const Call &call : calls_) {
        if (call.on_ui_thread) {
            return false;
        }
    }
    return true;
}

std::vector<RecordingThreadProbe::Call> RecordingThreadProbe::calls() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return calls_;
}

std::size_t RecordingThreadProbe::violation_count() const
{
    std::lock_guard<std::mutex> lock(mu_);
    std::size_t n = 0;
    for (const Call &call : calls_) {
        if (call.on_ui_thread) {
            ++n;
        }
    }
    return n;
}

// ------------------------------------------------------- IDiagnosticsSink

void RecordingDiagnosticsSink::note(const char *subject, const char *code, const char *detail,
                                    std::int64_t seq, DiagLevel level)
{
    std::lock_guard<std::mutex> lock(mu_);
    entries_.push_back(Entry{ subject == nullptr ? "" : subject, code == nullptr ? "" : code,
                              detail == nullptr ? "" : detail, seq, level });
}

bool RecordingDiagnosticsSink::has_error(const std::string &code) const
{
    std::lock_guard<std::mutex> lock(mu_);
    for (const Entry &e : entries_) {
        if (e.code == code && e.level == DiagLevel::kError) {
            return true;
        }
    }
    return false;
}

std::vector<RecordingDiagnosticsSink::Entry> RecordingDiagnosticsSink::entries() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return entries_;
}

std::size_t RecordingDiagnosticsSink::count_of(const std::string &code) const
{
    std::lock_guard<std::mutex> lock(mu_);
    std::size_t n = 0;
    for (const Entry &entry : entries_) {
        if (entry.code == code) {
            ++n;
        }
    }
    return n;
}

// ---------------------------------------------------------- IResultStore

bool InMemoryResultStore::commit(const AnalysisResult &result, std::string *err,
                                 ResultId *canonical)
{
    std::lock_guard<std::mutex> lock(mu_);
    if (fail_commits_ > 0) {
        --fail_commits_;
        if (err != nullptr) {
            *err = "store_full";
        }
        return false;
    }
    // 幂等键 = ResultId。同 id + **同 task** ⇒ 幂等重试，视为成功且不覆盖
    // （覆盖会让"已发布"的结果在别人手里变成另一个对象，这正是 §8.7 要消除的窗口）。
    //
    // 但同 id + **不同 task** 是另一件事：那是 id 撞车。早先这里用 `emplace`
    // 一把梭，撞车时**返回 true 却保留旧载荷**——任务报 `Succeeded`，UI 拿
    // result_id 一查得到的是**别人那份数据**。这正是"结果串位"这一类静默错误，
    // 而且它连一条诊断都不会留。P5-S2-08 的 SC-04a④ 就是在两个装配器各自从 1
    // 开始编号时撞上的：三条断言里两条绿、一条红在"channel_id 不对"上，看起来
    // 像 M11 的实现缺陷。
    //
    // 所以撞车必须**报失败**，让 `promote_locked` 走 `publish_failed`，
    // 任务变 `Failed` 而不是"成功但结果不是你的"。
    const auto existing = results_.find(result.result_id);
    if (existing != results_.end()) {
        if (existing->second->task_id == result.task_id) {
            return true; // 幂等重试
        }
        if (err != nullptr) {
            *err = "result_id_collision";
        }
        return false;
    }
    // 拷一次进 shared_ptr：commit 的入参本来就是 const&，这一次拷贝无法避免，
    // 但它换来的是"之后所有取用都是零拷贝"。
    results_.emplace(result.result_id, std::make_shared<const AnalysisResult>(result));
    if (canonical != nullptr) {
        *canonical = result.result_id;
    }
    if (!result.cache_key.empty()) {
        cache_keys_[result.cache_key] = result.result_id;
    }
    return true;
}

std::optional<ResultId> InMemoryResultStore::find_by_cache_key(std::string_view key)
{
    std::lock_guard<std::mutex> lock(mu_);
    if (key.empty()) {
        return std::nullopt;
    }
    const auto it = cache_keys_.find(std::string(key));
    if (it == cache_keys_.end()) {
        return std::nullopt;
    }
    // 与 SQLite 实现同一条纪律：结果已经不在了就不算命中（否则 acquire 拿到空）。
    if (results_.find(it->second) == results_.end()) {
        return std::nullopt;
    }
    return it->second;
}

bool InMemoryResultStore::query(ResultId id, AnalysisResult *out)
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = results_.find(id);
    if (it == results_.end()) {
        return false;
    }
    if (out != nullptr) {
        *out = *it->second; // 兼容包装：按值拷出（P5 已冻结的调用点零改动）
    }
    return true;
}

std::shared_ptr<const AnalysisResult> InMemoryResultStore::acquire(ResultId id)
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = results_.find(id);
    if (it == results_.end()) {
        return nullptr;
    }
    return it->second; // 加一次引用计数；erase 之后这个句柄仍然有效
}

bool InMemoryResultStore::erase(ResultId id, std::string *err)
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto erased = results_.erase(id);
    if (erased == 0 && err != nullptr) {
        *err = "not_found";
    }
    return erased > 0;
}

std::size_t InMemoryResultStore::size() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return results_.size();
}

void InMemoryResultStore::fail_next_commit(int times)
{
    std::lock_guard<std::mutex> lock(mu_);
    fail_commits_ = times;
}

// --------------------------------------------------------- IEngineFacade
//
// S2-05 把端口改成租约形态（理由见头文件）。两个 stub 跟着改，形状不变：
// "恒成功 / 恒失败"。租约用最简单的实现——它不模拟卸载，因为
// "租约期间不卸载"这件事的判据在 `PluginHost` 的 DRAINING 路径上，
// 由 `p5.execution_backend` 用**受控的**假租约（`held()` 会翻假）来测，
// 而不是让 stub 假装自己是插件。

namespace {

/// stub 的租约：`held_` 恒真，`invoke` 交给回调。
class StubLease final : public IEngineLease
{
public:
    using InvokeFn = std::function<EngineReply(const OperatorId &, const ParameterSet &,
                                               const std::vector<std::vector<double>> &,
                                               const std::vector<std::uint64_t> &)>;

    explicit StubLease(InvokeFn fn) : fn_(std::move(fn)) { }

    EngineReply invoke(const OperatorId &op_id, const ParameterSet &params,
                       const std::vector<std::vector<double>> &inputs,
                       const std::vector<std::uint64_t> &output_elements) override
    {
        return fn_(op_id, params, inputs, output_elements);
    }
    bool held() const noexcept override { return true; }

private:
    InvokeFn fn_;
};

} // namespace

std::unique_ptr<IEngineLease> StubOkEngine::acquire(const std::string &, std::string *)
{
    return std::unique_ptr<IEngineLease>(
            new StubLease([](const OperatorId &, const ParameterSet &,
                             const std::vector<std::vector<double>> &inputs,
                             const std::vector<std::uint64_t> &output_elements) {
                EngineReply reply;
                reply.status = kEngineStatusOk;
                // 每路输出：容量允许就返回与第一路输入等长的序列（用累加和做一次
                // 可观测的变换，让"输出确实是算出来的"可断言）。
                const std::size_t n = inputs.empty() ? 0 : inputs[0].size();
                const std::size_t outs = output_elements.empty() ? 1 : output_elements.size();
                double sum = 0.0;
                if (!inputs.empty()) {
                    for (double v : inputs[0]) {
                        sum += v;
                    }
                }
                reply.outputs.reserve(outs);
                reply.written.reserve(outs);
                for (std::size_t i = 0; i < outs; ++i) {
                    const std::uint64_t cap = output_elements[i];
                    const std::uint64_t n_write = (cap == 0)
                            ? static_cast<std::uint64_t>(n)
                            : std::min<std::uint64_t>(cap, n == 0 ? 1 : n);
                    reply.outputs.push_back(
                            std::vector<double>(static_cast<std::size_t>(n_write), sum));
                    reply.written.push_back(n_write);
                }
                return reply;
            }));
}

bool StubOkEngine::available(const std::string &, std::string *) const
{
    return true;
}

std::unique_ptr<IEngineLease> StubFailEngine::acquire(const std::string &, std::string *)
{
    const std::uint32_t status = status_;
    const std::string message = message_;
    return std::unique_ptr<IEngineLease>(
            new StubLease([status, message](const OperatorId &, const ParameterSet &,
                                            const std::vector<std::vector<double>> &,
                                            const std::vector<std::uint64_t> &) {
                EngineReply reply;
                reply.status = status;
                reply.error = message;
                return reply;
            }));
}

bool StubFailEngine::available(const std::string &, std::string *) const
{
    return true; // "可用但会失败"——与"不可用"是两件事，F-16 测的是前者。
}

} // namespace application
} // namespace dva
