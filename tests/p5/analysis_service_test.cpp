// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 分析服务八步校验（P5-S2-04，对应 §10.5、F-44、F-45、F-46、F-30、SC-09）
//
// ## 三条判据各自防的是什么
//
// **F-44**（`count == 0 && start > 0` 必须被接受）：v2.1 在第 1 步就把这个组合
// 判成"区间非法"，而它是"从 start 取到末尾"这个最常用写法。断言必须走完整条
// 提交链（真的建出任务），只断言"没报 invalid_request"不够——实现完全可能在
// 第 4 步再拒一次。
//
// **F-45**（`uint64` 回绕不得变成合法区间）：`start + count > len` 在
// `start = 2^64-1, count = 2` 时回绕成 1，判成合法。断言它被 `resolve_range`
// 拒掉——按 §4.2.1 的 F-45 行，明细是 `StartOutOfRange`（`start` 本身就越界），
// 不是 `SpanOutOfRange`。判据是"**被拒**"，码只是用来区分拒在哪一步。
//
// **F-46**（区间错与能力超限不混报）：两者都返回"不能提交"，但错误码必须
// 分别是 `invalid_request` 与 `capability_exceeded`。混报会让用户换个算子重试，
// 而真正的问题是他给的区间越界了。
//
// **SC-09**（无效请求无副作用）：1000 次拒绝之后，任务数、账本、队列深度
// 全部不变。这条是"错误路径不泄漏"的唯一机器判据——泄漏时程序照常返回错误，
// 只有计数能发现。
//
// DVA_MUTATION：
//   * 在第 1 步加回 `if (count == 0 && start != 0) return InvalidRequest` → F-44 变红；
//   * 把第 4 步换成 `start + count > len` 的写法 → F-45 变红；
//   * 把 `capability_exceeded` 改成 `invalid_request` → F-46 变红；
//   * 把 `enqueue` 失败分支里的 `tasks_.erase(tid)` 删掉 → SC-09 的任务数变红。

#include "dva/application/AnalysisService.h"
#include "dva/application/Ingestion.h"
#include "dva/application/Range.h"
#include "dva/application/RunRepository.h"
#include "dva/application/Scheduler.h"
#include "dva/application/TaskManager.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/OpCatalog.h"
#include "dva/application/ports/ResultStore.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "evidence.h"
#include "rss.h"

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

class FakeCatalog final : public IOpCatalog
{
public:
    bool is_loaded = true;
    bool backend = true;
    OpCaps caps;
    std::string algorithm_version = "1.0.0";

    std::optional<CatalogEntry> find(const std::string &op_id) const override
    {
        if (op_id != "fft.spectrum") {
            return std::nullopt;
        }
        CatalogEntry e;
        e.spec.op_id = op_id;
        e.spec.output_count = 1;
        e.caps = caps;
        e.algorithm_version = algorithm_version;
        return e;
    }
    bool has_backend(const std::string &) const override { return backend; }
    bool loaded() const override { return is_loaded; }
};

class NoopRunner final : public ITaskRunner
{
public:
    /// 被调用次数。**只在 `Scheduler::execute` 的 `tasks_.start()` 成功之后**
    /// 才会涨（`start()` 失败走的是 `commit_terminal(Failed, "not_started")` 分支，
    /// 根本到不了 runner）。所以它是"任务真的开始执行了"的精确探针——
    /// 比 `Scheduler::dispatched()` 强：后者在**交接给工作线程那一刻**就计数，
    /// `start()` 失败也照样涨（已用变异验证）。
    std::atomic<int> calls{ 0 };

    RunnerOutcome run(const ExecutionTask &) override
    {
        ++calls;
        return RunnerOutcome{};
    }
};

/// 造一个只有一条通道、长度为 `len` 的已解析数据集。
ParsedRun make_run(std::uint64_t len, double fs)
{
    ParsedRun run;
    domain::Channel ch;
    ch.id = 0;
    ch.name = "中减输入水平";
    ch.unit = "g";
    ch.kind = domain::ChannelKind::sync;
    ch.sample_count = len;
    domain::UniformTimeAxis axis;
    axis.sample_rate_hz = fs;
    ch.axis = domain::AxisSpec::make_uniform_time(axis);
    run.run.channels.push_back(ch);
    run.samples[0] = std::vector<double>(static_cast<std::size_t>(len), 0.5);
    return run;
}

