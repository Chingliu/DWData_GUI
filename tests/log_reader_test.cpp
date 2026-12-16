// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// LogReader 验收测试（LOG-DESIGN §7，L-D12 / §6.2.1）。
//
// 覆盖：
//   * v2 正常解析（schema_version / channel / span_id）；
//   * v1 历史行（无 schema_version）按 cat 推导 channel；
//   * 未知 schema 版本 → parse_error（不静默跳过）；
//   * 损坏行 → parse_error；
//   * 过滤矩阵：级别 / channel / category / 文本 / span_id；
//   * 空行跳过、\r\n 行尾。
#ifndef DVA_TEST_TMP_DIR
#  define DVA_TEST_TMP_DIR "."
#endif

#include "dva/platform/LogReader.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

int failures = 0;

void check(bool ok, const char *what)
{
    std::printf(ok ? "[PASS] %s\n" : "[FAIL] %s\n", what);
    if (!ok) {
        ++failures;
    }
}

const char *kV2Info =
        "{\"schema_version\":2,\"ts\":\"2026-11-04T00:00:00.000Z\",\"lvl\":\"info\","
        "\"channel\":\"log\",\"cat\":\"app\",\"proc\":\"host\",\"pid\":1,\"tid\":-2,"
        "\"session\":\"s1\",\"task\":\"t-1\",\"module\":\"engine.m2c\",\"op\":\"op.a\","
        "\"event\":\"app.start\",\"msg\":\"hello world\"}";

const char *kV2Diag =
        "{\"schema_version\":2,\"ts\":\"2026-11-04T00:00:01.000Z\",\"lvl\":\"error\","
        "\"channel\":\"diag\",\"cat\":\"diag\",\"proc\":\"host\",\"pid\":1,\"tid\":-2,"
        "\"session\":\"s1\",\"event\":\"diag.fail\",\"msg\":\"boom\",\"span_id\":\"sp-9\"}";

// 历史行：无 schema_version、无 channel、seq 在 kv 里。
const char *kV1 =
        "{\"ts\":\"2026-10-28T03:01:31.378Z\",\"lvl\":\"error\",\"cat\":\"diag\",\"proc\":\"host\","
        "\"pid\":7,\"tid\":-3,\"session\":\"\",\"event\":\"terminal_delivery_degraded\","
        "\"msg\":\"max attempts reached\",\"kv\":{\"subject\":\"event_bus\",\"seq\":42}}";

const char *kUnknownVersion =
        "{\"schema_version\":99,\"ts\":\"x\",\"lvl\":\"info\",\"cat\":\"app\",\"event\":\"e\","
        "\"msg\":\"m\"}";

void write_file(const std::string &path, const std::string &content)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << content;
}

} // namespace

