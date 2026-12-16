// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 归档场景（P5-S3-03 / S3-04，对应 §11.3 SC-03 / SC-10、§8.6、ADR-P5-B / ADR-P5-O）
//
// 两条场景各自要证明的**不是**"归档能成功"，而是失败与重复这两种情形下
// 系统仍然知道自己处在什么状态。
//
// ## SC-10：拷贝失败但分析成功
//
// 旧系统 `FormSourceData.cs:390-428` 在 `Task.Run` 里裸 `File.Copy`，没有 try/catch。
// 磁盘满 → 异常逃出后台任务 → `DataAnalyseFlag` 永远停在 `true` → 解析循环空转。
// 所以 SC-10 的核心断言是 ②"`AnalysisResult` 仍产出"，而它只有在
// "归档路径根本改不到分析结论"时才成立——本文件用**逐字段比对**证明这一点：
// `apply_archive_outcome()` 前后，除了 `archive_state` 之外一个字段都不许变。
//
// ## SC-03：重启不重放
//
// 判定"已处理"走 `ILedgerSink::find(FileIdentity)`，**不走** `ComputationKey`
// （§8.6 末段）。混用会让"重启"变成"重算 90 天"。这里用两次独立的
// `FileAdmission` 实例模拟两次启动：共享台账、各自的 `SeenSet`（进程内状态），
// 第二次必须入队 0 个。显式回补则相反——必须产生**新版本**并带 `recomputed_of`，
// 旧结果仍在可查询集合里（§8.6 版本共存）。
//
// DVA_MUTATION:
//   * 把 `apply_archive_outcome()` 里加一行 `result->terminal_state = kFailed`
//     → "SC-10 ② 归档失败不改变分析终态"变红；
//   * 把 `FileAdmission::decide()` 第 6 步的 `ledger_state == kCommitted` 判据删掉
//     → "SC-03 ① 第二次启动入队 0 个"变红；
//   * 把 `InMemoryLedgerSink::record()` 的幂等键从 `identity.key` 改成自增
//     → "SC-03 ② 每个身份只有 1 条台账"变红。

#include "dva/application/Archive.h"
#include "dva/application/FileAdmission.h"
#include "dva/application/Identity.h"
#include "dva/application/Result.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DirectoryProbe.h"
#include "dva/application/ports/LedgerSink.h"
#include "dva/application/ports/ResultStore.h"

#include <cstdio>
#include <filesystem>
#include <map>
#include <string>
#include <system_error>
#include <vector>

#include "evidence.h"

namespace fs = std::filesystem;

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

/// 可控文件系统：只回答 size/mtime/可读性，不碰真实磁盘。
/// 准入判定与归档是两个不同的关注点，SC-03 只需要前者。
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

/// 造一个"分析成功、已发布、已落盘"的结果。SC-10 要用它当"不能被归档拖累"的靶子。
AnalysisResult make_succeeded_result(ResultId id, const std::string &fingerprint)
{
    AnalysisResult result;
    result.result_id = id;
    result.task_id = 900 + id;
    result.request_id = 700 + id;
    result.test_run_id = 1;
    result.channel_id = 0;
    result.input_source = "vol:/data/a.dxd";
    result.input_fingerprint = fingerprint;
    result.op_id = "feature.analysis";
    result.op_version = "1";
    result.engine_id = "m2c";
    result.engine_version = "1";
    result.app_version = "0.5.0";
    result.platform = "windows";
    result.arch = "x64";
    result.quality = QualityLevel::kExact;
    result.terminal_state = TaskState::kSucceeded;
    result.persistence = PersistenceState::kCommitted;
    result.elapsed_ms = 1234;
    result.started_unix_ms = 1000;
    result.finished_unix_ms = 2234;
    return result;
}