/// 测试夹具：把六个依赖装好，只暴露测试要断言的东西。
struct Fixture
{
    ManualClock clock;
    InMemoryRunRepository repo;
    FakeCatalog catalog;
    ResourceLedger ledger;
    InMemoryResultStore store;
    NoopRunner runner;
    TaskManager tasks;
    Scheduler scheduler;
    AnalysisService svc;
    TestRunId run_id = 0;

    explicit Fixture(std::uint64_t budget = 1ULL << 30, std::uint64_t len = 10000,
                     bool start_scheduler = true)
        : ledger(budget),
          tasks(ledger, clock, store),
          scheduler(tasks, clock, runner, nullptr),
          svc(repo, catalog, tasks, scheduler, ledger, clock, nullptr, nullptr)
    {
        catalog.caps.max_samples = 0;
        run_id = repo.add(make_run(len, 25600.0));
        // `start_scheduler = false` 只给"队列满"那个用例：队列要**填满**就必须
        // 没人取。这里若照常起调度器，`NoopRunner` 会瞬间跑完并腾出槽位，
        // 队列深度永远回落到 0，`queue_full` 就变成不可达——用例只能靠"多试几次
        // 碰运气"，那正是假绿的标准形态。
        if (start_scheduler) {
            scheduler.start();
        }
    }
    ~Fixture() { scheduler.stop(); }

