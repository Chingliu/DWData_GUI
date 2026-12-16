// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 文件准入（P5-S2-02，对应 §10.2 / §10.1.1 / F-02 / F-51 / F-47）
//
// ## F-02 到底在断言什么
//
// 不是"小文件被拒"——那个谁都会写。是"**排序后最后一个**小文件也被拒"。
// 旧系统 `DataAnalyse.cs:118` 的 `|| (i == sortedFiles.Length - 1)` 让末位
// 豁免大小检查，而末位恰好是**最新写入**的那个，也就是最可能没写完的那个。
// 所以 F-02 的用例必须构造一个"列表末位、比阈值小 1 字节"的文件，
// 并断言它被拒。把这条断言删掉，任何"末位放行"的实现都能全绿。
//
// ## 七态之和 == 枚举数
//
// I-12 的机器判据。它同时抓两类错误：
//   * 判决之后忘了回写（AUDIT-B1）→ 某个键根本不在 `seen` 里 → 和小于枚举数；
//   * 一个键被写成两个状态（表里两条）→ 和大于枚举数。
//
// ## 这里用假时钟，不用真实时间
//
// `quiet_ms` 是秒级的，真实时间会让每个用例都等 2 秒。用 `ManualClock` 推进
// 虚拟时间，判定逻辑一点没变——`decide()` 只问 `clock_.monotonic_ms()`。
//
// DVA_MUTATION：
//   * 把 `decide()` 里"首次观察到"那条 `return` 删掉 → F-51（首次必拒）变红；
//   * 把 `now - since < quiet_ms` 的 `<` 改成 `<=` → "恰好等于阈值即通过"变红；
//   * 把 `finish()` 里的 `on_admission_decision` 删掉 → 七态之和不等于枚举数；
//   * 把空文件检查挪回稳定性门**之前** → "拷贝中的 0 字节文件不得被永久放弃"变红；
//   * 把 `is_permanent` 里 `kUnstable` 改成 true → "暂时性拒绝必须可重试"变红。

#include "dva/application/FileAdmission.h"
#include "dva/application/Identity.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DirectoryProbe.h"
#include "dva/application/ports/LedgerSink.h"

#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "evidence.h"

namespace {

using namespace dva::application;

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

/// 可控的文件系统：按路径给出 size/mtime，并按需让"试开"失败。
class FakeProbe final : public IDirectoryProbe
{
public:
    struct Entry
    {
        std::uint64_t size = 0;
        std::int64_t mtime_unix_ns = 0;
        bool readable = true;
        bool exists = true;
    };
    std::map<std::string, Entry> files;

