// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `IResultStore` 适配器往返（P7-A2 判据 / T-STORE-020）
//
// ## 这条用例的靶子
//
// 翻译层最容易出的不是"崩了"，而是**悄悄丢字段**：写的时候少写一个键，读回来是默认值，
// 没人报错。仓库里已经有一个现成的例子——`.dvres` 的 axis 编码只写了 `uniform_time`
// 一种（`dvres_store.cpp:372-375`），其余五种 kind 的字段全部静默丢失。
//
// 所以这里逐条钉住：
//
//   ① **六种 axis kind 逐个往返**，每种都要把它自己的字段带回来（不是"kind 对了就行"）；
//   ② **双精度逐位相等**：`1.0/3.0` 走 JSON 再回来必须 `memcmp` 相等
//      （`Writer::value(double)` 用 `%.17g`；换成 `std::to_string` 会红）；
//   ③ `parameters` 的三态（f64 / f64_vec / utf8）各自保形；
//   ④ `unit_unknown`、`quality == nullopt` 这类"缺席/未知"的语义不被压成默认值；
//   ⑤ `input_ranges` 的全部字段；
//   ⑥ `feature.analysis` 的特征点按 `feature` × `time_series` 配对落库。
//
// ## DVA_MUTATION（改哪一行会红）
//
//   * 删掉 `timestamped` 分支的 `t_last_s` → ① 中 timestamped 那条红；
//   * `Writer::value(double)` 改成 `std::to_string` → ② 红；
//   * `collect_points` 里去掉长度相等的检查 → ⑥ 里"长度不等不写点"那条红。

#include "adapters/sqlite_result_store.h"

#include "dva/store/Database.h"
#include "dva/store/Migration.h"
#include "dva/store/ResultRepository.h"
#include "dva/store/Schema.h"

#include "evidence.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace dva;
using application::AnalysisResult;
using application::InputRange;
using application::OutputDesc;
using domain::AxisSpec;
using domain::Diagnostic;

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

/// 带 detail 的重载（⑧ 的一致性校验要打印可读错误码）。
void check(bool condition, const char *what, const std::string &detail)
{
    evidence.add_assertions(1);
    ++g_assertions;
    if (!condition) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %s — %s\n", what, detail.c_str());
    }
}

bool same_bits(double a, double b)
{
    // 位级判据（T0）：比较 IEEE-754 位模式，不是数值相等——NaN 载荷与 -0.0 都要算
    // "不一致"。x86-64/ARM64 上 double 无填充位，memcmp 安全。
    // NOLINTNEXTLINE(bugprone-suspicious-memory-comparison)
    return std::memcmp(&a, &b, sizeof(double)) == 0;
}

