// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果库装配（P7-A2.5-2 / T-STORE-037）
//
// ## 这个用例在钉什么
//
// `StoreBootstrap` 只有五步（路径 → 打开 → 迁移 → 恢复 → 装配），但**顺序**是有
// 语义的。所以这里不测"类存在"，测四件事：
//
//   1. 结果目录没配 → 不装配（D-3），且码是 `no_result_dir` 而不是某个 store 错误；
//   2. 新目录 → 建库 + 迁移到 1 + **适配器真的能用**（commit 一条，size 变 1）；
//   3. 关掉再开（同一个目录）→ 不重复迁移、数据还在。这是"重启后结果还在"的
//      最小可证形态；A2.5-5 的端到端只是把它换成真 `dva.exe`；
//   4. 垃圾文件 → `corrupt` 并且**不重建**（不许把"库坏了"变成"结果全没了"）。
//
// ## DVA_MUTATION
//
//   * 把 `recover()` 那步删掉 → "恢复：.tmp 残骸应被清掉" 红；
//   * 把 ③ 的 `schema_version` 错误检查删掉（当成空库）→ "损坏：必须报 corrupt" 红；
//   * 把 ④ 挪到 ③ 之前 → 恢复读不到 `payload_state`（新库上直接红）。
//
// 数据目录：`tests/p7` 的用例都不写仓库内路径，一律 temp 目录。

#include "dva/application/Result.h"
#include "dva/application/ports/DiagnosticsSink.h"
#include "dva/store/Database.h"
#include "dva/store/Schema.h"

#include "evidence.h"
#include "store_bootstrap.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace dva;
using namespace dva::app;
using application::AnalysisResult;
using application::OutputDesc;
using application::PersistenceState;
using application::ResultId;
using application::TaskState;
using domain::AxisSpec;

namespace {

dva::test::Evidence evidence(DVA_TEST_ID);

int g_failures = 0;
int g_assertions = 0;

void check(bool condition, const char *what)
{
    evidence.add_assertions(1);
    ++g_assertions;
    if (!condition) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %s\n", what);
    }
}

struct TempDir
{
    fs::path path;
    TempDir()
    {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path()
                / ("dva_p7_bootstrap_" + std::to_string(static_cast<long long>(stamp)));
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path, ec);
    }
    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

/// 一条最小的可提交结果：一个均匀时间轴输出、两个点。
/// 字段集与 `p7.result_adapter` 里的完整版一致，只是省掉三态参数等无关部分。
AnalysisResult make_result(ResultId id)
{
    AnalysisResult r;
    r.result_id = id;
    r.task_id = 1;
    r.request_id = 2;
    r.op_id = "spectrum.fft";
    r.op_version = "0.1.0-p4";
    r.engine_id = "org.dva.engine.m2c";
    r.quality = domain::QualityLevel::kExact;
    r.terminal_state = TaskState::kSucceeded;
    r.persistence = PersistenceState::kCommitted;
    r.finished_unix_ms = 1'767'225'600'000;

    OutputDesc out;
    out.output_id = "magnitude";
    out.dims = { 2 };
    out.axis = AxisSpec::make_uniform_time(domain::UniformTimeAxis{ 25600.0, 0.0 });
    out.data = { 1.5, 2.5 };
    r.outputs = { out };
    return r;
}

} // namespace

