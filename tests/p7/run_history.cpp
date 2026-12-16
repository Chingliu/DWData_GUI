// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// id 分配与 run 历史（P7-A3 判据 / T-STORE-030、T-STORE-033）
//
// ## 这条用例的靶子
//
// A3 的设计判据是三条，每条都对应一个"看起来能跑、其实错了"的实现：
//
//   ① **跨重启单调**：关库重开再取号，必须接着走。用应用层计数器（`next_run_id_ = 1`）
//      会回到 1，第二天写库直接撞主键。
//   ② **同一文件打开两次 = 两个 run**：`files` 一行、`runs` 两行，各自的通道互不干扰。
//      按文件名去重就会变成一行——那是旧系统"同名去重"的缺陷。
//   ③ **重启后 `find_meta` 逐字段相等**：包括每通道的 `axis_t0_s` 与 `fs`。
//      这两项最容易在映射时丢（非时间轴不该有 t0、转速通道不该有 fs）。
//
// ## DVA_MUTATION（改哪一行会红）
//
//   * `SqliteIdSource::next_run` 改成进程内计数器 → ① 红；
//   * `ensure_file` 的 `ON CONFLICT(identity_key)` 改成按路径去重 → ② 红；
//   * `to_channel` 里对 `rpm` 轴也写 `axis_t0_s` → 写库时撞 CHECK（③ 直接红在 commit）。

#include "adapters/sqlite_id_source.h"
#include "adapters/sqlite_recent_files.h"
#include "adapters/sqlite_run_history.h"
#include "adapters/test_item_context_store.h"
#include "daily_stats.h"

#include "dva/application/Identity.h"
#include "dva/domain/Channel.h"
#include "dva/store/Database.h"
#include "dva/store/Migration.h"
#include "dva/store/Schema.h"

#include "evidence.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#if defined(_WIN32)
#  include <process.h>
#else
#  include <sys/wait.h>
#  include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace dva;