    bool exists(const std::string &dir, std::string *err) override
    {
        (void)dir;
        (void)err;
        return true;
    }
    std::vector<std::string> list(const std::string &dir, std::string *err) override
    {
        (void)dir;
        (void)err;
        std::vector<std::string> out;
        for (const auto &kv : files) {
            out.push_back(kv.first);
        }
        return out;
    }
    bool stat_file(const std::string &path, FileStat *out, std::string *err) override
    {
        (void)err;
        const auto it = files.find(path);
        if (it == files.end() || !it->second.exists) {
            out->exists = false;
            return true;
        }
        out->exists = true;
        out->size = it->second.size;
        out->mtime_unix_ns = it->second.mtime_unix_ns;
        return true;
    }
    bool try_open_read(const std::string &path, std::string *err) override
    {
        const auto it = files.find(path);
        if (it == files.end() || !it->second.readable) {
            if (err != nullptr) {
                *err = "模拟：文件被独占";
            }
            return false;
        }
        return true;
    }
};

FileCandidate make_candidate(const FakeProbe &probe, const std::string &path)
{
    FileCandidate cand;
    cand.path = path;
    const auto it = probe.files.find(path);
    if (it != probe.files.end()) {
        cand.size = it->second.size;
        cand.mtime_unix_ns = it->second.mtime_unix_ns;
    }
    cand.key = make_discovery_key("vol", canonicalize_path(path), cand.size, cand.mtime_unix_ns);
    return cand;
}

/// 七态之和（I-12 的求和式）。
std::uint64_t sum_stages(const std::map<AdmissionStage, std::uint64_t> &counts)
{
    std::uint64_t n = 0;
    for (const auto &kv : counts) {
        n += kv.second;
    }
    return n;
}

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    // ---- F-02：末位豁免必须不存在 ----
    //
    // 构造一个"排序后最后一个是 size = min_bytes - 1"的列表。旧实现会放行它。
    {
        ManualClock clock;
        FakeProbe probe;
        InMemoryLedgerSink ledger;
        SeenSet seen;

        StabilityPolicy policy;
        policy.min_bytes = std::uint64_t{ 1024 } * 1024; // 1 MiB，旧系统的阈值
        policy.quiet_ms = 100;
        FileAdmission admission(clock, probe, &ledger, &seen, policy);

        // 三个文件：两个达标、最后一个差 1 字节。路径排序后 "c" 在末位。
        probe.files["/d/a.dxd"] = { std::uint64_t{ 2 } * 1024 * 1024, 1000, true, true };
        probe.files["/d/b.dxd"] = { std::uint64_t{ 3 } * 1024 * 1024, 2000, true, true };
        probe.files["/d/c.dxd"] = { policy.min_bytes - 1, 3000, true, true };

        const std::vector<std::string> paths = { "/d/a.dxd", "/d/b.dxd", "/d/c.dxd" };
        InFlightSet inflight;

        // 第一轮：全部"首次观察"→ 全被拒（unstable）。这是设计要求的必然结果。
        for (const auto &p : paths) {
            const AdmissionDecision d = admission.decide(make_candidate(probe, p), inflight);
            check(!d.accepted, "第一轮：首次观察必须被拒（F-51 的前提）");
        }

        // 推进时间越过 quiet_ms，第二轮：稳定性满足，开始按大小判定。
        clock.advance(1000);
        std::map<std::string, AdmissionDecision> second;
        for (const auto &p : paths) {
            second[p] = admission.decide(make_candidate(probe, p), inflight);
        }
        check(second["/d/a.dxd"].accepted, "第二轮：达标文件 a 被接受");
        check(second["/d/b.dxd"].accepted, "第二轮：达标文件 b 被接受");
        check(!second["/d/c.dxd"].accepted, "F-02：末位 size-1 文件**被拒**（位置不构成豁免）");
        check(second["/d/c.dxd"].reason.has_value()
                      && *second["/d/c.dxd"].reason == AdmissionRejectReason::kBelowMinBytes,
              "F-02：拒绝原因是 below_min_bytes（不是被静默跳过）");
        check(is_permanent(AdmissionRejectReason::kBelowMinBytes),
              "F-02：below_min_bytes 是永久拒绝（重试一万次也不会变大）");

        // ---- 七态之和 == 枚举数 ----
        const auto counts = seen.stage_counts();
        check(sum_stages(counts) == paths.size(), "I-12：七态计数之和 == 枚举到的文件数（3）");
        check(counts.at(AdmissionStage::kEnqueued) == 2, "I-12：两个达标文件处于 kEnqueued");
        check(counts.at(AdmissionStage::kAbandoned) == 1,
              "I-12：被永久拒绝的文件处于 kAbandoned（可见的放弃）");
        check(counts.at(AdmissionStage::kRejected) == 0,
              "I-12：暂时性拒绝一个都不剩（都已转成 enqueued/abandoned）");
    }

