// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// M10 执行后端（P5-S2-05，对应 §10.10、F-16、N-01）
//
// ## F-16 的两半，各自防什么
//
// **① 未知码不得当成功**。ABI 的状态码是 `uint32`，`DVA_STATUS_MAX_KNOWN` 之外的
// 任何值都可能是新版插件引入的新语义。压成 `bool ok` 就永久丢了"这是哪个码"，
// 而默认当成功会让一次**真的失败**被记成"算完了"。这里对 0…8 逐值断言，
// 再对 9 / 99 / 0xFFFFFFFF 断言 `unknown_status_code` 且 `ok == false`。
//
// **② 租约期间不卸载插件**。判据不能是"代码里有一行 acquire"——那只是写法。
// 这里的判据是**行为**：在 `invoke` 回调内部**主动尝试卸载**，必须失败；
// `execute` 返回之后再试，必须成功。前者证明租约真的挡住了 `dlclose`，
// 后者证明租约真的被归还（否则插件永远排空不完，比 UAF 更难查）。
//
// ## 另外三条容易被写成摆设的断言
//
// **`fed_counts` 必须是实测**（FIX-13c）：给一个"输入 100 点、但声称分析 50 点"
// 的任务，断言 `fed_counts == {100}`。若实现取 `analysed_count`（请求值），
// 这条立刻红——而 M11 的第 ⑧ 项断言正是靠它才不会变成自证。
//
// **`DVA_STATUS_PARTIAL` 不得当成功**：分析算子的"部分输出"没有合法语义，
// 当成功就是把"只算了一半"发布成完整结果。
//
// **状态码常量与 ABI 逐值相同**：`application` 层不 include `abi/`（分层规则），
// 所以常量是复制来的。复制就会漂移，所以这里 include `dva_abi.h` 做对照——
// 测试是唯一被允许同时看见两边的翻译单元。
//
// DVA_MUTATION：
//   * 把 `map_engine_status` 的 `default:` 改成 `return {true, "ok"}` → F-16 变红；
//   * 把 `kEngineStatusPartial` 改判成 `{true, "ok"}` → partial 用例变红；
//   * 把 `guard.release()` 删掉 → "execute 之后能卸载"变红（租约没归还）；
//   * 把 `fed_counts` 改成取 `task.expected_output_count` 之类 → fed_counts 用例变红；
//   * 把 `LeaseGuard` 换成"acquire 后立刻 release" → "invoke 内卸载失败"变红。

#include "dva/application/ExecutionBackend.h"

#include "dva/abi/dva_abi.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DiagnosticsSink.h"
#include "dva/application/ports/EngineFacade.h"
#include "dva/application/ports/ThreadProbe.h"

#include <cstdio>
#include <string>
#include <vector>

#include "evidence.h"

namespace {

using namespace dva::application;
namespace domain = dva::domain;

int failures = 0;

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

// ---------------------------------------------------------------- 假插件
//
// 它同时扮演"插件控制块"和"租约"：`try_unload()` 就是 `PluginHost` 的卸载路径——
// 只有在 `active_ == 0` 时才能真的卸载（真实实现是 DRAINING 等 active_calls 归零）。

struct FakePlugin
{
    int active = 0; // 在途租约数
    bool unloaded = false; // 是否已卸载
    int acquire_calls = 0;
    /// 模拟"取到租约之后、调用之前插件被卸了"（DRAINING 的竞态窗口）。
    bool force_not_held = false;

    // 观测：invoke 时的状态快照
    int active_at_invoke = -1;
    bool unload_succeeded_during_invoke = false;

    // 可配置的返回
    std::uint32_t status = kEngineStatusOk;
    std::vector<std::vector<double>> outputs;
    std::vector<std::uint64_t> written;
    std::uint64_t elapsed_ms = 0;
    std::string error;
    bool error_truncated = false;
    int invoke_calls = 0;
    std::vector<std::vector<std::uint64_t>> seen_capacities;
    std::vector<std::vector<std::size_t>> seen_input_lengths;