int main()
{
    using namespace dva::log::reader;
    const std::string dir = std::string(DVA_TEST_TMP_DIR) + "/dva_log_reader_out";
    // 每轮从空目录开始：残留的轮转/备份文件会让"仅发现 dva.log"这类
    // 计数断言随上一轮的产物漂移（2026-11-05 审计）。
    {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::remove_all(dir + "_rename", ec);
    }
    // 建会话目录结构 <root>/<session>/dva.log
    const std::string session_dir = dir + "/20261104-000000-1";
    {
        std::error_code ec;
        std::filesystem::create_directories(session_dir, ec); // 已存在不算错
    }
    const std::string log_path = session_dir + "/dva.log";
    write_file(log_path,
               std::string(kV2Info) + "\r\n" + kV2Diag + "\n" + kV1 + "\n" + kUnknownVersion
                       + "\n{ broken json\n\n");

    // 单行解析
    {
        Record r;
        check(parse_line(kV2Info, &r) && !r.parse_error, "v2 行解析成功");
        check(r.schema_version == 2, "v2 schema_version=2");
        check(r.channel == Channel::log, "v2 channel=log");
        check(r.level == Level::info, "v2 lvl=info");
        check(r.message == "hello world", "v2 msg");
        check(r.task == "t-1", "v2 task");
    }
    {
        Record r;
        check(parse_line(kV2Diag, &r) && !r.parse_error, "v2 diag 行解析成功");
        check(r.channel == Channel::diag, "显式 channel=diag");
        check(r.span_id == "sp-9", "span_id 解析");
    }
    {
        Record r;
        check(parse_line(kV1, &r) && !r.parse_error, "v1 历史行解析成功");
        check(r.schema_version == 0, "v1 无版本号记 0");
        check(r.channel == Channel::diag, "v1 由 cat=diag 推导 channel=diag");
        check(r.seq == 42, "v1 seq 从 kv.seq 兼容读取");
    }
    {
        Record r;
        check(parse_line(kUnknownVersion, &r) && r.parse_error, "未知 schema 版本 → parse_error");
        check(parse_line("{ broken json", &r) && r.parse_error, "损坏行 → parse_error");
        check(!parse_line("", &r), "空行不产出记录");
    }

    // 过滤类断言只看非异常记录（parse_error 记录无条件带入，由 include_parse_errors 控制）。
    const auto matched_records = [](const QueryResult &res) {
        std::vector<Record> out;
        for (const Record &r : res.records) {
            if (!r.parse_error) {
                out.push_back(r);
            }
        }
        return out;
    };

    // channel 过滤
    {
        Filter f;
        f.any_channel = false;
        f.channels = { Channel::diag };
        const QueryResult res = query_file(log_path, f);
        const std::vector<Record> recs = matched_records(res);
        bool all_diag = true;
        for (const Record &r : recs) {
            all_diag = all_diag && r.channel == Channel::diag;
        }
        check(all_diag && !recs.empty(), "channel=diag 过滤只返回诊断记录");
        check(res.parse_errors == 2, "parse_errors 计到 2 条（未知版本 + 损坏行）");
    }

    // 级别过滤
    {
        Filter f;
        f.any_level = false;
        f.levels = { Level::error };
        const std::vector<Record> recs = matched_records(query_file(log_path, f));
        bool all_err = true;
        for (const Record &r : recs) {
            all_err = all_err && r.level == Level::error;
        }
        check(all_err && !recs.empty(), "level=error 过滤生效");
    }

    // 文本过滤（大小写不敏感）
    {
        Filter f;
        f.text = "HELLO";
        const std::vector<Record> recs = matched_records(query_file(log_path, f));
        check(recs.size() == 1 && recs[0].event == "app.start", "文本过滤大小写不敏感");
    }

    // UTC 时间范围闭区间过滤。
    {
        Filter f;
        f.time_from = "2026-11-04T00:00:01.000Z";
        f.time_to = "2026-11-04T00:00:01.000Z";
        const std::vector<Record> recs = matched_records(query_file(log_path, f));
        check(recs.size() == 1 && recs[0].event == "diag.fail", "UTC 时间闭区间过滤");
    }

    // span_id 过滤
    {
        Filter f;
        f.span_ids = { "sp-9" };
        const std::vector<Record> recs = matched_records(query_file(log_path, f));
        check(recs.size() == 1 && recs[0].channel == Channel::diag, "span_id 过滤");
    }

    // 多值维度：同一维度 OR（§7.3），且是精确匹配不是子串。
    {
        Filter f;
        f.events = { "app.start", "diag.fail" };
        const std::vector<Record> recs = matched_records(query_file(log_path, f));
        check(recs.size() == 2, "events 多值 OR");

        Filter partial;
        partial.events = { "app" };
        check(query_file(log_path, partial).matched == 0, "events 是精确匹配，不是子串");

        Filter modules;
        modules.modules = { "engine.m2c" };
        check(query_file(log_path, modules).matched == 1, "modules 精确匹配");
    }

    // scan_facets：候选值来自数据、按命中数排序、本维度不被自己筛掉。
    {
        const Facets facets = scan_facets(dir, Filter{});
        bool has_app_start = false;
        std::uint64_t app_start_count = 0;
        for (const Facet &e : facets.events.values) {
            if (e.value == "app.start") {
                has_app_start = true;
                app_start_count = e.count;
            }
        }
        check(has_app_start, "facets 事件候选含 app.start");
        check(facets.parse_errors == 2, "facets 统计损坏行");

        // 本维度不被自己筛掉：已选 diag.fail 时，候选里仍然有 diag.fail（否则无法取消）。
        Filter only_diag;
        only_diag.events = { "diag.fail" };
        bool still_lists_self = false;
        for (const Facet &e : scan_facets(dir, only_diag).events.values) {
            still_lists_self = still_lists_self || (e.value == "diag.fail");
        }
        check(still_lists_self, "facets 在已选事件的情况下仍列出该值（可取消）");

        // 其余维度照常生效：按 channel 收窄后，非 diag 通道的 app.start 计数归零或消失。
        Filter diag_only;
        diag_only.any_channel = false;
        diag_only.channels = { Channel::diag };
        std::uint64_t diag_app_start = 0;
        for (const Facet &e : scan_facets(dir, diag_only).events.values) {
            if (e.value == "app.start") {
                diag_app_start = e.count;
            }
        }
        check(diag_app_start < app_start_count || diag_app_start == 0,
              "facets 其余维度照常生效：channel=diag 后 app.start 计数下降");

        const Facets capped = scan_facets(dir, Filter{}, 1);
        check(capped.events.values.size() == 1 && capped.events.dropped > 0,
              "facets cap_per_field 截断并记录 dropped");
    }

    // 不返回损坏行
    {
        Filter f;
        f.include_parse_errors = false;
        const QueryResult res = query_file(log_path, f);
        bool any_bad = false;
        for (const Record &r : res.records) {
            any_bad = any_bad || r.parse_error;
        }
        check(!any_bad, "include_parse_errors=false 时不返回异常记录");
        check(res.parse_errors == 2, "仍统计 parse_errors");
    }

    // 发现规则必须排除备份/相似前缀文件，避免误读人工副本。
    {
        write_file(session_dir + "/dva.log.bak", std::string(kV2Info) + "\n");
        write_file(session_dir + "/dva.logger", std::string(kV2Info) + "\n");
        write_file(session_dir + "/dva.log.tmp", std::string(kV2Info) + "\n");
    }

    // 发现+全部读取
    {
        const std::vector<std::string> files = discover_log_files(dir);
        check(files.size() == 1, "仅发现 dva.log，排除 .bak/.tmp/相似前缀");
        Filter f;
        const QueryResult res = query_all(dir, f);
        check(res.scanned >= 4, "query_all 扫描到全部行");
    }

    // 增量跟随：首次读全部，第二次读新增。游标跨下面两个块复用，
    // 所以声明在块外——否则第二块引用的是未声明的名字。
    Cursor cursor;
    Filter f;
    {
        const QueryResult first = query_follow(dir, f, &cursor);
        check(!first.records.empty(), "follow 首读有记录");
        // 重写时必须与首写**逐字节相同的首行**（含 \r\n）：游标按字节偏移续读，
        // 首行少一个字节就会从行中间接上，新增行自然"看不见"（审计 2026-11-05）。
        write_file(session_dir + "/dva.log",
                   std::string(kV2Info) + "\r\n" + kV2Diag + "\n" + kV1 + "\n" + kUnknownVersion
                           + "\n{ broken json\n\n"
                           + "{\"schema_version\":2,\"ts\":\"2026-11-04T00:00:09.000Z\","
                             "\"lvl\":\"warn\",\"channel\":\"log\",\"cat\":\"io\","
                             "\"event\":\"file.open.fail\",\"msg\":\"new line\"}\n");
        const QueryResult second = query_follow(dir, f, &cursor);
        check(second.records.size() == 1 && second.records[0].event == "file.open.fail",
              "follow 增量只返回新增行");
    }

    // 多文件游标：新发现的轮转文件读取一次，后续刷新不重扫已读文件。
    {
        write_file(session_dir + "/dva.log.1",
                   "{\"schema_version\":2,\"ts\":\"2026-11-04T00:00:10.000Z\","
                   "\"lvl\":\"info\",\"channel\":\"log\",\"cat\":\"io\","
                   "\"event\":\"rotation.new\",\"msg\":\"rotated\"}\n");
        const QueryResult rotated = query_follow(dir, f, &cursor);
        check(rotated.records.size() == 1 && rotated.records[0].event == "rotation.new",
              "follow 发现新增轮转文件");
        const QueryResult steady = query_follow(dir, f, &cursor);
        check(steady.records.empty(), "follow 不重复扫描已读轮转文件");
    }

    // 真正的 rename rotation：旧 dva.log 改名 .1，新 dva.log 应只返回 seq=3。
    {
        const std::string rotation_root = dir + "_rename";
        const std::string rotation_session = rotation_root + "/s-rename";
        std::error_code ec;
        std::filesystem::create_directories(rotation_session, ec);
        const std::string active = rotation_session + "/dva.log";
        write_file(active,
                   "{\"schema_version\":2,\"seq\":1,\"ts\":\"2026-11-04T00:00:00.000Z\","
                   "\"lvl\":\"info\",\"channel\":\"log\",\"cat\":\"app\","
                   "\"session\":\"s-rename\",\"event\":\"seq.one\",\"msg\":\"one\"}\n"
                   "{\"schema_version\":2,\"seq\":2,\"ts\":\"2026-11-04T00:00:01.000Z\","
                   "\"lvl\":\"info\",\"channel\":\"log\",\"cat\":\"app\","
                   "\"session\":\"s-rename\",\"event\":\"seq.two\",\"msg\":\"two\"}\n");
        Cursor rotation_cursor;
        Filter rf;
        const QueryResult initial = query_follow(rotation_root, rf, &rotation_cursor);
        check(initial.records.size() == 2, "rename rotation 初次读取两条记录");
        std::filesystem::rename(active, rotation_session + "/dva.log.1", ec);
        write_file(active,
                   "{\"schema_version\":2,\"seq\":3,\"ts\":\"2026-11-04T00:00:02.000Z\","
                   "\"lvl\":\"info\",\"channel\":\"log\",\"cat\":\"app\","
                   "\"session\":\"s-rename\",\"event\":\"seq.three\",\"msg\":\"three\"}\n");
        const QueryResult after_rotation = query_follow(rotation_root, rf, &rotation_cursor);
        check(after_rotation.records.size() == 1 && after_rotation.records[0].event == "seq.three",
              "rename rotation 按 seq 去重且读取新文件");
    }

    // scan_facets 的成本（LOG-VIEWER-REDESIGN §7.2）：固定 20 万行样本，量一次
    // 全量 pass 与 query_all 的比值。**不设门槛断言**——门槛是 1.5 倍，但这个数
    // 随机器波动，写进用例只会变成 flaky；这里如实打印，超了由人改设计（按需扫描）。
    {
        const std::string bench_dir = std::string(DVA_TEST_TMP_DIR) + "/dva_log_reader_bench";
        const std::string bench_session = bench_dir + "/bench-session";
        std::error_code ec;
        std::filesystem::remove_all(bench_dir, ec);
        std::filesystem::create_directories(bench_session, ec);
        const std::string bench_path = bench_session + "/dva.log";
        {
            std::ofstream out(bench_path, std::ios::binary | std::ios::trunc);
            for (int i = 0; i < 200000; ++i) {
                out << "{\"schema_version\":2,\"ts\":\"2026-11-04T00:00:00.000Z\",\"lvl\":\"info\","
                       "\"channel\":\"log\",\"cat\":\"io\",\"proc\":\"host\",\"pid\":1,\"tid\":-2,"
                       "\"session\":\"bench-session\",\"task\":\"t-"
                    << (i % 50) << "\",\"module\":\"m-" << (i % 20) << "\",\"event\":\"bench.e"
                    << (i % 300) << "\",\"msg\":\"bench line " << i << "\"}\n";
            }
        }
        Filter bench_filter;
        const auto t0 = std::chrono::steady_clock::now();
        const Facets bench_facets = scan_facets(bench_dir, bench_filter);
        const auto t1 = std::chrono::steady_clock::now();
        const QueryResult bench_query = query_all(bench_dir, bench_filter);
        const auto t2 = std::chrono::steady_clock::now();
        const double facets_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        const double query_ms = std::chrono::duration<double, std::milli>(t2 - t1).count();
        std::printf("[INFO] scan_facets 20 万行：%.1f ms；query_all：%.1f ms；比值 %.2f\n",
                    facets_ms, query_ms, query_ms > 0.0 ? facets_ms / query_ms : 0.0);
        check(bench_facets.scanned == 200000 && bench_query.matched == 200000,
              "facets 与 query_all 在 20 万行样本上扫描口径一致");
        check(bench_facets.events.dropped > 0 && bench_facets.events.values.size() == 200,
              "facets 300 个 distinct 事件按上限截到 200 并记 dropped");
        std::filesystem::remove_all(bench_dir, ec);
    }

    if (failures != 0) {
        std::printf("log_reader FAIL (%d)\n", failures);
        return 1;
    }
    std::printf("log_reader PASS\n");
    return 0;
}