    // ---- F-51：暂时性拒绝必须可重试，不得永久钉死 ----
    //
    // AUDIT-B1 的原症状：第一次观察必然被拒，而没有任何代码把它改回来。
    {
        ManualClock clock;
        FakeProbe probe;
        InMemoryLedgerSink ledger;
        SeenSet seen;

        StabilityPolicy policy;
        policy.quiet_ms = 100;
        FileAdmission admission(clock, probe, &ledger, &seen, policy);

        probe.files["/d/x.dxd"] = { 4096, 5000, true, true };
        InFlightSet inflight;
        const FileCandidate cand = make_candidate(probe, "/d/x.dxd");

        const AdmissionDecision d1 = admission.decide(cand, inflight);
        check(!d1.accepted, "F-51：首次观察被拒");
        check(seen.stage_of(cand.key) == AdmissionStage::kRejected,
              "F-51：回写为 kRejected（**不是** kEnqueued 就了事）");
        check(!is_permanent(*d1.reason), "F-51：unstable 是暂时性拒绝");
        check(seen.admission_attempts(cand.key) == 1, "F-51：拒绝次数记在 seen 里（=1）");

        clock.advance(50);
        const AdmissionDecision d2 = admission.decide(cand, inflight);
        check(!d2.accepted, "F-51：稳定窗口未满仍被拒");
        check(seen.admission_attempts(cand.key) == 2, "F-51：次数累计（=2）");

        clock.advance(100);
        const AdmissionDecision d3 = admission.decide(cand, inflight);
        check(d3.accepted, "F-51：窗口满足后**同一文件**被接受（重准入路径存在）");
        check(seen.stage_of(cand.key) == AdmissionStage::kEnqueued, "F-51：回写为 kEnqueued");
        check(d3.identity.key.str() == cand.key.str(), "F-47：冻结身份的 L1 键与候选一致");
        check(d3.identity.frozen_at_unix_ns != 0, "F-47：身份已冻结（有时间戳）");
        check(!d3.identity.has_content_hash(), "F-47：准入阶段允许不算内容哈希");
    }

    // ---- 稳定窗口边界：恰好等于 quiet_ms 必须通过 ----
    //
    // 少这一格，"100 ms" 实际生效的会是 99 ms，而文档与实现从此差 1 ms。
    {
        ManualClock clock;
        FakeProbe probe;
        InMemoryLedgerSink ledger;
        SeenSet seen;
        StabilityPolicy policy;
        policy.quiet_ms = 100;
        FileAdmission admission(clock, probe, &ledger, &seen, policy);

        probe.files["/d/e.dxd"] = { 4096, 7000, true, true };
        InFlightSet inflight;
        const FileCandidate cand = make_candidate(probe, "/d/e.dxd");
        admission.decide(cand, inflight);
        clock.advance(99);
        check(!admission.decide(cand, inflight).accepted, "稳定窗口 99/100 ms：仍被拒");
        clock.advance(1);
        check(admission.decide(cand, inflight).accepted, "稳定窗口 100/100 ms：恰好通过");
    }

    // ---- 文件在观察期内变化 → 重新计时（不是"累计等了足够久就放行"）----
    {
        ManualClock clock;
        FakeProbe probe;
        InMemoryLedgerSink ledger;
        SeenSet seen;
        StabilityPolicy policy;
        policy.quiet_ms = 100;
        FileAdmission admission(clock, probe, &ledger, &seen, policy);

        probe.files["/d/g.dxd"] = { 4096, 8000, true, true };
        InFlightSet inflight;
        admission.decide(make_candidate(probe, "/d/g.dxd"), inflight);
        clock.advance(80);

        // 文件长了 1 字节（还在写）→ 观察起点必须重置
        probe.files["/d/g.dxd"].size = 4097;
        check(!admission.decide(make_candidate(probe, "/d/g.dxd"), inflight).accepted,
              "文件变大：被拒");
        clock.advance(80); // 距重置只有 80 ms
        check(!admission.decide(make_candidate(probe, "/d/g.dxd"), inflight).accepted,
              "文件变大后累计 160 ms 但连续不变只有 80 ms：仍被拒（计时已重置）");
        clock.advance(30);
        check(admission.decide(make_candidate(probe, "/d/g.dxd"), inflight).accepted,
              "重置后满 100 ms：通过");
    }