    /// 卸载路径。租约还在手 → 返回 false（DRAINING 等不到 0）。
    bool try_unload()
    {
        if (active > 0) {
            return false;
        }
        unloaded = true;
        return true;
    }
};

class FakeLease final : public IEngineLease
{
public:
    explicit FakeLease(FakePlugin &p) : p_(p) { ++p_.active; }
    ~FakeLease() override { --p_.active; }

    EngineReply invoke(const OperatorId &, const ParameterSet &,
                       const std::vector<std::vector<double>> &inputs,
                       const std::vector<std::uint64_t> &output_elements) override
    {
        ++p_.invoke_calls;
        p_.active_at_invoke = p_.active;
        // ★ F-16 第二半的判据：调用期间主动尝试卸载，必须失败。
        p_.unload_succeeded_during_invoke = p_.try_unload();

        std::vector<std::size_t> lens;
        lens.reserve(inputs.size());
        for (const auto &in : inputs) {
            lens.push_back(in.size());
        }
        p_.seen_input_lengths.push_back(lens);
        p_.seen_capacities.push_back(output_elements);

        EngineReply reply;
        reply.status = p_.status;
        reply.outputs = p_.outputs;
        reply.written = p_.written;
        reply.elapsed_ms = p_.elapsed_ms;
        reply.error = p_.error;
        reply.error_truncated = p_.error_truncated;
        return reply;
    }

    bool held() const noexcept override
    {
        // `force_not_held` 模拟"取到租约之后、调用之前插件被卸了"。
        // 真实世界里这是 `try_acquire` 成功但 DRAINING 已经把它置为不可用的窗口。
        return !p_.force_not_held && p_.active > 0 && !p_.unloaded;
    }

private:
    FakePlugin &p_;
};

class FakeFacade final : public IEngineFacade
{
public:
    explicit FakeFacade(FakePlugin &p) : p_(p) { }

    std::unique_ptr<IEngineLease> acquire(const std::string &engine_id,
                                          std::string *reason) override
    {
        last_engine_id = engine_id;
        ++p_.acquire_calls;
        if (!reason_ok) {
            if (reason != nullptr) {
                *reason = reason_text;
            }
            return nullptr;
        }
        return std::unique_ptr<IEngineLease>(new FakeLease(p_));
    }

    bool available(const std::string &, std::string *reason) const override
    {
        if (!reason_ok && reason != nullptr) {
            *reason = reason_text;
        }
        return reason_ok;
    }

    bool reason_ok = true;
    std::string reason_text = "engine 未加载";
    std::string last_engine_id;

private:
    FakePlugin &p_;
};

// ---------------------------------------------------------------- 夹具

ExecutionTask make_task(std::vector<std::uint64_t> input_lengths,
                        std::uint32_t expected_outputs = 1)
{
    ExecutionTask task;
    task.tid = 7;
    task.op_id = "fft.spectrum";
    task.engine_id = "engine.m2c";
    task.expected_output_count = expected_outputs;
    for (std::uint64_t n : input_lengths) {
        task.inputs.push_back(std::vector<double>(static_cast<std::size_t>(n), 1.0));
    }
    return task;
}

domain::OpSpecView make_spec(std::uint32_t outputs = 1)
{
    domain::OpSpecView spec;
    spec.op_id = "fft.spectrum";
    spec.output_count = outputs;
    return spec;
}

std::vector<double> seq(std::size_t n)
{
    return std::vector<double>(n, 0.5);
}

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    // ================= F-16 ①：状态码判据表 =================
    //
    // 先钉"常量与 ABI 一致"。这一步红了就说明有人在一边改了值而没改另一边，
    // 后面所有映射断言都会在错误的基线上通过。
    {
        check(kEngineStatusOk == DVA_STATUS_OK, "F-16：OK 常量与 ABI 一致");
        check(kEngineStatusInvalidArgument == DVA_STATUS_INVALID_ARGUMENT,
              "F-16：INVALID_ARGUMENT 与 ABI 一致");
        check(kEngineStatusAbiMismatch == DVA_STATUS_ABI_MISMATCH,
              "F-16：ABI_MISMATCH 与 ABI 一致");
        check(kEngineStatusUnsupported == DVA_STATUS_UNSUPPORTED, "F-16：UNSUPPORTED 与 ABI 一致");
        check(kEngineStatusBufferTooSmall == DVA_STATUS_BUFFER_TOO_SMALL,
              "F-16：BUFFER_TOO_SMALL 与 ABI 一致");
        check(kEngineStatusInvalidValue == DVA_STATUS_INVALID_VALUE,
              "F-16：INVALID_VALUE 与 ABI 一致");
        check(kEngineStatusInternalError == DVA_STATUS_INTERNAL_ERROR,
              "F-16：INTERNAL_ERROR 与 ABI 一致");
        check(kEngineStatusCancelled == DVA_STATUS_CANCELLED, "F-16：CANCELLED 与 ABI 一致");
        check(kEngineStatusPartial == DVA_STATUS_PARTIAL, "F-16：PARTIAL 与 ABI 一致");
        check(kEngineStatusMaxKnown == DVA_STATUS_MAX_KNOWN,
              "F-16：MAX_KNOWN 与 ABI 一致（未知码的边界就是它）");
    }