struct TempDir
{
    fs::path path;
    TempDir()
    {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path()
                / ("dva_p7_adapter_" + std::to_string(static_cast<long long>(stamp)));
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

store::OpenOptions defaults()
{
    return store::OpenOptions{};
}

/// 六种 axis 各来一个，字段取互不相同的值——取 0 的话"没写"和"写对了"分不出来。
std::vector<AxisSpec> all_axis_kinds()
{
    std::vector<AxisSpec> axes;

    axes.push_back(AxisSpec::make_uniform_time(domain::UniformTimeAxis{ 25600.0, 0.5 }));

    AxisSpec stamped;
    stamped.kind = AxisSpec::Kind::timestamped;
    stamped.stamped.source = domain::TimestampedAxis::Source::derived;
    stamped.stamped.t0_s = 1.25;
    stamped.stamped.t_last_s = 99.5;
    axes.push_back(stamped);

    AxisSpec order;
    order.kind = AxisSpec::Kind::order;
    order.order.max_order = 12.5;
    order.order.resolution = 64;
    axes.push_back(order);

    AxisSpec angle;
    angle.kind = AxisSpec::Kind::angle;
    angle.angle.samples_per_rev = 360.0;
    axes.push_back(angle);

    AxisSpec freq;
    freq.kind = AxisSpec::Kind::frequency;
    freq.freq.f_min_hz = 0.0;
    freq.freq.f_max_hz = 12800.0;
    freq.freq.bins = 512;
    axes.push_back(freq);

    AxisSpec rpm;
    rpm.kind = AxisSpec::Kind::rpm;
    rpm.rpm.rpm_min = 800.0;
    rpm.rpm.rpm_max = 1800.0;
    rpm.rpm.bins = 100;
    axes.push_back(rpm);

    return axes;
}

bool same_axis(const AxisSpec &a, const AxisSpec &b)
{
    if (a.kind != b.kind) {
        return false;
    }
    switch (a.kind) {
    case AxisSpec::Kind::none:
        return true;
    case AxisSpec::Kind::uniform_time:
        return same_bits(a.uniform.sample_rate_hz, b.uniform.sample_rate_hz)
                && same_bits(a.uniform.t0_s, b.uniform.t0_s);
    case AxisSpec::Kind::timestamped:
        return a.stamped.source == b.stamped.source && same_bits(a.stamped.t0_s, b.stamped.t0_s)
                && same_bits(a.stamped.t_last_s, b.stamped.t_last_s);
    case AxisSpec::Kind::order:
        return same_bits(a.order.max_order, b.order.max_order)
                && a.order.resolution == b.order.resolution;
    case AxisSpec::Kind::angle:
        return same_bits(a.angle.samples_per_rev, b.angle.samples_per_rev);
    case AxisSpec::Kind::frequency:
        return same_bits(a.freq.f_min_hz, b.freq.f_min_hz)
                && same_bits(a.freq.f_max_hz, b.freq.f_max_hz) && a.freq.bins == b.freq.bins;
    case AxisSpec::Kind::rpm:
        return same_bits(a.rpm.rpm_min, b.rpm.rpm_min) && same_bits(a.rpm.rpm_max, b.rpm.rpm_max)
                && a.rpm.bins == b.rpm.bins;
    }
    return false;
}

AnalysisResult make_axes_result()
{
    AnalysisResult r;
    r.result_id = 100;
    r.task_id = 5;
    r.request_id = 6;
    r.test_run_id = 42;
    r.channel_id = 2;
    r.op_id = "spectrum.fft";
    r.op_version = "0.1.0-p4";
    r.engine_id = "org.dva.engine.m2c";
    r.quality = domain::QualityLevel::kTolerated;
    r.terminal_state = application::TaskState::kSucceeded;
    r.persistence = application::PersistenceState::kCommitted;
    r.finished_unix_ms = 1'767'225'600'000;

    // 三个参数三态 + 一个"除不尽"的值（逐位相等的靶子）。
    r.parameters["fs"] = domain::ParamValue::make_f64(25600.0);
    r.parameters["third"] = domain::ParamValue::make_f64(1.0 / 3.0);
    r.parameters["weights"] = domain::ParamValue::make_vec({ 0.1, 1.0 / 7.0, 3.0 });
    r.parameters["label"] = domain::ParamValue::make_text("通道5");

    Diagnostic d1;
    d1.code = "downsampled";
    d1.message = "降采样 2×";
    d1.truncated = true;
    Diagnostic d2;
    d2.code = "missing_ref";
    d2.message = "缺少参考通道";
    d2.missing = true;
    r.diagnostics = { d1, d2 };

    InputRange range;
    range.start = 1024;
    range.count = 0; // 用户原值：0 = 到末尾
    range.requested_span = 50000;
    range.original_count = 200000;
    range.analysed_count = 50000;
    range.policy = application::InputPolicy::kFirstN;
    range.cap_samples = 50000;
    range.policy_source = "catalog";
    range.decision = "first_n";
    r.input_ranges = { range };

    const std::vector<AxisSpec> axes = all_axis_kinds();
    for (std::size_t i = 0; i < axes.size(); ++i) {
        OutputDesc out;
        out.output_id = "out" + std::to_string(i);
        out.dims = { 10 + i };
        out.unit = (i == 0) ? "" : "g";
        out.unit_unknown = (i == 0); // 空串二义要靠它区分
        out.axis = axes[i];
        out.dim_labels = { "t" };
        if (i != 2) {
            out.quality = domain::QualityLevel::kExact;
        } // i == 2 故意缺席：必须保持 nullopt
        out.data.assign(static_cast<std::size_t>(10 + i), static_cast<double>(i) + 0.5);
        r.outputs.push_back(std::move(out));
    }
    return r;
}

AnalysisResult make_feature_result()
{
    AnalysisResult r;
    r.result_id = 200;
    r.task_id = 7;
    r.request_id = 8;
    r.op_id = "feature.analysis";
    r.op_version = "0.1.0-p4";
    r.quality = domain::QualityLevel::kExact;
    r.terminal_state = application::TaskState::kSucceeded;
    r.persistence = application::PersistenceState::kCommitted;
    r.finished_unix_ms = 1'767'225'700'000;
    r.parameters["feature_id"] = domain::ParamValue::make_f64(11.0);
    r.parameters["l"] = domain::ParamValue::make_f64(1024.0);

    // 按**生产形态**构造：ExecutionBackend 把 output_id 编成 op#index，
    // 目录语义名放在 semantic_id。旧 fixture 直接叫 time_series/feature，
    // 于是 collect_points 即使在生产命名下全漏也测不出来。
    OutputDesc times;
    times.output_id = "feature.analysis#0";
    times.semantic_id = "time_series";
    times.dims = { 10 };
    times.axis = AxisSpec::make_uniform_time(domain::UniformTimeAxis{ 25600.0, 0.0 });
    OutputDesc series;
    series.output_id = "feature.analysis#1";
    series.semantic_id = "feature";
    series.dims = { 10 };
    series.axis = AxisSpec::make_uniform_time(domain::UniformTimeAxis{ 25600.0, 0.0 });
    series.unit_unknown = true;

    for (int i = 0; i < 10; ++i) {
        times.data.push_back(0.04 * (i + 1));
        series.data.push_back(0.87 - 0.003 * i);
    }
    r.outputs = { times, series };
    return r;
}

} // namespace

int main()
{
    TempDir tmp;
    const std::string db_path = (tmp.path / "dva-results.db").string();
    const std::string result_dir = tmp.path.u8string();

    store::StoreError err;
    auto db = store::Database::open(db_path, store::OpenMode::kReadWrite, defaults(), &err);
    check(db != nullptr, "open: 建库");
    if (!db) {
        return 1;
    }
    check(store::migrate(*db, store::results_migrations(), &err).to_version
                  == store::results_schema_version(),
          "setup: 迁移");

    app::SqliteResultStore writer(*db, result_dir);
    writer.set_operator(1, "admin");

    const AnalysisResult original = make_axes_result();
    std::string commit_err;
    const bool committed = writer.commit(original, &commit_err);
    if (!committed) {
        std::fprintf(stderr, "  commit detail: %s\n", commit_err.c_str());
    }
    check(committed, "commit: 应成功");
    check(writer.size() == 1, "size: 应有 1 条");

    // 换一个连接读——证明数据真在库里。
    store::StoreError reopen_err;
    auto db2 = store::Database::open(db_path, store::OpenMode::kReadWrite, defaults(), &reopen_err);
    check(db2 != nullptr, "reopen: 应能重开");
    if (!db2) {
        return 1;
    }
    app::SqliteResultStore reader(*db2, result_dir);

    AnalysisResult back;
    check(reader.query(original.result_id, &back), "query: 应能读回");

    // ---- ① 六种 axis kind 逐个往返 ----------------------------------------
    check(back.outputs.size() == original.outputs.size(), "axis: 输出路数相等");
    if (back.outputs.size() == original.outputs.size()) {
        for (std::size_t i = 0; i < original.outputs.size(); ++i) {
            const AxisSpec &want = original.outputs[i].axis;
            const AxisSpec &got = back.outputs[i].axis;
            char label[64] = { 0 };
            std::snprintf(label, sizeof(label), "axis[%zu]: kind=%u 的全部字段必须往返", i,
                          static_cast<unsigned>(want.kind));
            check(same_axis(want, got), label);
        }
        // 单独钉一条 timestamped 的 t_last_s：它是最容易被漏掉的那个字段。
        check(same_bits(back.outputs[1].axis.stamped.t_last_s, 99.5),
              "axis: timestamped.t_last_s 必须是 99.5（不是默认 0）");
        check(back.outputs[0].unit_unknown, "unit: 空串 + unit_unknown 保留");
        check(!back.outputs[2].quality.has_value(), "quality: 缺席仍是缺席（不是被默认成 0）");
        check(back.outputs[0].dims == original.outputs[0].dims, "dims: 相等");
        check(back.outputs[0].dim_labels == original.outputs[0].dim_labels, "dim_labels: 相等");
    }

    // ---- ② 双精度逐位相等 -------------------------------------------------
    {
        const auto it = back.parameters.find("third");
        check(it != back.parameters.end(), "params: third 存在");
        if (it != back.parameters.end()) {
            check(same_bits(it->second.scalar, 1.0 / 3.0),
                  "params: 1.0/3.0 必须逐位相等（%.17g，不是 6 位小数）");
        }
        check(back.parameters.at("fs").scalar == 25600.0, "params: fs 相等");
        check(back.parameters.at("label").text == "通道5", "params: utf8 保形");
        const auto &vec = back.parameters.at("weights").vec;
        check(vec.size() == 3 && same_bits(vec[1], 1.0 / 7.0), "params: f64_vec 保形且逐位相等");
    }

    // ---- ④ diagnostics ----------------------------------------------------
    check(back.diagnostics.size() == 2, "diag: 两条");
    if (back.diagnostics.size() == 2) {
        check(back.diagnostics[0].code == "downsampled" && back.diagnostics[0].truncated,
              "diag: code 与 truncated");
        check(back.diagnostics[1].missing, "diag: missing");
    }

    // ---- ⑤ input_ranges ---------------------------------------------------
    check(back.input_ranges.size() == 1, "ranges: 一条");
    if (back.input_ranges.size() == 1) {
        const InputRange &r = back.input_ranges[0];
        check(r.start == 1024 && r.count == 0 && r.requested_span == 50000,
              "ranges: start/count/requested_span");
        check(r.original_count == 200000 && r.analysed_count == 50000, "ranges: 两个计数");
        check(r.policy == application::InputPolicy::kFirstN && r.cap_samples == 50000,
              "ranges: policy 与 cap");
        check(r.policy_source == "catalog" && r.decision == "first_n", "ranges: 两个字符串");
    }

    // ---- ⑥ 特征点 ---------------------------------------------------------
    {
        app::SqliteResultStore feature_writer(*db, result_dir);
        const AnalysisResult feat = make_feature_result();
        check(feature_writer.commit(feat, &commit_err), "feature: commit 应成功");

        store::StoreError find_err;
        auto rec = store::find(*db, 200, result_dir, false, &find_err);
        check(rec.has_value(), "feature: 应能在库里找到");
        if (rec) {
            check(rec->points.size() == 10, "feature: 应写入 10 个点（防 N-1）");
            check(rec->feature_id.has_value() && *rec->feature_id == 11,
                  "feature: feature_id 来自参数（不是输出下标）");
            if (rec->points.size() == 10) {
                check(same_bits(rec->points[0].t_s, 0.04) && same_bits(rec->points[0].value, 0.87),
                      "feature: 第一个点的 t_s/value 相等");
                check(same_bits(rec->points[9].value, 0.87 - 0.003 * 9),
                      "feature: 最后一个点的值相等");
            }
        }

        // 长度不等 → 不写点（截断对齐会造出"点都在、时间错位"的趋势）。
        AnalysisResult broken = make_feature_result();
        broken.result_id = 201;
        broken.outputs[1].data.pop_back(); // feature 少一个
        broken.outputs[1].dims = { 9 };
        check(feature_writer.commit(broken, &commit_err), "feature: 长度不等时 commit 仍成功");
        auto broken_rec = store::find(*db, 201, result_dir, false, &find_err);
        check(broken_rec && broken_rec->points.empty(),
              "feature: 两路长度不等时不许写点（截断对齐会静默错位）");
    }

    // ---- ⑦ erase / size ---------------------------------------------------
    check(reader.erase(original.result_id, &commit_err), "erase: 应成功");
    AnalysisResult gone;
    check(!reader.query(original.result_id, &gone), "erase: 读不到了");

    // ---- ⑧ §7.4 提交时一致性校验（设计 M-03 / D-16） ------------------------
    //
    // 声称可追溯的结果（test_item_id 非空）必须能穿过三道闸：
    //   run_missing → run_untraced → snapshot_mismatch，全过才允许 insert。
    // 每道闸各来一个负向例 + 一个全绿正向例；负向例的错误码必须可读。
    {
        auto exec = [this_db = db.get()](const std::string &sql) {
            return this_db->exec(sql).ok();
        };
        check(exec("INSERT INTO files(file_pk, identity_key, canonical_path, display_name,"
                   " size_bytes, mtime_unix_ns, discovered_unix_ns)"
                   " VALUES(501, 'v1|trace|1|1', 'D:/t/trace.bin', 'trace.bin', 1, 1, 1)"),
              "trace setup: files 行");
        check(exec("INSERT INTO runs(run_id, file_pk, test_item_index, source_path,"
                   " created_unix_ms) VALUES(500, 501, -1, 'D:/t/trace.bin', 1)"),
              "trace setup: runs 行（未关联 Occurrence）");
        // `results` 有复合外键 `(run_id, channel_id) → channels(run_id, channel_id)`：
        // 生产里由 `SqliteRunHistory::record()` 连 channels 一起写，这里造同样的形状。
        check(exec("INSERT INTO channels(run_id, channel_id, name, sample_rate_hz, axis_kind)"
                   " VALUES(500, 2, '通道3', 25600.0, 1)"),
              "trace setup: channels 行（复合外键的父行）");
        check(exec("INSERT INTO test_item_snapshots(snapshot_id, test_item_id, legacy_index,"
                   " name_snapshot, catalog_version, config_digest, created_unix_ns)"
                   " VALUES('mid_tail_reducer_fatigue@fnv1a64:abc',"
                   " 'mid_tail_reducer_fatigue', 3, '中尾减速器疲劳试验', 1, 'fnv1a64:abc', 1)"),
              "trace setup: 快照 A");
        check(exec("INSERT INTO test_item_snapshots(snapshot_id, test_item_id, legacy_index,"
                   " name_snapshot, catalog_version, config_digest, created_unix_ns)"
                   " VALUES('mid_tail_reducer_fatigue@fnv1a64:other',"
                   " 'mid_tail_reducer_fatigue', 3, '中尾减速器疲劳试验', 2, 'fnv1a64:other', 2)"),
              "trace setup: 快照 B");
        check(exec("INSERT INTO offline_import_batches(batch_id, test_item_snapshot_id,"
                   " operator_id, mode, created_unix_ns)"
                   " VALUES(9, 'mid_tail_reducer_fatigue@fnv1a64:abc', '', 0, 1)"),
              "trace setup: 离线批次");
        check(exec("INSERT INTO source_occurrences(occurrence_id, identity_key, file_pk,"
                   " test_item_snapshot_id, origin, import_batch_id, discovered_unix_ns, state)"
                   " VALUES(7, 'v1|trace|1|1', 501,"
                   " 'mid_tail_reducer_fatigue@fnv1a64:abc', 1, 9, 1, 'parsed')"),
              "trace setup: Occurrence（快照 A，来源=离线批次）");

        auto traced = [&original](std::uint64_t result_id) {
            AnalysisResult r = original;
            r.result_id = result_id;
            r.task_id = 50;
            r.request_id = 51;
            r.test_item_id = "mid_tail_reducer_fatigue";
            r.test_item_name = "中尾减速器疲劳试验";
            r.test_item_snapshot_id = "mid_tail_reducer_fatigue@fnv1a64:abc";
            return r;
        };

        // 闸 1：run 不在库里 → 拒绝（不降级成无归属结果）。
        AnalysisResult missing = traced(300);
        missing.test_run_id = 424242;
        check(!writer.commit(missing, &commit_err), "trace: run 不存在 → 拒绝");
        check(commit_err.find("run_missing") != std::string::npos,
              "trace: 错误码可读（run_missing）", commit_err);

        // 闸 2：run 在库里但没挂 Occurrence → 拒绝。
        AnalysisResult untraced = traced(301);
        untraced.test_run_id = 500;
        check(!writer.commit(untraced, &commit_err), "trace: run 未关联来源 → 拒绝");
        check(commit_err.find("run_untraced") != std::string::npos,
              "trace: 错误码可读（run_untraced）", commit_err);

        // 闸 3：挂上 Occurrence（快照 A）但结果声称快照 B → 拒绝。
        check(exec("UPDATE runs SET source_occurrence_id = 7 WHERE run_id = 500"),
              "trace setup: run 挂上 Occurrence");
        AnalysisResult mismatch = traced(302);
        mismatch.test_run_id = 500;
        mismatch.test_item_snapshot_id = "mid_tail_reducer_fatigue@fnv1a64:other";
        check(!writer.commit(mismatch, &commit_err), "trace: 快照不一致 → 拒绝");
        check(commit_err.find("snapshot_mismatch") != std::string::npos,
              "trace: 错误码可读（snapshot_mismatch）", commit_err);

        // 正向：三道闸全过 → 写入成功，且项目字段能读回。
        {
            // 临时诊断：FK 失败时定位到底缺哪张表（定位后删除）。
            store::StoreError diag_err;
            auto d = db->prepare(
                    "SELECT (SELECT COUNT(*) FROM runs WHERE run_id = 500),"
                    " (SELECT COUNT(*) FROM source_occurrences WHERE occurrence_id = 7),"
                    " (SELECT source_occurrence_id FROM runs WHERE run_id = 500),"
                    " (SELECT COUNT(*) FROM files WHERE file_pk = 501)",
                    &diag_err);
            if (d) {
                store::StoreError se;
                if (d->step(&se)) {
                    std::printf("  diag: runs500=%lld occ7=%lld run.src_occ=%lld users1=%lld\n",
                                static_cast<long long>(d->column_int64(0)),
                                static_cast<long long>(d->column_int64(1)),
                                static_cast<long long>(d->column_int64(2)),
                                static_cast<long long>(d->column_int64(3)));
                } else {
                    std::printf("  diag: step 失败 %s %s\n", se.code.c_str(), se.detail.c_str());
                }
            } else {
                std::printf("  diag: prepare 失败 %s %s\n", diag_err.code.c_str(),
                            diag_err.detail.c_str());
            }
        }
        AnalysisResult ok_trace = traced(303);
        ok_trace.test_run_id = 500;
        check(writer.commit(ok_trace, &commit_err), "trace: 一致 → 写入成功", commit_err);
        store::StoreError find_err;
        auto rec = store::find(*db, 303, result_dir, false, &find_err);
        check(rec.has_value(), "trace: 能读回");
        if (rec) {
            check(rec->test_item_id == "mid_tail_reducer_fatigue", "trace: test_item_id 往返");
            check(rec->test_item_name == "中尾减速器疲劳试验", "trace: 名称快照往返");
            check(rec->test_item_snapshot_id == "mid_tail_reducer_fatigue@fnv1a64:abc",
                  "trace: 快照主键往返");
            check(rec->run_id.has_value() && *rec->run_id == 500,
                  "trace: run_id 未被清空（不许降级）");
            check(rec->file_pk.has_value() && *rec->file_pk == 501,
                  "trace: file_pk 由 Occurrence 反查填入（§7.4 校验 4 的正向面）");
        }
    }

    // ---- 详情路径：没有 Occurrence 的 Run 也必须把文件带上（2026-12-01）------
    //
    // 现场症状：源数据页点「详情」打开的分析，结果页「文件」列显示「未记录」，
    // 而那个文件正是用户点进来的那一个。成因是 `results.file_pk` **只**在
    // Occurrence 反查时才填——详情窗口的 Run 不登记来源事件，于是整列为空。
    // `runs.file_pk` 在 Run 入仓时就写好了，那才是"这批样本来自哪个文件"的
    // 既有事实，兜底取它即可。
    //
    // 判据落在**读回的列**上，不是"commit 返回 true"：返回 true 而列是 NULL
    // 正是这次的缺陷形态。
    {
        auto exec = [this_db = db.get()](const std::string &sql) {
            return this_db->exec(sql).ok();
        };
        check(exec("INSERT INTO runs(run_id, file_pk, test_item_index, source_path,"
                   " created_unix_ms) VALUES(600, 501, -1, 'D:/t/view.bin', 2)"),
              "detail setup: 详情 Run（无 Occurrence）");
        check(exec("INSERT INTO channels(run_id, channel_id, name, sample_rate_hz, axis_kind)"
                   " VALUES(600, 2, '通道3', 25600.0, 1)"),
              "detail setup: channels 行（结果行的复合外键父行）");
        AnalysisResult detail = original;
        detail.result_id = 304;
        detail.task_id = 60;
        detail.request_id = 61;
        detail.test_run_id = 600;
        detail.test_item_id.clear();
        detail.test_item_name.clear();
        detail.test_item_snapshot_id.clear();
        check(writer.commit(detail, &commit_err), "detail: 无归属结果仍可写入", commit_err);
        store::StoreError detail_err;
        auto drec = store::find(*db, 304, result_dir, false, &detail_err);
        check(drec.has_value(), "detail: 能读回");
        if (drec) {
            check(drec->file_pk.has_value() && *drec->file_pk == 501,
                  "detail: file_pk 由 runs.file_pk 兜底填入（「文件」列不再是未记录）");
            check(drec->run_id.has_value() && *drec->run_id == 600,
                  "detail: run_id 保留（兜底不是降级）");
        }
    }

    evidence.set_failures(g_failures);
    evidence.finish();

    std::printf("%s: %d 条断言，%d 条失败\n", g_failures == 0 ? "PASS" : "FAIL", g_assertions,
                g_failures);
    return g_failures == 0 ? 0 : 1;
}