fs::path make_temp_root(const char *tag)
{
    static int counter = 0;
    std::error_code ec;
    const fs::path base = fs::temp_directory_path(ec);
    const fs::path dir = base / (std::string("dva_p5_s3_") + tag + "_" + std::to_string(++counter));
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

void write_file(const fs::path &path, const std::string &content)
{
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::FILE *f = std::fopen(path.string().c_str(), "wb");
    if (f == nullptr) {
        std::printf("[FAIL] 无法创建测试文件 %s\n", path.string().c_str());
        ++failures;
        return;
    }
    std::fwrite(content.data(), 1, content.size(), f);
    std::fclose(f);
}

ParsedRun make_parsed(const fs::path &source, std::int32_t item_index, TestRunId run)
{
    ParsedRun parsed;
    parsed.run_id = run;
    parsed.source_path = source.string();
    // 同 archive_test.cpp：字段与参数都是 std::int32_t，不要多此一举地转换。
    parsed.test_item_index = item_index;
    parsed.identity.key.canonical_path = source.string();
    parsed.identity.key.stable_source_id = source.filename().string();
    std::error_code ec;
    parsed.identity.key.size = fs::file_size(source, ec);
    if (ec) {
        parsed.identity.key.size = 0;
    }
    return parsed;
}

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    // ============================================================== SC-03 重启不重放
    {
        ManualClock clock;
        FakeProbe probe;
        InMemoryLedgerSink ledger;
        InMemoryResultStore store;

        const std::string path = "/d/monitor/a.dxd";
        probe.files[path] = { std::uint64_t{ 4 } * 1024 * 1024, 5000, true, true };

        StabilityPolicy policy;
        policy.min_bytes = 1024;
        policy.quiet_ms = 100;

        // ---- 第一次启动 ----
        SeenSet seen_first;
        FileAdmission first_start(clock, probe, &ledger, &seen_first, policy);
        InFlightSet inflight_first;
        const FileCandidate cand = make_candidate(probe, path);

        AdmissionDecision warmup = first_start.decide(cand, inflight_first);
        check(!warmup.accepted, "SC-03 第一次启动：首次观察被拒（稳定性未满足）");

        clock.advance(1000);
        const AdmissionDecision admitted = first_start.decide(cand, inflight_first);
        check(admitted.accepted, "SC-03 第一次启动：稳定性满足后接受");
        check(!admitted.identity.key.str().empty() && admitted.identity.identity_version == 2,
              "SC-03 第一次启动：冻结了身份（T1，identity_version=2）");

        // 模拟"分析完成 + 归档完成"：写一条 kVerified/kCommitted 的台账。
        ArchiveRecord row;
        row.identity = admitted.identity;
        row.run = 1;
        row.test_item_index = 0;
        row.item_dir = "Item_0";
        row.archive_state = ArchiveState::kVerified;
        row.ledger_state = LedgerState::kCommitted;
        row.bytes_written = std::uint64_t{ 4 } * 1024 * 1024;
        row.verify_level = "weak";
        std::string ledger_err;
        check(ledger.record(row, &ledger_err), "SC-03 第一次启动：台账写入成功");

        const AnalysisResult first_result = make_succeeded_result(100, "blake3-256:aaa");
        std::string store_err;
        check(store.commit(first_result, &store_err), "SC-03 第一次启动：结果已发布");
        const std::size_t results_after_first = store.size();

        first_start.release_in_flight(inflight_first, cand.key);

        // ---- 第二次启动（新进程：SeenSet 是新的，台账是持久的）----
        clock.advance(5000);
        SeenSet seen_second;
        FileAdmission second_start(clock, probe, &ledger, &seen_second, policy);
        InFlightSet inflight_second;

        // 第二次启动的**第一个**扫描周期：`SeenSet` 是进程内状态，重启后为空，
        // 所以先命中稳定性门（"第一次看见"永远先等）。这不是缺陷——§10.2 的
        // 判定顺序就是稳定性先于台账（半成品文件不该被"已处理"结论掩盖）。
        // 这一轮同样是"入队 0 个"，但原因不同，必须分开断言，否则"0 个"会被
        // 稳定性门冒充成幂等命中。
        const AdmissionDecision replay = second_start.decide(cand, inflight_second);
        check(!replay.accepted, "SC-03 ① 第二次启动：第一个扫描周期入队 0 个");
        check(replay.reason.has_value() && *replay.reason == AdmissionRejectReason::kUnstable,
              "SC-03 ① 第二次启动：第一轮被稳定性门拦下（如实标注原因，不冒充幂等命中）");

        // 稳定性满足之后才轮到台账判据——这一步才是 SC-03 真正要证明的。
        clock.advance(5000);
        const AdmissionDecision replay2 = second_start.decide(cand, inflight_second);
        check(!replay2.accepted, "SC-03 ① 稳定性满足后仍然入队 0 个（不重放）");
        check(replay2.reason.has_value()
                      && *replay2.reason == AdmissionRejectReason::kAlreadyProcessed,
              "SC-03 ① 拒绝原因是 already_processed（台账命中，不是被稳定性误拦）");

        check(ledger.size() == 1, "SC-03 ② 台账中每个 FileIdentity 只有 1 条 ArchiveRecord");
        check(store.size() == results_after_first, "SC-03 ③ 结果存储中 TestRun/结果总数不增加");
        check(second_start.observing() == 0, "SC-03 幂等命中不留下观察记录（观察表不随重启增长）");

        // ---- ④ 显式回补：产生新版本，不覆盖旧记录 ----
        const AnalysisResult backfilled = [&]() {
            AnalysisResult r = make_succeeded_result(101, first_result.input_fingerprint);
            r.recomputed_of = first_result.result_id;
            return r;
        }();
        check(store.commit(backfilled, &store_err), "SC-03 ④ 回补结果发布成功");
        check(store.size() == results_after_first + 1,
              "SC-03 ④ 回补后结果数 +1（新版本并存，不是覆盖）");

        AnalysisResult old_copy;
        check(store.query(first_result.result_id, &old_copy), "SC-03 ④ 旧结果仍可查询");
        check(!old_copy.recomputed_of.has_value(), "SC-03 ④ 旧结果没有被追改 recomputed_of");

        AnalysisResult new_copy;
        check(store.query(backfilled.result_id, &new_copy), "SC-03 ④ 新结果可查询");
        check(new_copy.recomputed_of.has_value()
                      && *new_copy.recomputed_of == first_result.result_id,
              "SC-03 ④ 新结果带 recomputed_of 指向旧版本");

        // ---- ⑤ 指纹相同、身份不同：可追溯但不混淆 ----
        check(new_copy.input_fingerprint == old_copy.input_fingerprint,
              "SC-03 ⑤ 两次运行的 input_fingerprint 相同（同一份输入）");
        check(new_copy.result_id != old_copy.result_id,
              "SC-03 ⑤ 两次运行的 result_id 不同（可追溯性）");
        check(new_copy.terminal_state == TaskState::kSucceeded
                      && old_copy.terminal_state == TaskState::kSucceeded,
              "SC-03 ⑤ 新旧两个版本都保持成功终态");
    }

    // ============================================ SC-10 拷贝失败但分析成功
    {
        const fs::path root = make_temp_root("sc10");
        const fs::path archive_root = root / "archive";
        const fs::path source = root / "src" / "a.dxd";
        write_file(source, std::string(2048, 'm'));

        InMemoryResultStore store;
        AnalysisResult published = make_succeeded_result(200, "blake3-256:bbb");
        std::string store_err;
        check(store.commit(published, &store_err), "SC-10 分析结果先发布（归档之前）");

        InMemoryLedgerSink ledger;
        ArchiveConfig cfg;
        cfg.root = archive_root.string();
        cfg.max_attempts = 3;
        cfg.backoff_ms = { 0, 0, 0 };
        ArchiveService service(cfg, ledger);
        service.set_copy_fault_injector([](std::uint32_t, std::string *err) {
            *err = "no_space_left";
            return true;
        });

        ParsedRun parsed = make_parsed(source, 0, 1);
        const ArchiveOutcome outcome = service.archive(parsed);

        // ① 归档状态带原因
        check(outcome.archive_state == ArchiveState::kFailed, "SC-10 ① ArchiveState == kFailed");
        check(!outcome.error_code.empty() && !outcome.error_message.empty(),
              "SC-10 ① 失败带稳定码与中文原因（不是一句「失败」）");

        // ② 分析结果不受影响：先看存储里的那一份
        AnalysisResult stored;
        check(store.query(published.result_id, &stored), "SC-10 ② 归档失败后结果仍可查询");
        check(stored.terminal_state == TaskState::kSucceeded, "SC-10 ② 分析终态仍是 Succeeded");
        check(stored.quality == QualityLevel::kExact, "SC-10 ② 质量等级未被归档失败拖低");
        check(stored.persistence == PersistenceState::kCommitted, "SC-10 ② 落盘状态未被改写");
        check(stored.archive_state == ArchiveState::kNotRequired,
              "SC-10 ② 存储里的结果没被归档路径偷偷改过（归档注释发生在读出来之后）");

        // ③ 归档状态可见：只写 archive_state，别的字段一个都不动
        AnalysisResult annotated = stored;
        apply_archive_outcome(&annotated, outcome);
        check(annotated.archive_state == ArchiveState::kFailed,
              "SC-10 ③ 结果里 archive_state 可见（=kFailed）");
        check(annotated.terminal_state == stored.terminal_state,
              "SC-10 ② apply_archive_outcome 不改 terminal_state");
        check(annotated.quality == stored.quality, "SC-10 ② apply_archive_outcome 不改 quality");
        check(annotated.persistence == stored.persistence,
              "SC-10 ② apply_archive_outcome 不改 persistence");
        check(annotated.result_id == stored.result_id
                      && annotated.input_fingerprint == stored.input_fingerprint,
              "SC-10 ② apply_archive_outcome 不改身份与输入指纹");
        check(annotated.elapsed_ms == stored.elapsed_ms
                      && annotated.outputs.size() == stored.outputs.size(),
              "SC-10 ② apply_archive_outcome 不改耗时与输出");

        // ④ 台账与归档状态分离
        ArchiveRecord row;
        const bool found = ledger.find(parsed.identity.key, &row);
        check(found, "SC-10 ④ 归档失败时台账仍然有一条记录");
        check(row.archive_state == ArchiveState::kFailed
                      && row.ledger_state == LedgerState::kCommitted,
              "SC-10 ④ ArchiveState 与 LedgerState 分离可查（kFailed / kCommitted）");
        check(std::string(to_string(row.archive_state)) == "failed"
                      && std::string(to_string(row.ledger_state)) == "committed",
              "SC-10 ④ 两个状态的字符串表示不同（不是同一个字段的两种叫法）");

        // ⑤ 重试幂等：不产生第二份副本
        service.set_copy_fault_injector(ArchiveService::CopyFaultInjector{});
        const ArchiveOutcome retried = service.archive(parsed);
        check(retried.verified(), "SC-10 ⑤ 故障排除后重试成功");
        std::error_code ec;
        std::size_t files = 0;
        for (auto it = fs::recursive_directory_iterator(archive_root, ec);
             it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (ec) {
                break;
            }
            if (it->is_regular_file(ec)) {
                ++files;
            }
        }
        check(files == 1, "SC-10 ⑤ 重试归档幂等：归档目录里只有 1 份副本");
        check(ledger.size() == 1, "SC-10 ⑤ 重试不产生第二条台账");

        fs::remove_all(root, ec);
    }

    // ================================ SC-10 反向：归档关闭时不写"成功"
    {
        const fs::path root = make_temp_root("sc10off");
        const fs::path source = root / "src" / "b.dxd";
        write_file(source, "x");

        InMemoryLedgerSink ledger;
        ArchiveConfig cfg;
        cfg.enabled = false;
        ArchiveService service(cfg, ledger);

        ParsedRun parsed = make_parsed(source, 0, 2);
        const ArchiveOutcome outcome = service.archive(parsed);
        AnalysisResult result = make_succeeded_result(300, "nohash");
        apply_archive_outcome(&result, outcome);
        check(result.archive_state == ArchiveState::kNotRequired,
              "SC-10 归档未启用 → archive_state 是 kNotRequired（不是 kVerified）");
        check(result.terminal_state == TaskState::kSucceeded, "SC-10 归档未启用不影响分析终态");

        std::error_code ec;
        fs::remove_all(root, ec);
    }

    evidence.set_failures(failures);
    if (failures == 0) {
        std::printf("\nP5_SCENARIO_S3_PASSED\n");
        return 0;
    }
    std::printf("\nP5_SCENARIO_S3_FAILED: %d\n", failures);
    return 1;
}