    {
        // 只有 OK 是成功。
        check(map_engine_status(kEngineStatusOk).ok, "F-16：OK → ok");
        check(std::string(map_engine_status(kEngineStatusOk).code) == "ok", "F-16：OK 的码是 ok");

        const std::uint32_t known[] = {
            kEngineStatusInvalidArgument, kEngineStatusAbiMismatch,  kEngineStatusUnsupported,
            kEngineStatusBufferTooSmall,  kEngineStatusInvalidValue, kEngineStatusInternalError,
            kEngineStatusCancelled,       kEngineStatusPartial,
        };
        bool all_fail = true;
        for (std::uint32_t s : known) {
            if (map_engine_status(s).ok) {
                all_fail = false;
                std::printf("[FAIL] F-16：已知失败码 %u 被判成成功\n", s);
                ++failures;
            }
        }
        check(all_fail, "F-16：8 个已知失败码全部判成失败");

        check(std::string(map_engine_status(kEngineStatusBufferTooSmall).code)
                      == "buffer_too_small",
              "F-16：BUFFER_TOO_SMALL 的码可区分");
        check(std::string(map_engine_status(kEngineStatusCancelled).code) == "cancelled",
              "F-16：CANCELLED 的码可区分（用户取消不是崩溃）");
        check(std::string(map_engine_status(kEngineStatusPartial).code) == "partial_output",
              "F-16：PARTIAL 判成 partial_output（**不是**成功）");
        check(!map_engine_status(kEngineStatusPartial).ok,
              "F-16：PARTIAL 不得当成功（部分输出没有合法语义）");

        // ★ 未知码：这是 F-16 的核心。
        const std::uint32_t unknown[] = { kEngineStatusMaxKnown + 1, 99, 0xFFFFFFFFu };
        bool all_unknown = true;
        for (std::uint32_t s : unknown) {
            const EngineStatusMapping m = map_engine_status(s);
            if (m.ok || std::string(m.code) != "unknown_status_code") {
                all_unknown = false;
                std::printf("[FAIL] F-16：未知码 %u 没有被判成 unknown_status_code\n", s);
                ++failures;
            }
        }
        check(all_unknown, "F-16：9 / 99 / 0xFFFFFFFF 全部判成 unknown_status_code 且不是成功");
    }