    // ---- 空文件：0 字节必须等到稳定窗口之后才判永久拒绝 ----
    //
    // 这是对 §10.2 判定顺序的一处**刻意重排**：拷贝中的文件一开始就是 0 字节，
    // 若按原文"先判空再判稳定"，它首次扫描就被永久放弃，永远不会再被处理。
    {
        ManualClock clock;
        FakeProbe probe;
        InMemoryLedgerSink ledger;
        SeenSet seen;
        StabilityPolicy policy;
        policy.quiet_ms = 100;
        FileAdmission admission(clock, probe, &ledger, &seen, policy);

        probe.files["/d/z.dxd"] = { 0, 9000, true, true };
        InFlightSet inflight;
        const FileCandidate cand = make_candidate(probe, "/d/z.dxd");

        const AdmissionDecision d1 = admission.decide(cand, inflight);
        check(!d1.accepted, "空文件：首次观察被拒");
        check(d1.reason.has_value() && *d1.reason == AdmissionRejectReason::kUnstable,
              "空文件：首次被判 **unstable**（可重试），不是 incomplete（永久）");
        check(seen.stage_of(cand.key) == AdmissionStage::kRejected, "空文件：暂时性拒绝，仍可重试");

        clock.advance(100);
        const AdmissionDecision d2 = admission.decide(cand, inflight);
        check(!d2.accepted, "空文件：窗口满了仍被拒");
        check(d2.reason.has_value() && *d2.reason == AdmissionRejectReason::kIncomplete,
              "空文件：持续 0 字节满窗口 → incomplete");
        check(seen.stage_of(cand.key) == AdmissionStage::kAbandoned,
              "空文件：此时才转 kAbandoned（可见的放弃）");
    }

    // ---- 可读性、在途、台账幂等 ----
    {
        ManualClock clock;
        FakeProbe probe;
        InMemoryLedgerSink ledger;
        SeenSet seen;
        StabilityPolicy policy;
        policy.quiet_ms = 10;
        FileAdmission admission(clock, probe, &ledger, &seen, policy);

        // 字段顺序是 {size, mtime_unix_ns, readable, exists}——这里要的是
        // "存在但打不开"，所以 readable=false、exists=true。
        probe.files["/d/r.dxd"] = { 4096, 10000, false, true };
        InFlightSet inflight;
        const FileCandidate cand = make_candidate(probe, "/d/r.dxd");
        admission.decide(cand, inflight);
        clock.advance(50);
        const AdmissionDecision d = admission.decide(cand, inflight);
        check(!d.accepted, "不可读：被拒");
        check(d.reason.has_value() && *d.reason == AdmissionRejectReason::kUnreadable,
              "不可读：原因是 unreadable");
        check(!is_permanent(AdmissionRejectReason::kUnreadable),
              "不可读：暂时性（权限可能稍后放开）");
        check(admission.observing() == 1, "不可读：**不删**观察记录（下一轮不必重新等窗口）");
    }

    {
        ManualClock clock;
        FakeProbe probe;
        InMemoryLedgerSink ledger;
        SeenSet seen;
        StabilityPolicy policy;
        policy.quiet_ms = 10;
        FileAdmission admission(clock, probe, &ledger, &seen, policy);

        probe.files["/d/i.dxd"] = { 4096, 11000, true, true };
        InFlightSet inflight;
        const FileCandidate cand = make_candidate(probe, "/d/i.dxd");
        inflight.insert(cand.key); // 模拟"已有一个任务在跑"
        admission.decide(cand, inflight);
        clock.advance(50);
        const AdmissionDecision d = admission.decide(cand, inflight);
        check(!d.accepted, "在途：被拒");
        check(d.reason.has_value() && *d.reason == AdmissionRejectReason::kInFlight,
              "在途：原因是 in_flight（**不是** policy_blocked——后者会被永久放弃）");
        check(!is_permanent(AdmissionRejectReason::kInFlight), "在途：暂时性");
        check(seen.stage_of(cand.key) == AdmissionStage::kRejected,
              "在途：回写 kRejected 而非 kAbandoned");

        admission.release_in_flight(inflight, cand.key);
        const AdmissionDecision d2 = admission.decide(cand, inflight);
        check(d2.accepted, "在途：释放后同一轮即可接受");
    }