int main()
{
    TempDir tmp;

    // ---- 1. 结果目录没配 → 不装配（D-3）----
    {
        StoreBootstrapReport report;
        auto boot = StoreBootstrap::open("", &report);
        check(boot == nullptr, "no-dir: 结果目录为空时必须返回 nullptr（退回内存 store）");
        check(report.code == kBootstrapNoResultDir,
              "no-dir: 码必须是 no_result_dir（不是 store 错误）");
        check(!report.ok, "no-dir: report.ok 必须是 false");
    }

    // ---- 2. 新目录：建库 + 迁移 + 装配，且适配器真的能用 ----
    ResultId written_id = 0;
    {
        const std::string fresh = (tmp.path / "fresh").u8string();
        StoreBootstrapReport report;
        application::RecordingDiagnosticsSink diag;
        auto boot = StoreBootstrap::open(fresh, &report, &diag);
        check(boot != nullptr, "fresh: 应打开成功");
        if (boot == nullptr) {
            std::fprintf(stderr, "  detail: %s / %s\n", report.code.c_str(), report.detail.c_str());
            evidence.set_failures(g_failures);
            evidence.finish();
            return 1;
        }
        check(report.ok && report.code == store::code::kOk, "fresh: report 应是 ok");
        check(report.created, "fresh: 新目录应被标成 created（版本 0 → 1）");
        check(report.from_version == 0 && report.to_version == store::results_schema_version(),
              "fresh: 版本应从 0 迁到最新");
        check(report.backup_path.empty(), "fresh: 新建库不该有迁移前备份（没有东西可备）");
        check(fs::exists(fs::u8path(report.db_path)), "fresh: 库文件应真的落在结果目录下");
        check(report.db_path.find("dva-results.db") != std::string::npos,
              "fresh: 库名必须是 dva-results.db（D-2）");
        check(report.recovery_ok, "fresh: 空目录的恢复应无错");

        // 适配器：commit 一条 → size 变 1（证明装配不是"造了个空壳"）。
        const ResultId id = boot->ids().next_result();
        check(id != 0, "fresh: id 源应能发号");
        AnalysisResult r = make_result(id);
        std::string err;
        check(boot->results().commit(r, &err), "fresh: 装配好的结果仓库应能 commit");
        check(boot->results().size() == 1, "fresh: commit 之后应有 1 条");

        // 生产装配链：StoreBootstrap 注入的 sink 必须抵达 SqliteResultStore。
        // 声称归属项目但引用不存在的 run，稳定触发 run_missing 诊断。
        AnalysisResult rejected = make_result(id + 1);
        rejected.test_item_id = "test-item";
        rejected.test_run_id = 987654321;
        std::string rejected_err;
        check(!boot->results().commit(rejected, &rejected_err), "diag: 不存在的 run 必须拒绝提交");
        check(diag.has("result_commit_failed"),
              "diag: StoreBootstrap 注入的 sink 必须收到 result_commit_failed");
        check(diag.has_error("result_commit_failed"), "diag: result_commit_failed 必须为 error 级");

        written_id = id;
    }

    // ---- 3. 重开同一目录：不重复迁移、数据还在（"重启"的最小形态）----
    {
        const std::string fresh = (tmp.path / "fresh").u8string();
        StoreBootstrapReport report;
        auto boot = StoreBootstrap::open(fresh, &report);
        check(boot != nullptr, "reopen: 应打开成功");
        if (boot != nullptr) {
            check(!report.created, "reopen: 不该再被标成 created");
            check(report.from_version == store::results_schema_version()
                          && report.to_version == store::results_schema_version(),
                  "reopen: 已是最新版本时不该再迁移（from == to == 最新）");
            check(boot->results().size() == 1, "reopen: 上次写的那条必须还在（这才是'持久'）");
            AnalysisResult got;
            check(boot->results().query(written_id, &got), "reopen: 按 id 应能查回上次写的那条");
            check(got.outputs.size() == 1 && got.outputs[0].data.size() == 2, "reopen: 载荷应完好");
        }
    }

    // ---- 4. 恢复：`.tmp` 残骸必须被清掉（证明 ④ 真的跑了）----
    {
        const std::string fresh = (tmp.path / "fresh").u8string();
        const fs::path payload_dir = fs::u8path(fresh) / "payloads" / std::to_string(written_id);
        std::error_code ec;
        fs::create_directories(payload_dir, ec);
        const fs::path leftover = payload_dir / "0.dvpy.tmp";
        std::FILE *f = std::fopen(leftover.string().c_str(), "wb");
        if (f != nullptr) {
            std::fwrite("half", 1, 4, f);
            std::fclose(f);
        }
        check(fs::exists(leftover), "recover: 先要造出一个 .tmp 残骸");

        StoreBootstrapReport report;
        auto boot = StoreBootstrap::open(fresh, &report);
        check(boot != nullptr, "recover: 应打开成功");
        check(report.recovery_ok, "recover: 恢复应无错");
        check(report.temp_files_removed == 1, "recover: .tmp 残骸应被清掉（且只清这一个）");
        check(!fs::exists(leftover), "recover: 残骸文件应真的不在了");
    }

    // ---- 5. 垃圾文件 → corrupt，且**不重建** ----
    {
        const fs::path bad_dir = tmp.path / "bad";
        std::error_code ec;
        fs::create_directories(bad_dir, ec);
        const fs::path bad_db = bad_dir / "dva-results.db";
        std::FILE *f = std::fopen(bad_db.string().c_str(), "wb");
        if (f != nullptr) {
            const char junk[80] = "not a database, not even close, just some bytes to confuse it";
            std::fwrite(junk, 1, sizeof(junk), f);
            std::fclose(f);
        }
        const auto size_before = fs::file_size(bad_db, ec);

        StoreBootstrapReport report;
        auto boot = StoreBootstrap::open(bad_dir.u8string(), &report);
        check(boot == nullptr, "corrupt: 垃圾库必须打开失败");
        check(report.code == store::code::kCorrupt, "corrupt: 码必须是 corrupt（不许当空库）");
        const auto size_after = fs::file_size(bad_db, ec);
        check(size_before == size_after, "corrupt: 不许重建/覆盖用户的库文件");
    }

    evidence.set_failures(g_failures);
    evidence.finish();
    if (g_failures != 0) {
        std::printf("\n%d / %d 条断言失败\n", g_failures, g_assertions);
        return 1;
    }
    std::printf("\nPASS: %d 条断言，0 条失败\n", g_assertions);
    return 0;
}