    // ================= F-16 ②：未知码走完整条 execute 链 =================
    {
        FakePlugin plugin;
        plugin.status = 42; // 未知码
        plugin.error = "engine 说了句宿主不懂的话";
        FakeFacade facade(plugin);
        ExecutionBackend backend(facade);

        const ExecutionOutcome out =
                backend.execute(make_task({ 100 }), make_spec(), { std::uint64_t{ 100 } });
        check(!out.ok, "F-16：未知码 → execute 失败（不是成功）");
        check(out.failure.code == "unknown_status_code", "F-16：失败码是 unknown_status_code");
        check(!out.candidate.outputs.size(), "F-16：失败时没有候选输出");
        check(!out.failure.retryable(), "F-16：未知码不可重试（重试结果一样）");
    }

    // ================= 租约覆盖整个调用 =================
    {
        FakePlugin plugin;
        plugin.outputs = { seq(4) };
        plugin.written = { 4 };
        FakeFacade facade(plugin);
        ExecutionBackend backend(facade);

        const ExecutionOutcome out =
                backend.execute(make_task({ 100 }), make_spec(), { std::uint64_t{ 4 } });
        check(out.ok, "租约：正常调用成功");
        check(plugin.acquire_calls == 1, "租约：一次 execute 只取一次租约");
        check(plugin.active_at_invoke == 1, "租约：invoke 时租约处于持有状态");
        check(!plugin.unload_succeeded_during_invoke,
              "租约：**调用期间卸载失败**（插件不会被 dlclose）");
        check(plugin.active == 0, "租约：execute 返回后已归还");
        check(plugin.try_unload(), "租约：execute 之后插件可以卸载");
        check(backend.invoke_calls() == 1, "租约：真的调了一次后端");
        check(backend.invoke_without_lease() == 0, "租约：没有一次调用发生在无租约状态");
        check(!backend.lease_leaked(), "租约：没有泄漏");
        check(facade.last_engine_id == "engine.m2c", "租约：用的是任务声明的 engine_id");
    }

    // ---- 取不到租约 → 显式失败，且**不调**后端 ----
    {
        FakePlugin plugin;
        FakeFacade facade(plugin);
        facade.reason_ok = false;
        facade.reason_text = "engine 正在排空";
        ExecutionBackend backend(facade);

        const ExecutionOutcome out =
                backend.execute(make_task({ 100 }), make_spec(), { std::uint64_t{ 100 } });
        check(!out.ok, "无租约 → 失败");
        check(out.failure.code == "no_lease", "无租约 → 失败码 no_lease");
        check(out.failure.message == "engine 正在排空", "无租约 → 带上原因（不是空话）");
        check(plugin.invoke_calls == 0, "无租约 → **一次后端调用都没有**");
        check(out.failure.retryable(), "无租约 → 可重试（排空完就能调）");
        check(!backend.lease_leaked(), "无租约 → 不算泄漏");
    }

    // ---- 租约在调用前失效 → 必须拒绝调用，而不是"打到已卸载的代码上" ----
    //
    // 这条覆盖 `acquire()` 成功但 DRAINING 已经把插件置为不可用的窗口。
    // 真实后果是 `dlclose` 之后再执行插件代码（P1 的 UAF 就是这么来的），
    // 所以判据必须是"**一次都没调**"，而不是"调了但失败了"。
    {
        FakePlugin plugin;
        plugin.force_not_held = true;
        FakeFacade facade(plugin);
        RecordingDiagnosticsSink diag;
        ExecutionBackend backend(facade, nullptr, nullptr, &diag);

        const ExecutionOutcome out =
                backend.execute(make_task({ 100 }), make_spec(), { std::uint64_t{ 100 } });
        check(!out.ok, "租约失效：失败");
        check(out.failure.code == "no_lease", "租约失效：失败码 no_lease");
        check(plugin.invoke_calls == 0, "租约失效：**一次后端调用都没有**");
        check(backend.invoke_without_lease() == 1, "租约失效：无租约调用计数为 1（可观测）");
        check(diag.has_error("lease_lost"), "租约失效：按 error 级记 lease_lost");
        check(plugin.active == 0, "租约失效：租约仍然被归还了（没有泄漏）");
    }