    AnalysisRequest request(std::uint64_t start, std::uint64_t count,
                            InputPolicy policy = InputPolicy::kRejectIfExceeds) const
    {
        AnalysisRequest req;
        InputRef in;
        in.run = run_id;
        in.channel = 0;
        in.start = start;
        in.count = count;
        req.inputs.push_back(in);
        req.operator_id = "fft.spectrum";
        req.options.input_policy = policy;
        return req;
    }
};

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    // ---- F-44：count == 0 且 start > 0 必须被接受 ----
    {
        Fixture f;
        const SubmitOutcome out = f.svc.submit(f.request(100, 0), TaskClass::kInteractive);
        check(out.ok, "F-44：count==0 && start>0 **被接受**（从 start 取到末尾）");
        check(out.task.ranges.size() == 1, "F-44：产出一条区间");
        if (!out.task.ranges.empty()) {
            const InputRange &r = out.task.ranges[0];
            check(r.start == 100, "F-44：区间起点 100");
            check(r.requested_span == 9900, "F-44：展开后 9900 点（10000 - 100）");
            check(r.count == 0, "F-44：count 保留用户原值 0（可追溯）");
            check(r.analysed_count == 9900, "F-44：实际分析 9900 点");
            check(r.decision == std::string("as_requested"), "F-44：决策 as_requested");
        }
        check(f.svc.trace().size() == 6, "F-44：六步校验全部通过（6 条 ok 轨迹）");
    }

    // ---- F-45：uint64 回绕不得变成合法区间 ----
    {
        Fixture f;
        const std::uint64_t huge = ~std::uint64_t{ 0 }; // 2^64 - 1
        const SubmitOutcome out = f.svc.submit(f.request(huge, 2), TaskClass::kInteractive);
        check(!out.ok, "F-45：start=2^64-1, count=2 被拒");
        check(out.error.code == submit_code::kInvalidRequest, "F-45：错误码 invalid_request");
        // 明细按 §4.2.1 / 设计 F-45 行：`start = 2^64-1` 的 `start` 本身就越界，
        // 所以是 `StartOutOfRange`（不是 `SpanOutOfRange`）。**关键不在于哪个码**，
        // 而在于它被拒了——`start + count > len` 的写法在这里会回绕成 1 而放行。
        check(out.error.detail == std::string("StartOutOfRange"),
              "F-45：明细是 StartOutOfRange（没有因回绕而放行）");

        // start 恰好等于长度：也非法（区间为空）
        const SubmitOutcome out2 = f.svc.submit(f.request(10000, 1), TaskClass::kInteractive);
        check(!out2.ok, "F-45：start == len 被拒");
        check(out2.error.detail == std::string("StartOutOfRange"), "F-45：明细是 StartOutOfRange");

        // 合法边界：start = len - 1, count = 1
        const SubmitOutcome out3 = f.svc.submit(f.request(9999, 1), TaskClass::kInteractive);
        check(out3.ok, "F-45：最后一个样本是合法的");
    }

    // ---- F-46：区间错与能力超限不混报 ----
    {
        Fixture f;
        f.catalog.caps.max_samples = 1000; // 算子只能吃 1000 点

        // (a) 区间本身合法，但超上限 → capability_exceeded
        const SubmitOutcome a = f.svc.submit(f.request(0, 5000), TaskClass::kInteractive);
        check(!a.ok, "F-46(a)：5000 点超 1000 上限 → 被拒");
        check(a.error.code == submit_code::kCapabilityExceeded,
              "F-46(a)：错误码 capability_exceeded");

        // (b) 区间越界 → invalid_request（即使它同时也超上限）
        const SubmitOutcome b = f.svc.submit(f.request(9990, 5000), TaskClass::kInteractive);
        check(!b.ok, "F-46(b)：越界区间 → 被拒");
        check(b.error.code == submit_code::kInvalidRequest,
              "F-46(b)：错误码 invalid_request（**不是** capability_exceeded）");
        check(b.error.code != a.error.code, "F-46：两者错误码可区分");

        // (c) kFirstN 显式截断：允许，但必须回写 truncated 信息
        const SubmitOutcome c =
                f.svc.submit(f.request(0, 5000, InputPolicy::kFirstN), TaskClass::kInteractive);
        check(c.ok, "F-46(c)：kFirstN 策略下超限被允许");
        if (c.ok) {
            check(c.task.ranges[0].analysed_count == 1000, "F-46(c)：实际分析 1000 点");
            check(c.task.ranges[0].decision == std::string("first_n"),
                  "F-46(c)：决策记为 first_n（**不是** as_requested，禁止静默截断）");
        }
    }

    // ---- 能力：不可取消算子 + require_cancellable → 拒绝 ----
    {
        Fixture f;
        f.catalog.caps.cancel = false;
        AnalysisRequest req = f.request(0, 100);
        req.options.require_cancellable = true;
        const SubmitOutcome out = f.svc.submit(req, TaskClass::kInteractive);
        check(!out.ok, "不可取消算子 + require_cancellable → 拒绝");
        check(out.error.code == submit_code::kUnsupportedCapability,
              "错误码 unsupported_capability（如实拒绝，不假装可取消）");
    }

    // ---- 目录未加载 / 算子未注册 / 无引擎 ----
    {
        Fixture f;
        f.catalog.is_loaded = false;
        const SubmitOutcome a = f.svc.submit(f.request(0, 100), TaskClass::kInteractive);
        check(!a.ok && a.error.code == submit_code::kUnsupportedCapability,
              "目录未加载 → 拒绝所有请求（不当成无限制）");

        Fixture g;
        AnalysisRequest req = g.request(0, 100);
        req.operator_id = "no.such.op";
        const SubmitOutcome b = g.svc.submit(req, TaskClass::kInteractive);
        check(!b.ok && b.error.code == submit_code::kUnsupportedCapability,
              "算子未注册 → unsupported_capability");

        Fixture h;
        h.catalog.backend = false;
        const SubmitOutcome c = h.svc.submit(h.request(0, 100), TaskClass::kInteractive);
        check(!c.ok && c.error.code == submit_code::kUnsupportedCapability,
              "无可用引擎 → unsupported_capability");
    }

    // ---- 引用：run 不存在 / 通道不存在 / 跨 run ----
    {
        Fixture f;
        AnalysisRequest req = f.request(0, 100);
        req.inputs[0].run = 9999;
        const SubmitOutcome a = f.svc.submit(req, TaskClass::kInteractive);
        check(!a.ok && a.error.code == submit_code::kNotFound, "run 不存在 → not_found");

        AnalysisRequest req2 = f.request(0, 100);
        req2.inputs[0].channel = 7;
        const SubmitOutcome b = f.svc.submit(req2, TaskClass::kInteractive);
        check(!b.ok && b.error.code == submit_code::kNotFound, "通道不存在 → not_found");

        // 第二个 run + 跨 run 引用 → invalid_request（P4 I-1）
        const TestRunId other = f.repo.add(make_run(1000, 25600.0));
        AnalysisRequest req3 = f.request(0, 100);
        InputRef second;
        second.run = other;
        second.channel = 0;
        second.count = 10;
        req3.inputs.push_back(second);
        const SubmitOutcome c = f.svc.submit(req3, TaskClass::kInteractive);
        check(!c.ok && c.error.code == submit_code::kInvalidRequest,
              "跨 run 的输入 → invalid_request（P4 I-1）");
    }

    // ---- 结构：空输入 / 缺算子 / 路数超限 ----
    {
        Fixture f;
        AnalysisRequest empty;
        empty.operator_id = "fft.spectrum";
        const SubmitOutcome a = f.svc.submit(empty, TaskClass::kInteractive);
        check(!a.ok && a.error.code == submit_code::kInvalidRequest, "空输入 → invalid_request");

        AnalysisRequest no_op = f.request(0, 100);
        no_op.operator_id.clear();
        const SubmitOutcome b = f.svc.submit(no_op, TaskClass::kInteractive);
        check(!b.ok && b.error.code == submit_code::kInvalidRequest, "缺算子 → invalid_request");

        AnalysisRequest many = f.request(0, 100);
        for (int i = 0; i < 5; ++i) {
            many.inputs.push_back(many.inputs[0]);
        }
        const SubmitOutcome c = f.svc.submit(many, TaskClass::kInteractive);
        check(!c.ok && c.error.code == submit_code::kInvalidRequest, "6 路输入 → invalid_request");
    }

    // ---- 资源：预算不足 → resource_exhausted，且无副作用 ----
    {
        Fixture f(/*budget=*/1024);
        f.svc.set_plan_peak([](const domain::OpSpecView &, const AnalysisRequest &) {
            return std::uint64_t{ 1 } << 20; // 需要 1 MiB，预算只有 1 KiB
        });
        const SubmitOutcome out = f.svc.submit(f.request(0, 100), TaskClass::kInteractive);
        check(!out.ok, "预算不足 → 被拒");
        check(out.error.code == submit_code::kResourceExhausted,
              "错误码 resource_exhausted（不是 queue_full）");
        check(f.tasks.size() == 0, "预算不足 → **没有**留下任务记录");
        check(f.ledger.snapshot().used_total == 0, "预算不足 → 账本归零");
    }

    // ---- 队列满 → queue_full，且回滚任务记录 ----
    {
        // **不启动调度器**：队列要满，就必须没人取（理由见 Fixture 的注释）。
        // 后台队列容量默认 64，所以第 65 次提交必然拿到 `queue_full`——
        // 这是确定性的，不靠"多试几次碰运气"。
        Fixture f(/*budget=*/1ULL << 30, /*len=*/10000, /*start_scheduler=*/false);

        const Scheduler::Config cfg;
        const std::size_t cap = cfg.capacity[2]; // 后台队列容量
        std::size_t submitted = 0;
        std::uint64_t used_before_reject = 0;
        SubmitOutcome last;
        for (std::size_t i = 0; i < cap + 5; ++i) {
            used_before_reject = f.ledger.snapshot().used_total;
            last = f.svc.submit(f.request(0, 100), TaskClass::kBackground);
            if (last.ok) {
                ++submitted;
            } else {
                break;
            }
        }
        check(submitted == cap, "队列满：容量内的提交全部成功（水位真的涨到容量）");
        check(!last.ok, "队列满 → 被拒");
        check(last.error.code == submit_code::kQueueFull,
              "队列满 → queue_full（不是 resource_exhausted）");
        check(last.error.detail == std::string("queue_full"), "队列满 → 明细带队列侧原因");
        // 回滚：被拒的那一次**不得**留下任务记录（§10.5 后置条件"失败时没有任何
        // 任务记录，不允许半个任务"）。`erase` 析构 TaskRecord → 票自动归还。
        check(f.tasks.size() == cap, "队列满回滚：任务数 == 已成功入队的数量");
        check(f.ledger.snapshot().used_total == used_before_reject,
              "队列满回滚：被拒那次没有留下已用额度");
        check(f.ledger.invariant_holds(), "队列满回滚：账本不变式成立");
    }

    // ---- SC-09：1000 次无效请求无副作用 ----
    {
        Fixture f;
        const std::size_t tasks0 = f.tasks.size();
        const std::uint64_t used0 = f.ledger.snapshot().used_total;
        const std::uint64_t reserved0 = f.ledger.snapshot().reserved_total;
        const std::size_t depth0 = f.scheduler.depth(TaskClass::kInteractive);

        for (int i = 0; i < 1000; ++i) {
            // 交替四种无效请求
            AnalysisRequest req = f.request(0, 100);
            switch (i % 4) {
            case 0:
                req.operator_id.clear();
                break;
            case 1:
                req.inputs[0].channel = 9;
                break;
            case 2:
                req.inputs[0].start = ~std::uint64_t{ 0 };
                req.inputs[0].count = 2;
                break;
            default:
                req.inputs[0].run = 12345;
                break;
            }
            const SubmitOutcome o = f.svc.submit(req, TaskClass::kInteractive);
            if (o.ok) {
                std::printf("[FAIL] SC-09：第 %d 次无效请求竟然成功了\n", i);
                ++failures;
                break;
            }
        }
        check(f.tasks.size() == tasks0, "SC-09：1000 次拒绝后任务数不变");
        check(f.ledger.snapshot().used_total == used0, "SC-09：1000 次拒绝后已用额度不变");
        check(f.ledger.snapshot().reserved_total == reserved0, "SC-09：1000 次拒绝后预留不变");
        check(f.scheduler.depth(TaskClass::kInteractive) == depth0,
              "SC-09：1000 次拒绝后队列深度不变");
        check(f.ledger.invariant_holds(), "SC-09：账本不变式成立");
    }

    // ---- SC-09 ④⑤：拒绝之间穿插 1 个合法请求 + RSS 不增长 ----
    //
    // 上面那一段证明的是"拒绝不留痕"；这一段证明的是"拒绝**不堵路**"。
    // 两者不是同一件事：`DataAnalyseFlag` 永久死锁的形态是——计数全都对得上，
    // 但后面所有请求都进不去。只判前者的话，那把锁永远不会被发现。
    //
    // 分成"400 次拒绝 → 1 次合法 → 400 次拒绝"而不是把合法请求插在 1000 次中间，
    // 是因为要判"合法请求之后一切照旧"，就必须有一个**合法请求之后**的基线；
    // 混在中间的话，前后两段共享同一个基线，"之后有没有变"就说不清了。
    {
        Fixture f;
        const std::uint64_t rss0 = dva::test::current_rss_bytes();
        const std::size_t tasks0 = f.tasks.size();
        const std::uint64_t used0 = f.ledger.snapshot().used_total;
        const int calls0 = f.runner.calls.load();

        auto reject_round = [&f](int n) {
            int rejected = 0;
            for (int i = 0; i < n; ++i) {
                AnalysisRequest req = f.request(0, 100);
                switch (i % 4) {
                case 0:
                    req.operator_id.clear();
                    break;
                case 1:
                    req.inputs[0].channel = 9;
                    break;
                case 2:
                    req.inputs[0].start = ~std::uint64_t{ 0 };
                    req.inputs[0].count = 2;
                    break;
                default:
                    req.inputs[0].run = 12345;
                    break;
                }
                if (!f.svc.submit(req, TaskClass::kInteractive).ok)
                    ++rejected;
            }
            return rejected;
        };

        check(reject_round(400) == 400, "SC-09 ④ 前 400 次非法请求全部被拒");

        const SubmitOutcome legal = f.svc.submit(f.request(0, 100), TaskClass::kInteractive);
        check(legal.ok, "SC-09 ④ 夹在中间的合法请求被接受（拒绝没有把门关死）");

        // 等它到终态。**不 sleep 死等**：给 3 s 上限，超时就是"堵住了"。
        bool terminal = false;
        for (int i = 0; i < 3000 && !terminal; ++i) {
            terminal = f.tasks.is_terminal(legal.task.tid);
            if (!terminal) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        check(terminal, "SC-09 ④ 合法请求到达终态（没有被拒绝请求拖住）");
        check(f.runner.calls.load() == calls0 + 1,
              "SC-09 ④ 合法请求**真的被执行了**（runner 计数 +1）");
        const auto legal_view = f.tasks.view(legal.task.tid);
        check(legal_view.has_value() && legal_view->state != TaskState::kCancelled,
              "SC-09 ④ 合法请求不是被取消掉的（终态不是 Cancelled）");

        check(reject_round(400) == 400, "SC-09 ④ 后 400 次非法请求仍全部被拒");
        check(f.tasks.size() == tasks0 + 1, "SC-09 ④ 任务数 == 基线 + 1（只有合法那次建了任务）");
        check(f.ledger.snapshot().reserved_total == 0,
              "SC-09 ④ 全部结束后没有残留预留（异常路径不漏额度）");
        check(f.scheduler.depth(TaskClass::kInteractive) == 0,
              "SC-09 ④ 队列水位回到基线（不因拒绝而增长）");
        check(f.ledger.snapshot().used_total >= used0, "SC-09 ④ 已用额度只增不减（单调）");
        check(f.ledger.invariant_holds(), "SC-09 ④ 账本不变式成立");

        // ⑤ RSS：801 次拒绝不得让驻留集持续增长。
        // 取不到（返回 0）时**不能**当通过——那会把"没测到"读成"没泄漏"。
        const std::uint64_t rss1 = dva::test::current_rss_bytes();
        check(rss0 > 0 && rss1 > 0, "SC-09 ⑤ RSS 可测（两个平台都能读到）");
        if (rss0 > 0 && rss1 > 0) {
            const std::uint64_t grew = rss1 > rss0 ? rss1 - rss0 : 0;
            check(grew < 64ull * 1024 * 1024, "SC-09 ⑤ 801 次拒绝后 RSS 增长 < 64 MiB（无泄漏）");
        }

        // **探针自检**：不证明"探针看得到内存变化"的话，上面那条对
        // "永远返回同一个常量"的实现也成立——那就是装饰品，不是判据。
        // 真的写一遍这 64 MiB：只分配不写，页还是保留态，RSS 不会涨。
        {
            const std::uint64_t before = dva::test::current_rss_bytes();
            const std::size_t n = 64ull * 1024 * 1024;
            std::vector<unsigned char> ballast(n, 1);
            volatile unsigned char sink = ballast[n / 2];
            (void)sink;
            const std::uint64_t during = dva::test::current_rss_bytes();
            check(before > 0 && during > before && during - before >= 32ull * 1024 * 1024,
                  "SC-09 ⑤ 探针自检：分配并写入 64 MiB 后 RSS 至少涨 32 MiB");
        }
    }

    // ---- 成功提交后任务真的在排队（§10.5 后置条件） ----
    //
    // **不启动调度器**：后置条件说的是"成功时任务处于 `Queued`"。起了调度器，
    // 任务会在断言之前被派发甚至跑完，`Queued` 这个状态就永远抓不到，
    // 只能放宽成"Queued / Running / Succeeded / Failed 之一"——而 `Failed`
    // 一放进去，`Created` 也照样通过（`Created` 不是终态但也不是这四种），
    // 更糟的是"从未真正入队"的任务最终也是 `Failed`，断言就失去了判别力。
    // 停掉调度器，状态就停在被断言的那一刻。
    {
        Fixture f(/*budget=*/1ULL << 30, /*len=*/10000, /*start_scheduler=*/false);
        const SubmitOutcome out = f.svc.submit(f.request(0, 100), TaskClass::kInteractive);
        check(out.ok, "成功提交");
        check(out.task.tid != 0, "成功提交 → 有 TaskId");
        check(f.tasks.size() == 1, "成功提交 → 一条任务记录");
        const auto view = f.tasks.view(out.task.tid);
        check(view.has_value(), "成功提交 → 记录可查");
        if (view.has_value()) {
            check(view->state == TaskState::kQueued, "成功提交 → 状态是 Queued（不是 Created）");
        }
        check(f.scheduler.depth(TaskClass::kInteractive) == 1,
              "成功提交 → 真的进了调度队列（深度 1）");
        check(out.task.plan_peak_bytes > 0, "成功提交 → 预留字节数非 0");
    }

    // ---- 起调度器后，任务必须真的被派发并执行（否则上面那条 Queued 毫无意义） ----
    //
    // 这一条是给"`Created --kEnqueue--> Queued` 没做"这个缺陷准备的反向探针：
    // 少了那次转移，`Scheduler::execute` 的 `tasks_.start(tid)` 会失败，任务被记成
    // `Failed / not_started`，而 **runner 一次都不会被调用**。所以断言 runner 被调过。
    //
    // 为什么不用 `scheduler.dispatched()`：它在"交接给工作线程"那一刻就 ++，
    // 早于 `start()`，`start()` 失败也照样涨。第一版就是这么写的，变异测试
    // （把 `tasks_.enqueue` 短路掉）显示它**仍然是绿的**——那条断言是摆设。
    {
        Fixture f; // 起调度器
        const SubmitOutcome out = f.svc.submit(f.request(0, 100), TaskClass::kInteractive);
        check(out.ok, "派发前置：提交成功");
        bool ran = false;
        for (int i = 0; i < 3000 && !ran; ++i) {
            ran = f.runner.calls.load() > 0;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        check(ran, "入队后的任务真的被执行（start() 成功过，runner 被调用）");
        check(f.tasks.state_of(out.task.tid) != TaskState::kCreated,
              "入队后的任务不再停在 Created");
    }

    evidence.set_failures(failures);
    if (failures != 0) {
        std::printf("\n%d 条断言失败\n", failures);
        return 1;
    }
    std::printf("\n全部通过\n");
    return 0;
}