    {
        ManualClock clock;
        FakeProbe probe;
        InMemoryLedgerSink ledger;
        SeenSet seen;
        StabilityPolicy policy;
        policy.quiet_ms = 10;
        FileAdmission admission(clock, probe, &ledger, &seen, policy);

        probe.files["/d/p.dxd"] = { 4096, 12000, true, true };
        InFlightSet inflight;
        const FileCandidate cand = make_candidate(probe, "/d/p.dxd");

        ArchiveRecord rec;
        rec.identity.key = cand.key;
        rec.ledger_state = LedgerState::kCommitted;
        std::string err;
        check(ledger.record(rec, &err), "台账：写入一条 kCommitted 记录");

        admission.decide(cand, inflight);
        clock.advance(50);
        const AdmissionDecision d = admission.decide(cand, inflight);
        check(!d.accepted, "台账命中：被拒");
        check(d.reason.has_value() && *d.reason == AdmissionRejectReason::kAlreadyProcessed,
              "台账命中：already_processed（幂等命中不是错误）");
        check(seen.stage_of(cand.key) == AdmissionStage::kProcessed,
              "台账命中：回写 kProcessed（**不是** kRejected，否则会无限重试）");
        check(admission.observing() == 0, "台账命中：观察记录被清除");

        // 幂等：重复 record 不产生第二条
        check(ledger.record(rec, &err), "台账：重复 record 返回成功");
        check(ledger.size() == 1, "台账：重复 record 不产生第二条");
    }

    // ---- 七态分类闭合：每一个拒绝原因都必须在分类表里有确定归属 ----
    {
        const AdmissionRejectReason all[] = {
            AdmissionRejectReason::kUnstable,         AdmissionRejectReason::kIncomplete,
            AdmissionRejectReason::kBelowMinBytes,    AdmissionRejectReason::kFormatUnsupported,
            AdmissionRejectReason::kAlreadyProcessed, AdmissionRejectReason::kQuotaExceeded,
            AdmissionRejectReason::kPolicyBlocked,    AdmissionRejectReason::kUnreadable,
            AdmissionRejectReason::kInFlight,
        };
        bool names_ok = true;
        for (const AdmissionRejectReason r : all) {
            if (std::string(to_string(r)) == "unknown") {
                names_ok = false;
            }
        }
        check(names_ok, "九个拒绝原因都有稳定字符串（无 unknown）");
        // 暂时性三条必须**恰好**是这三条：多一条会让永久拒绝被无限重试，
        // 少一条会让可重试文件被永久钉死（AUDIT-B1）。
        std::set<std::string> temporary;
        for (const AdmissionRejectReason r : all) {
            if (!is_permanent(r)) {
                temporary.insert(to_string(r));
            }
        }
        check(temporary.size() == 4, "暂时性拒绝恰好 4 条（unstable/in_flight/unreadable/quota）");
        check(temporary.count("unstable") == 1 && temporary.count("in_flight") == 1
                      && temporary.count("unreadable") == 1
                      && temporary.count("quota_exceeded") == 1,
              "暂时性拒绝的成员正确");
    }

    evidence.set_failures(failures);
    if (failures != 0) {
        std::printf("\n%d 条断言失败\n", failures);
        return 1;
    }
    std::printf("\n全部通过\n");
    return 0;
}