    // ================= fed_counts 是实测，不是请求值 =================
    {
        FakePlugin plugin;
        plugin.outputs = { seq(10) };
        plugin.written = { 10 };
        FakeFacade facade(plugin);
        ExecutionBackend backend(facade);

        // 输入两路，长度 100 与 250。
        const ExecutionOutcome out =
                backend.execute(make_task({ 100, 250 }, /*expected_outputs=*/1), make_spec(1),
                                { std::uint64_t{ 10 } });
        check(out.ok, "fed_counts：调用成功");
        check(out.candidate.fed_counts.size() == 2, "fed_counts：两路各一个数");
        check(out.candidate.fed_counts[0] == 100 && out.candidate.fed_counts[1] == 250,
              "fed_counts：等于**实际喂入**长度（100 / 250）");
        check(plugin.seen_input_lengths.size() == 1, "fed_counts：后端被调用一次");
        if (!plugin.seen_input_lengths.empty()) {
            const auto &lens = plugin.seen_input_lengths[0];
            check(lens.size() == 2 && lens[0] == 100 && lens[1] == 250,
                  "fed_counts：与后端实际收到的长度一致（同一份 args）");
        }
    }

    // ================= 输出容量：显式给 / 猜出来 =================
    {
        FakePlugin plugin;
        plugin.outputs = { seq(8) };
        plugin.written = { 8 };
        FakeFacade facade(plugin);
        RecordingDiagnosticsSink diag;
        ExecutionBackend backend(facade, nullptr, nullptr, &diag);

        const ExecutionOutcome out =
                backend.execute(make_task({ 100 }), make_spec(), { std::uint64_t{ 8 } });
        check(out.ok, "容量：显式容量时成功");
        check(!plugin.seen_capacities.empty()
                      && plugin.seen_capacities[0] == std::vector<std::uint64_t>{ 8 },
              "容量：显式容量原样传给后端");
        check(!diag.has("output_capacity_guessed"), "容量：显式给容量时**不**报猜测诊断");
    }
    {
        FakePlugin plugin;
        plugin.outputs = { seq(100) };
        plugin.written = { 100 };
        FakeFacade facade(plugin);
        RecordingDiagnosticsSink diag;
        ExecutionBackend backend(facade, nullptr, nullptr, &diag);

        const ExecutionOutcome out = backend.execute(make_task({ 100 }), make_spec(), {});
        check(out.ok, "容量：未给容量时仍能调用（用输入长度作提示）");
        check(!plugin.seen_capacities.empty()
                      && plugin.seen_capacities[0] == std::vector<std::uint64_t>{ 100 },
              "容量：猜测值 = 第一路输入长度");
        check(diag.has("output_capacity_guessed"), "容量：猜容量必须留诊断（不许静默）");
    }

    // ================= 路数不一致 = 插件违约 =================
    {
        FakePlugin plugin;
        plugin.outputs = { seq(4) }; // 只回 1 路
        plugin.written = { 4 };
        FakeFacade facade(plugin);
        ExecutionBackend backend(facade);

        const ExecutionOutcome out =
                backend.execute(make_task({ 100 }, /*expected_outputs=*/2), make_spec(2),
                                { std::uint64_t{ 4 }, std::uint64_t{ 4 } });
        check(!out.ok, "路数：请求 2 路只回 1 路 → 失败");
        check(out.failure.code == "output_count_mismatch",
              "路数：失败码是 output_count_mismatch（不是用户参数错）");
    }

    // ================= 错误文本被截断要单独留痕 =================
    {
        FakePlugin plugin;
        plugin.status = kEngineStatusInternalError;
        plugin.error = "算到一半炸了";
        plugin.error_truncated = true;
        FakeFacade facade(plugin);
        RecordingDiagnosticsSink diag;
        ExecutionBackend backend(facade, nullptr, nullptr, &diag);

        const ExecutionOutcome out =
                backend.execute(make_task({ 100 }), make_spec(), { std::uint64_t{ 100 } });
        check(!out.ok, "截断：失败");
        check(out.failure.code == "internal_error", "截断：码是 internal_error");
        check(diag.has("engine_error_truncated"),
              "截断：错误文本被截断这件事有独立诊断（不靠人眼看文案）");
        check(diag.has_error("internal_error"), "截断：引擎错误按 error 级记录");
    }