namespace {

dva::test::Evidence evidence(DVA_TEST_ID);

int g_failures = 0;
int g_assertions = 0;

void check(bool condition, const char *what, const std::string &detail = std::string())
{
    evidence.add_assertions(1);
    ++g_assertions;
    if (!condition) {
        ++g_failures;
        if (detail.empty()) {
            std::fprintf(stderr, "FAIL: %s\n", what);
        } else {
            std::fprintf(stderr, "FAIL: %s（%s）\n", what, detail.c_str());
        }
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
                / ("dva_p7_runhist_" + std::to_string(static_cast<long long>(stamp)));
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

/// 造一个"打开过一次文件"的数据集：一条振动（uniform）、一条转速（rpm）、一条异步（stamped）。
application::ParsedRun make_parsed(application::TestRunId run_id, const std::string &path)
{
    application::ParsedRun parsed;
    parsed.run_id = run_id;
    parsed.source_path = path;
    parsed.test_item_index = 3;
    parsed.parse_ms = 42;
    parsed.peak_bytes = 184ULL * 1024 * 1024;

    parsed.identity.key.stable_source_id = "v1|" + path;
    parsed.identity.key.canonical_path = path;
    parsed.identity.key.size = 109ULL * 1024 * 1024;
    parsed.identity.key.mtime_unix_ns = 1'767'000'000'000'000'000;

    parsed.run.id = "session-" + std::to_string(run_id);
    parsed.run.source.path = path;
    parsed.run.source.size = parsed.identity.key.size;
    parsed.run.origin.relative_t0_s = 0.75;
    parsed.run.origin.epoch_known = false; // 官方不定义纪元（P3 恒 false）

    domain::Channel vibration;
    vibration.id = 0;
    vibration.name = "通道1";
    vibration.unit = "g";
    vibration.axis = domain::AxisSpec::make_uniform_time(domain::UniformTimeAxis{ 25600.0, 0.5 });
    vibration.sample_count = 7'680'000;
    vibration.quality = domain::ChannelQuality::ok;

    domain::Channel speed;
    speed.id = 3;
    speed.name = "通道4";
    speed.unit = "rpm";
    speed.axis.kind = domain::AxisSpec::Kind::rpm; // 转速通道：没有 fs、没有 t0
    speed.sample_count = 1567;
    speed.quality = domain::ChannelQuality::degraded;

    domain::Channel stamped;
    stamped.id = 5;
    stamped.name = "通道6";
    stamped.unit = "g";
    stamped.axis.kind = domain::AxisSpec::Kind::timestamped;
    stamped.axis.stamped.source = domain::TimestampedAxis::Source::native;
    stamped.axis.stamped.t0_s = 1.25;
    stamped.axis.stamped.t_last_s = 300.5;
    stamped.sample_count = 1000;
    stamped.quality = domain::ChannelQuality::unverified;

    parsed.run.channels = { vibration, speed, stamped };
    return parsed;
}

/// 子进程：分配一个 run 号并写进文件。
///
/// 为什么必须是**另一个进程**：设计判据是"重启后不撞号"，而进程内的静态计数器
/// 在"重开数据库"这种模拟重启下照样单调——只有真换进程才能把那个实现杀掉。
int child_alloc(const char *db_path, const char *out_path)
{
    store::StoreError err;
    auto db = store::Database::open(db_path, store::OpenMode::kReadWrite, defaults(), &err);
    if (!db) {
        return 2;
    }
    app::SqliteIdSource ids(*db);
    const application::TestRunId id = ids.next_run();
    std::FILE *f = std::fopen(out_path, "wb");
    if (f == nullptr) {
        return 3;
    }
    std::fprintf(f, "%llu", static_cast<unsigned long long>(id));
    std::fclose(f);
    return 0;
}

} // namespace

int main(int argc, char **argv)
{
    if (argc >= 4 && std::string(argv[1]) == "--alloc") {
        // **子进程不写证据**：全局 `Evidence` 在析构时会 `finish()`，于是每个子进程都会
        // 落一份 `assertions=0 / result=pass` 的 run.json；门禁"从新往旧找第一份可用证据"
        // 会先读到它，报 `assertions=0（恒真断言，等于没测）`。
        // 2026-11-02（A2.5-4 接门禁时）实测：`p7.run_history` 因此被判红，而用例本身全过。
        // 与 `tests/p5/dvres_store_test.cpp` / `scenario_s2_test.cpp` 的子进程同一条纪律。
        evidence.disable("子进程（--alloc）：只取号，不代表用例结论");
        return child_alloc(argv[2], argv[3]);
    }

    TempDir tmp;
    const std::string db_path = (tmp.path / "dva-results.db").string();
    const std::string source = (tmp.path / "Item_7.dxd").string();

    store::StoreError err;
    auto db = store::Database::open(db_path, store::OpenMode::kReadWrite, defaults(), &err);
    check(db != nullptr, "open: 建库");
    if (!db) {
        return 1;
    }
    check(store::migrate(*db, store::results_migrations(), &err).to_version
                  == store::results_schema_version(),
          "setup: 迁移");

    // ---- ① id 跨**进程**单调 ----------------------------------------------
    //
    // 三个子进程各取一个号，父进程读它们写下的数字。进程内计数器在第一个子进程里
    // 是 1、第二个还是 1——这条判据就是为它准备的。
    {
        const std::string exe = fs::absolute(fs::u8path(argv[0])).u8string();
        auto spawn_alloc = [&](int index) -> unsigned long long {
            const std::string out =
                    (tmp.path / ("alloc" + std::to_string(index) + ".txt")).u8string();
#if defined(_WIN32)
            const intptr_t rc = _spawnl(_P_WAIT, exe.c_str(), exe.c_str(), "--alloc",
                                        db_path.c_str(), out.c_str(), nullptr);
            if (rc != 0) {
                return 0;
            }
#else
            const pid_t pid = fork();
            if (pid == 0) {
                execl(exe.c_str(), exe.c_str(), "--alloc", db_path.c_str(), out.c_str(),
                      static_cast<char *>(nullptr));
                _exit(127);
            }
            int status = 0;
            if (pid < 0 || waitpid(pid, &status, 0) < 0 || !WIFEXITED(status)
                || WEXITSTATUS(status) != 0) {
                return 0;
            }
#endif
            std::FILE *f = std::fopen(out.c_str(), "rb");
            if (f == nullptr) {
                return 0;
            }
            unsigned long long value = 0;
            if (std::fscanf(f, "%llu", &value) != 1) {
                value = 0;
            }
            std::fclose(f);
            return value;
        };

        const unsigned long long a = spawn_alloc(1);
        const unsigned long long b = spawn_alloc(2);
        const unsigned long long c = spawn_alloc(3);
        check(a == 1, "id: 第一个进程应拿到 1");
        check(b == 2, "id: 第二个进程应拿到 2（进程内计数器会再给 1）");
        check(c == 3, "id: 第三个进程应拿到 3");

        // 同一进程内 result 序列独立计数。
        app::SqliteIdSource ids(*db);
        check(ids.next_result() == 1, "id: result 序列与 run 独立计数");
    }

    // ---- ② 同一文件两次打开 = 两个 run -------------------------------------
    app::SqliteRunHistory writer(*db);
    std::string rec_err;
    {
        auto parsed = make_parsed(10, source);
        const bool ok = writer.record(parsed, &rec_err);
        if (!ok) {
            std::fprintf(stderr, "  record detail: %s\n", rec_err.c_str());
        }
        check(ok, "record: 第一次登记应成功");

        auto second = make_parsed(11, source); // 同一路径、不同 run_id
        check(writer.record(second, &rec_err), "record: 第二次登记应成功");
        check(writer.size() == 2, "record: 应有 2 条 run（同一文件打开两次是两个 run）");
    }

    // ---- ③ find_meta 逐字段相等 -------------------------------------------
    {
        auto meta = writer.find_meta(10);
        check(meta.has_value(), "meta: 应能读回 run 10");
        if (meta) {
            check(meta->test_item_index == 3, "meta: test_item_index");
            check(same_bits(meta->relative_t0_s, 0.75), "meta: relative_t0_s");
            check(!meta->epoch_known && !meta->absolute_unix_ns.has_value(),
                  "meta: 纪元未知时不得有绝对时间");
            check(meta->parse_ms == 42, "meta: parse_ms");
            check(meta->channel_count == 3, "meta: channel_count");
            check(meta->channels.size() == 3, "meta: 三条通道都在");

            if (meta->channels.size() == 3) {
                const auto &vib = meta->channels[0];
                check(vib.id == 0 && vib.name == "通道1" && vib.unit == "g", "meta: 振动通道身份");
                check(same_bits(vib.sample_rate_hz, 25600.0), "meta: 振动通道 fs");
                check(vib.axis_kind == domain::AxisSpec::Kind::uniform_time, "meta: 振动轴 kind");
                check(vib.axis_t0_s.has_value() && same_bits(*vib.axis_t0_s, 0.5),
                      "meta: 振动通道 t0");

                const auto &spd = meta->channels[1];
                check(spd.id == 3 && spd.unit == "rpm", "meta: 转速通道身份");
                check(same_bits(spd.sample_rate_hz, 0.0),
                      "meta: 转速通道没有 fs（写 0，不凑假值）");
                check(!spd.axis_t0_s.has_value(), "meta: 转速通道没有 t0");
                check(spd.quality == domain::ChannelQuality::degraded, "meta: 转速通道质量");

                const auto &st = meta->channels[2];
                check(st.axis_kind == domain::AxisSpec::Kind::timestamped, "meta: 异步轴 kind");
                check(st.axis_t0_s.has_value() && same_bits(*st.axis_t0_s, 1.25),
                      "meta: 异步通道 t0 来自 stamped.t0_s");
            }
        }

        auto channel = writer.find_channel(10, 3);
        check(channel.has_value() && channel->name == "通道4", "find_channel: 单查通道");
    }

    // ---- ④ 重启后仍可读 ---------------------------------------------------
    {
        auto db3 = store::Database::open(db_path, store::OpenMode::kReadWrite, defaults(), &err);
        check(db3 != nullptr, "restart: 重开库");
        if (db3) {
            app::SqliteRunHistory reader(*db3);
            check(reader.size() == 2, "restart: 两条 run 都在");
            auto meta = reader.find_meta(11);
            check(meta.has_value(), "restart: 能读回 run 11");
            if (meta) {
                check(meta->channels.size() == 3, "restart: run 11 的通道独立且完整");
            }
        }
    }

    // ---- ⑤ 幂等：同一 run_id 再登记一次 ------------------------------------
    {
        auto parsed = make_parsed(10, source);
        check(writer.record(parsed, &rec_err), "idempotent: 重复登记应成功");
        check(writer.size() == 2, "idempotent: 不应多出一条 run");
        auto meta = writer.find_meta(10);
        check(meta && meta->channels.size() == 3, "idempotent: 通道也没有被重复写");
    }

    // ---- ⑥ `files.discovered_unix_ns` 必须是**纳秒**（2026-11-09） ----------
    //
    // 这一列以前写的是 `now_unix_ms()`：列名带 `_ns`、值是毫秒。后果不在时间列
    // 本身（"最近文件"的时间来自 `source_occurrences`），而在
    // `SqliteRecentFiles` 的第二条查询——它拿**纳秒**阈值比这一列，差 10⁶ 倍，
    // 于是 Q2 恒 0 行：文件名/大小只能从身份键反解，未终结的行一律显示"未知"。
    //
    // 判据必须走**真实写入路径**（`SqliteRunHistory::record`）：`tests/p7/recent_files`
    // 自己喂纳秒，所以它对这个错是全绿的——这正是"判据看的和证据写的不是同一件事"。
    {
        store::StoreError qerr;
        auto stmt = db->prepare("SELECT discovered_unix_ns FROM files WHERE identity_key = ?",
                                &qerr);
        check(stmt != nullptr, "unit: 能查 files 行");
        if (stmt != nullptr) {
            stmt->bind_text(1, make_parsed(10, source).identity.key.str());
            store::StoreError step_err;
            const bool has = stmt->step(&step_err);
            check(has, "unit: run 10 的 files 行在位");
            if (has) {
                const std::int64_t discovered = stmt->column_int64(0);
                // 2026 年的纳秒约 1.79e18、毫秒约 1.79e12。判据用"≥ 1e15"而不是
                // 精确值：它只回答"单位是纳秒吗"，不重复实现时钟。
                check(discovered >= 1000000000000000LL,
                      "unit: discovered_unix_ns 是纳秒（不是毫秒）",
                      std::to_string(discovered));
            }
        }

        // 端到端：`SqliteRecentFiles::recent()` 必须能按纳秒时间窗取到这一行，
        // 并且 `display_name` 来自 `files` 表（Q2 命中）而不是身份键反解。
        // 判据用"display_name 与 files 里写的一致"——反解得到的是 basename，
        // 两者在正常路径上相同，所以这里改成断言 `path` 非空且 `archive_state`
        // 不是 Unknown：Q2 没命中时 `has_file_row == false`，归档列只能是 Unknown。
        app::TestItemContextStore ctx_store(*db);
        application::TestItemContext ctx;
        ctx.snapshot.test_item_id = "unit_item";
        ctx.snapshot.legacy_index = 7;
        ctx.snapshot.name_snapshot = "时间单位用例项目";
        ctx.snapshot.catalog_version = 1;
        ctx.snapshot.config_digest = "fnv1a64:unit";
        ctx.snapshot.created_at_unix_ns = 1'767'000'000'000'000'000;
        std::string ctx_err;
        const std::string snap = ctx_store.persist_snapshot(ctx, &ctx_err);
        check(!snap.empty(), "unit: 快照写入", ctx_err);
        const auto session = ctx_store.begin_monitor_session(snap, "D:/share", &ctx_err);
        check(session.has_value(), "unit: 会话写入", ctx_err);
        application::OccurrenceDraft draft;
        draft.identity_key = make_parsed(10, source).identity.key.str();
        draft.test_item_snapshot_id = snap;
        draft.origin = application::SourceOrigin::kMonitor;
        draft.monitor_session_id = session;
        const auto occ = ctx_store.record_occurrence(draft, &ctx_err);
        check(occ.has_value(), "unit: 来源事件写入", ctx_err);
        if (occ.has_value()) {
            check(ctx_store.mark_occurrence(*occ, "parsed", "", &ctx_err), "unit: 标记已解析",
                  ctx_err);
        }

        app::SqliteRecentFiles recent(*db);
        std::string qcode;
        const std::int64_t midnight = app::local_midnight_unix_ns(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count());
        const std::vector<application::FileRow> rows = recent.recent(midnight, 10, &qcode);
        check(qcode.empty(), "unit: 查询无错误码", qcode);
        check(rows.size() == 1, "unit: 时间窗内取到 1 行", std::to_string(rows.size()));
        if (rows.size() == 1) {
            check(!rows[0].path.empty(), "unit: 行里有路径（Q2 命中 files 表）");
            check(rows[0].archive_state != application::FileArchiveState::kUnknown,
                  "unit: 归档状态不是未知（Q2 命中时才能推出来）");
        }
    }

    evidence.set_failures(g_failures);
    evidence.finish();

    std::printf("%s: %d 条断言，%d 条失败\n", g_failures == 0 ? "PASS" : "FAIL", g_assertions,
                g_failures);
    return g_failures == 0 ? 0 : 1;
}