    // ================= 耗时以宿主实测为准 =================
    {
        FakePlugin plugin;
        plugin.outputs = { seq(4) };
        plugin.written = { 4 };
        plugin.elapsed_ms = 999999; // 后端瞎报
        FakeFacade facade(plugin);
        ManualClock clock;
        RecordingDiagnosticsSink diag;
        ExecutionBackend backend(facade, &clock, nullptr, &diag);

        clock.advance(7);
        const ExecutionOutcome out =
                backend.execute(make_task({ 100 }), make_spec(), { std::uint64_t{ 4 } });
        check(out.ok, "耗时：成功");
        check(out.candidate.elapsed_ms == 0,
              "耗时：同一时刻的两次读数 → 0 ms（不采信后端自报的 999999）");
        check(diag.has("elapsed_mismatch"), "耗时：不一致要留诊断");
        // S4：两个耗时都要落盘；只写自报值无法判断插件到底报偏了多少。
        bool both_elapsed = false;
        for (const auto &e : diag.entries()) {
            if (e.code != "elapsed_mismatch") {
                continue;
            }
            // 查具体数值，不查「实测」二字：只查字样会被任何含该词的文案满足，
            // 哪怕实测值根本没写进去（S4 变异证明抓到的正是这个假绿）。
            both_elapsed = e.detail.find("999999") != std::string::npos
                    && e.detail.find("实测 0") != std::string::npos;
        }
        check(both_elapsed, "耗时：诊断 detail 同时含自报 999999 与实测值");
    }

    // ================= N-01：跨插件调用必须过线程探针 =================
    {
        FakePlugin plugin;
        plugin.outputs = { seq(4) };
        plugin.written = { 4 };
        FakeFacade facade(plugin);
        RecordingThreadProbe probe(RecordingThreadProbe::current_thread_id());
        ExecutionBackend backend(facade, nullptr, &probe);

        const ExecutionOutcome out =
                backend.execute(make_task({ 100 }), make_spec(), { std::uint64_t{ 4 } });
        check(out.ok, "N-01：调用成功");
        check(probe.calls().size() == 1, "N-01：一次跨插件调用记一条");
        if (!probe.calls().empty()) {
            check(probe.calls()[0].what == "engine.invoke:fft.spectrum",
                  "N-01：探针记的是稳定短码（含 op_id）");
        }
        // 本用例故意在"UI 线程"上调用，所以违规计数必须是 1——
        // 这证明探针**真的能红**，而不是永远返回 true 的摆设。
        check(probe.violation_count() == 1, "N-01：在 UI 线程调用会被记成违规（探针有牙）");
    }

    // ================= stub 也走同一条路 =================
    {
        StubOkEngine ok_engine;
        ExecutionBackend backend(ok_engine);
        const ExecutionOutcome out =
                backend.execute(make_task({ 6 }), make_spec(1), { std::uint64_t{ 6 } });
        check(out.ok, "stub：StubOkEngine 成功");
        check(out.candidate.outputs.size() == 1, "stub：一路输出");
        check(out.candidate.fed_counts.size() == 1 && out.candidate.fed_counts[0] == 6,
              "stub：fed_counts 仍是实测");
    }
    {
        StubFailEngine fail_engine(kEngineStatusUnsupported, "不支持");
        ExecutionBackend backend(fail_engine);
        const ExecutionOutcome out =
                backend.execute(make_task({ 6 }), make_spec(1), { std::uint64_t{ 6 } });
        check(!out.ok, "stub：StubFailEngine 失败");
        check(out.failure.code == "unsupported", "stub：失败码 unsupported");
    }

    evidence.set_failures(failures);
    if (failures != 0) {
        std::printf("\n%d 条断言失败\n", failures);
        return 1;
    }
    std::printf("\n全部通过\n");
    return 0;
}
