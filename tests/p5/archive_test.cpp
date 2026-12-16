// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 归档与台账（P5-S3-02，对应 P5 详细设计 §3.4 / §10.4 / ADR-P5-B）
//
// 覆盖 F-06（重复归档幂等：1 份副本 + 1 条台账）与 F-07（中文/空格/`..`/超长）。
//
// ## 这个文件里最重要的一条断言不是"拷贝成功"
//
// 是"拷贝失败时台账**仍然**写了一条、且 `archive_state` 与 `ledger_state` 分别可查"。
// 旧系统 `FormSourceData.cs:390-428` 的裸 `File.Copy` 没有 try/catch，异常逃出去
// 之后 `DataAnalyseFlag` 永远停在 `true`——磁盘满一次，整个监控空转。
// 所以 SC-10 的判据不是"归档失败被捕获了"，而是"失败之后系统仍然知道发生了什么"。
//
// ## 关于 `traversal` 分支
//
// `plan_archive_path()` 里的 `is_below()` 检查在当前规则下**不可达**：文件名部分
// 在它之前已经被限制成单个组件（`..` 被拒、两种分隔符都被切开），拼出来的目标
// 必然在归档根之下。保留它是为了将来若允许"按项目建二级子目录"时有一条兜底。
// **本文件不为它写用例**——写一个永远通过的断言等于把防御代码伪装成证据。
//
// DVA_MUTATION:
//   * 把 `Archive.cpp` 里幂等判据 `archive_state == kVerified` 改成 `true`
//     → "F-06 第二次归档不再拷贝"与"台账仍只有 1 条"变红；
//   * 把 `copy_and_record()` 失败分支里的 `ledger_.record(...)` 删掉
//     → "SC-10 ④ 归档失败仍写台账"变红；
//   * 把 `plan_archive_path()` 的 `path_too_long` 检查改成截断
//     → "F-07 超长显式报错"变红。

#include "dva/application/Archive.h"

#include "dva/application/PathText.h"

#include "evidence.h"
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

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

// ------------------------------------------------------------------ 临时目录

fs::path make_temp_root(const char *tag)
{
    static int counter = 0;
    std::error_code ec;
    const fs::path base = fs::temp_directory_path(ec);
    const fs::path dir =
            base / (std::string("dva_p5_archive_") + tag + "_" + std::to_string(++counter));
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

void write_file(const fs::path &path, const std::string &content)
{
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    // 用 `std::ofstream` 接 `fs::path`（C++17 起有该重载）而不是 `fopen` + 窄字节：
    // `fopen` 按 ACP 解释文件名，中文名会落到另一个名字上（DEV-025）。
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        std::printf("[FAIL] 无法创建测试文件 %s\n", dva::application::path_to_utf8(path).c_str());
        ++failures;
        return;
    }
    if (!content.empty()) {
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }
}

std::size_t count_files(const fs::path &root)
{
    std::error_code ec;
    std::size_t n = 0;
    if (!fs::exists(root, ec)) {
        return 0;
    }
    for (auto it = fs::recursive_directory_iterator(root, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) {
            break;
        }
        if (it->is_regular_file(ec)) {
            ++n;
        }
    }
    return n;
}

/// 造一个"已解析"的文件描述。真实解析在 S2 已覆盖，这里只要身份与路径。
ParsedRun make_parsed(const fs::path &source, std::int32_t item_index, TestRunId run)
{
    ParsedRun parsed;
    parsed.run_id = run;
    parsed.source_path = dva::application::path_to_utf8(source);
    // `ParsedRun::test_item_index` 是 `std::int32_t`，与这里的参数同型——
    // **不要**在这里加 uint32_t 转换：上一轮就是这么"修"出一处新的窄化的。
    parsed.test_item_index = item_index;
    parsed.identity.key.canonical_path = dva::application::path_to_utf8(source);
    parsed.identity.key.stable_source_id = source.filename().string();
    std::error_code ec;
    parsed.identity.key.size = fs::file_size(source, ec);
    if (ec) {
        parsed.identity.key.size = 0;
    }
    parsed.identity.key.mtime_unix_ns = 0;
    return parsed;
}

std::string repeat(char ch, std::size_t n)
{
    return std::string(n, ch);
}

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    // ================================================================ F-07 路径
    //
    // 全部是纯函数断言：不碰磁盘，所以"中文名能不能归档"与"这台机器的文件系统
    // 是否支持 UTF-8 文件名"两件事被分开——后者由下面的真实拷贝用例覆盖。
    {
        ArchiveConfig cfg;
        cfg.root = "/srv/archive";
        cfg.max_path_chars = 240;

        const ArchivePathPlan cn = plan_archive_path(cfg, 3, "/data/试验 数据/减速器 1.dxd");
        check(cn.ok, "F-07 中文名 + 空格：路径规划通过");
        // 用 `fs::path` 比较而不是字符串比较：Windows 上 `operator/` 插的是 `\`，
        // 拿字面量 `"/srv/archive/Item_3/…"` 去比会变成"测试在比分隔符风格"，
        // 与被测性质（中文名与目录层级是否正确）无关。
        check(fs::u8path(cn.target)
                      == (fs::u8path("/srv/archive") / fs::u8path("Item_3")
                          / fs::u8path("减速器 1.dxd")),
              "F-07 中文名 + 空格：目标路径层级正确（含 Item_3）");
        check(dva::application::path_to_utf8(fs::u8path(cn.target).filename()) == "减速器 1.dxd",
              "F-07 中文名逐字符保留（没有转义、没有截断）");
        check(dva::application::path_to_utf8(fs::u8path(cn.target).parent_path().filename())
                      == "Item_3",
              "F-07 父目录是 Item_3（归档根的直接子目录）");
        check(cn.item_dir == "Item_3", "F-07 项目目录来自解析时快照的索引");

        const ArchivePathPlan dots = plan_archive_path(cfg, 0, "/data/sub/..");
        check(!dots.ok && dots.error_code == "invalid_basename",
              "F-07 `..` 作文件名被拒（不能把目录当文件归档）");

        // Windows 分隔符在 Linux 上不是分隔符。若不统一切开，`evil.dxd` 会被当成
        // 一个含反斜杠的普通文件名，"穿越检查通过"而 Windows 上就是两级上跳。
        const ArchivePathPlan mixed = plan_archive_path(cfg, 1, "..\\..\\evil.dxd");
        check(mixed.ok, "F-07 反斜杠路径可解析");
        check(mixed.basename == "evil.dxd", "F-07 反斜杠被当作分隔符切开（末段是 evil.dxd）");
        check(fs::u8path(mixed.target)
                      == (fs::u8path("/srv/archive") / fs::u8path("Item_1")
                          / fs::u8path("evil.dxd")),
              "F-07 反斜杠路径不得把上跳带进归档目标");

        const ArchivePathPlan too_long = plan_archive_path(cfg, 0, "/data/" + repeat('a', 250));
        check(!too_long.ok && too_long.error_code == "path_too_long",
              "F-07 超长路径显式报错（path_too_long）");
        check(too_long.error_message.find("截断") != std::string::npos,
              "F-07 超长报错说明了「不截断」的原因");

        const ArchivePathPlan ads = plan_archive_path(cfg, 0, "/data/real.dxd:hidden");
        check(!ads.ok && ads.error_code == "invalid_basename",
              "F-07 文件名含 `:` 被拒（NTFS 数据流会写到看不见的地方）");

        const ArchivePathPlan empty = plan_archive_path(cfg, 0, "");
        check(!empty.ok && empty.error_code == "empty_source", "F-07 空路径被拒");
    }

    // ================================================================ F-06 幂等
    {
        const fs::path root = make_temp_root("idem");
        const fs::path archive_root = root / "archive";
        const fs::path source = root / "src" / "样本 数据.dxd";
        write_file(source, repeat('x', 4096));

        ArchiveConfig cfg;
        cfg.root = dva::application::path_to_utf8(archive_root);
        InMemoryLedgerSink ledger;
        ArchiveService service(cfg, ledger);

        ParsedRun parsed = make_parsed(source, 7, 42);

        const ArchiveOutcome first = service.archive(parsed);
        check(first.verified(), "F-06 第一次归档：archive_state == kVerified");
        check(first.ledger_state == LedgerState::kCommitted, "F-06 第一次归档：台账已写入");
        check(!first.already_archived, "F-06 第一次归档：不是幂等命中");
        check(fs::exists(dva::application::path_from_utf8(first.target_path)),
              "F-06 第一次归档：目标文件存在");
        check(count_files(archive_root) == 1, "F-06 第一次归档：归档目录里 1 个文件");
        check(first.bytes_actual == first.bytes_expected, "F-06 字节数与源一致");

        const ArchiveOutcome second = service.archive(parsed);
        const ArchiveOutcome third = service.archive(parsed);
        check(second.verified() && second.already_archived, "F-06 第二次归档：幂等命中");
        check(third.verified() && third.already_archived, "F-06 第三次归档：幂等命中");
        check(count_files(archive_root) == 1, "F-06 连续归档 3 次只有 1 份副本");
        check(ledger.size() == 1, "F-06 连续归档 3 次只有 1 条台账");
        check(second.target_path == first.target_path, "F-06 幂等命中的目标路径与首次一致");

        // 台账里那一行必须能被 find 到，且状态是 verified —— 否则重启后又会重拷。
        ArchiveRecord row;
        const bool found = ledger.find(parsed.identity.key, &row);
        check(found, "F-06 台账按 L1 键可查");
        check(row.archive_state == ArchiveState::kVerified
                      && row.ledger_state == LedgerState::kCommitted,
              "F-06 台账行：archive_state=kVerified 且 ledger_state=kCommitted");
        check(row.item_dir == "Item_7", "F-06 台账行记下项目目录快照");
        check(row.test_item_index == 7, "F-06 台账行记下项目索引快照");
        check(row.bytes_written == 4096, "F-06 台账行记下字节数");
        check(row.verify_level == "weak", "F-06 无内容哈希时 verify_level 降级为 weak（如实记录）");

        std::error_code ec;
        fs::remove_all(root, ec);
    }

    // ============================================ 先归档后解析（archive_source）
    //
    // 顺序变了：归档的输入从 `ParsedRun` 变成 `FileIdentity`。这条路径的靶子有
    // 三个，缺一个就会变成"看起来能跑、解析时才炸"：
    //   ① 输入是身份（解析还没发生）时也能归档 —— 否则"先复制"无从谈起；
    //   ② 副本必须保持源的 **mtime** —— 解析侧 T2 拿 T1 冻结的 size+mtime 比对，
    //      副本 mtime 变成"现在"就会报 `kChangedSinceAdmission`（假故障）；
    //   ③ 两条入口（archive_source / archive）共用同一个台账键 —— 否则先复制
    //      一次、解析后又复制一次，现场会看到两份副本。
    {
        const fs::path root = make_temp_root("source_first");
        const fs::path archive_root = root / "archive";
        const fs::path source_dir = root / "share";
        // **必须用 `u8path`**：本工程 MSVC 带 `/utf-8`，窄字符串字面量是 UTF-8 字节，
        // 而 `fs::path(const char*)` 在 Windows 上按 **ACP（GBK）** 解释它。
        // 某些中文字节序列在 GBK 下非法，转换失败时 CRT 走 `__fastfail`——
        // 实测 `root / "先复制 再解析.dxd"` 直接以 0xC0000409 结束进程（不是抛异常，
        // 也来不及打日志）。`u8path` 显式声明"这是 UTF-8"，绕开 ACP 猜测。
        // 用中文名而不是 ASCII 名是有意的：归档副本就是解析输入，这条路径必须
        // 在中文文件名下也成立（现场文件名形如 `B790-XXX-耐久性试验_….dxd`）。
        const fs::path source = source_dir / fs::u8path("先复制 再解析.dxd");
        write_file(source, repeat('s', 8192));

        // 把源文件的 mtime 钉到一个明显是"过去"的值：不钉的话"副本 mtime == 源 mtime"
        // 可能因为两次取时间落在同一个 tick 而**偶然**成立，那条断言就永远不会红。
        std::error_code ec_time;
        const fs::file_time_type pinned = fs::file_time_type::clock::now() - std::chrono::hours(7);
        fs::last_write_time(source, pinned, ec_time);
        check(!ec_time, "先归档：测试能把源文件 mtime 钉到固定值");

        ArchiveConfig cfg;
        cfg.root = dva::application::path_to_utf8(archive_root);
        InMemoryLedgerSink ledger;
        ArchiveService service(cfg, ledger);

        // 注意：**没有** ParsedRun。身份直接从文件系统元数据派生——这正是
        // "解析还没发生"的形态。
        FileIdentity identity;
        identity.key = make_discovery_key("share", dva::application::path_to_utf8(source),
                                          fs::file_size(source),
                                          std::int64_t{ 1'700'000'000'000'000'000 });
        identity.frozen_at_unix_ns = 1;

        const ArchiveOutcome first = service.archive_source(identity, 5);
        check(first.verified(), "先归档：未解析的文件也能归档（archive_state=kVerified）");
        check(first.ledger_state == LedgerState::kCommitted, "先归档：台账已写入");
        check(fs::exists(dva::application::path_from_utf8(first.target_path)), "先归档：副本存在");
        check(dva::application::path_to_utf8(
                      dva::application::path_from_utf8(first.target_path).parent_path().filename())
                      == "Item_5",
              "先归档：落到 Item_5（项目快照来自参数，不来自 UI）");
        check(fs::file_size(dva::application::path_from_utf8(first.target_path))
                      == fs::file_size(source),
              "先归档：副本字节数与源一致");

        // ② 这条是"副本能不能当解析输入"的唯一判据。
        std::error_code ec_src;
        std::error_code ec_dst;
        const fs::file_time_type t_src = fs::last_write_time(source, ec_src);
        const fs::file_time_type t_dst =
                fs::last_write_time(dva::application::path_from_utf8(first.target_path), ec_dst);
        check(!ec_src && !ec_dst && t_src == t_dst,
              "先归档：副本 mtime 与源逐值相等（否则解析侧 T2 会误判为文件已变化）");

        ArchiveRecord row;
        check(ledger.find(identity.key, &row), "先归档：台账按 L1 键可查");
        check(row.run == 0, "先归档：台账 run 记 0（这次归档与解析无关）");
        check(row.archive_state == ArchiveState::kVerified, "先归档：台账 archive_state=kVerified");

        const ArchiveOutcome second = service.archive_source(identity, 5);
        check(second.verified() && second.already_archived, "先归档：第二次是幂等命中");
        check(count_files(archive_root) == 1, "先归档：连续两次只有 1 份副本");

        // ③ 解析完成后再走老入口：同一身份 → 必须命中同一条台账，不重拷。
        ParsedRun parsed;
        parsed.run_id = 99;
        parsed.source_path = first.target_path; // 解析读的是副本
        parsed.test_item_index = 5;
        parsed.identity = identity;
        const ArchiveOutcome after_parse = service.archive(parsed);
        check(after_parse.verified() && after_parse.already_archived,
              "先归档后解析：解析后的归档命中同一台账（不产生第二份副本）");
        check(after_parse.target_path == first.target_path, "两条入口指向同一个副本");
        check(count_files(archive_root) == 1, "两条入口合起来仍然只有 1 份副本");

        std::error_code ec;
        fs::remove_all(root, ec);
    }

    // ---- 负向：不保留 mtime 时，副本与源不一致必须**当场**失败 ----
    //
    // 不写这条，`copy_meta_mismatch` 就是一条永远不会被触发的分支——而它正是
    // "把问题停在归档阶段、不让它伪装成解析阶段的文件变化"的唯一出口。
    {
        const fs::path root = make_temp_root("meta_mismatch");
        const fs::path archive_root = root / "archive";
        const fs::path source = root / "src" / "meta.dxd";
        write_file(source, repeat('m', 2048));

        std::error_code ec_time;
        fs::last_write_time(source, fs::file_time_type::clock::now() - std::chrono::hours(3),
                            ec_time);

        ArchiveConfig cfg;
        cfg.root = dva::application::path_to_utf8(archive_root);
        cfg.preserve_mtime = false; // 唯一的变异点
        InMemoryLedgerSink ledger;
        ArchiveService service(cfg, ledger);

        FileIdentity identity;
        identity.key = make_discovery_key("vol", dva::application::path_to_utf8(source),
                                          fs::file_size(source), 1);

        const ArchiveOutcome out = service.archive_source(identity, 0);
        check(!out.verified(), "副本元数据不一致：归档判失败（不放行）");
        check(out.error_code == "copy_meta_mismatch",
              "副本元数据不一致：error_code 是 copy_meta_mismatch");

        ArchiveRecord row;
        check(ledger.find(identity.key, &row), "副本元数据不一致：台账仍写一条（可查、可重试）");
        check(row.archive_state == ArchiveState::kFailed, "副本元数据不一致：台账记 kFailed");

        std::error_code ec;
        fs::remove_all(root, ec);
    }

    // ================================================ 分块拷贝：进度 + 取消 + 无残片
    {
        const fs::path root = make_temp_root("cancel");
        const fs::path archive_root = root / "archive";
        const fs::path source = root / "src" / "big.dxd";
        write_file(source, repeat('y', std::uint64_t{ 64 } * 1024));

        ArchiveConfig cfg;
        cfg.root = dva::application::path_to_utf8(archive_root);
        cfg.chunk_bytes = std::uint64_t{ 8 } * 1024; // 8 块，保证取消点不止一个
        InMemoryLedgerSink ledger;
        ArchiveService service(cfg, ledger);

        ParsedRun parsed = make_parsed(source, 0, 1);

        int progress_calls = 0;
        StopSource stop;
        service.set_progress([&](std::uint64_t copied, std::uint64_t total) {
            ++progress_calls;
            check(total == std::uint64_t{ 64 } * 1024 || copied <= total,
                  "分块拷贝：进度不超过总量");
            if (copied >= std::uint64_t{ 16 } * 1024) {
                stop.request_stop(); // 第二块之后取消
            }
        });

        const ArchiveOutcome cancelled = service.archive(parsed, std::nullopt, stop.token());
        check(progress_calls > 0, "分块拷贝：进度回调被调用（不是一次性整块）");
        check(!cancelled.verified(), "取消后归档不算成功");
        check(cancelled.error_code == "cancelled", "取消的 error_code 是 cancelled");
        check(count_files(archive_root) == 0, "取消后半截文件被清掉（归档目录为空）");

        std::error_code ec;
        fs::remove_all(root, ec);
    }

    // ================================================================ 重试
    {
        const fs::path root = make_temp_root("retry");
        const fs::path archive_root = root / "archive";
        const fs::path source = root / "src" / "retry.dxd";
        write_file(source, repeat('z', 1024));

        ArchiveConfig cfg;
        cfg.root = dva::application::path_to_utf8(archive_root);
        cfg.max_attempts = 3;
        cfg.backoff_ms = { 0, 0, 0 }; // 测试不等 200/800/3200 ms；生产默认值仍是设计值
        InMemoryLedgerSink ledger;
        ArchiveService service(cfg, ledger);

        service.set_copy_fault_injector([](std::uint32_t attempt, std::string *err) {
            if (attempt <= 2) {
                *err = "injected_failure";
                return true;
            }
            return false;
        });

        ParsedRun parsed = make_parsed(source, 2, 9);
        const ArchiveOutcome out = service.archive(parsed);
        check(out.verified(), "重试：前两次失败、第三次成功 → kVerified");
        check(out.attempts == 3, "重试：attempts == 3（确实重试了两次）");
        std::size_t copy_notes = 0;
        for (const std::string &note : service.notes()) {
            if (note.find("copy attempt") != std::string::npos) {
                ++copy_notes;
            }
        }
        // 只数拷贝失败那两条：`notes()` 里同时还有 `archive_verify_weak`
        // （身份没有内容哈希时的降级说明），把总数当判据会随无关改动变红。
        check(copy_notes == 2, "重试：两条拷贝失败诊断被记下（不是静默吞掉）");
        check(count_files(archive_root) == 1, "重试：最终只有 1 份副本");

        std::error_code ec;
        fs::remove_all(root, ec);
    }

    // ============================================== SC-10 ④：失败也要写台账
    {
        const fs::path root = make_temp_root("fail");
        const fs::path archive_root = root / "archive";
        const fs::path source = root / "src" / "fail.dxd";
        write_file(source, repeat('w', 2048));

        ArchiveConfig cfg;
        cfg.root = dva::application::path_to_utf8(archive_root);
        cfg.max_attempts = 3;
        cfg.backoff_ms = { 0, 0, 0 };
        InMemoryLedgerSink ledger;
        ArchiveService service(cfg, ledger);

        service.set_copy_fault_injector([](std::uint32_t, std::string *err) {
            *err = "no_space_left";
            return true;
        });

        ParsedRun parsed = make_parsed(source, 4, 11);
        const ArchiveOutcome failed = service.archive(parsed);

        check(!failed.verified(), "SC-10 拷贝全失败 → archive_state == kFailed");
        check(failed.error_code == "no_space_left", "SC-10 失败原因如实带回");
        check(failed.attempts == 3, "SC-10 重试 3 次后放弃（不是一次就认输）");
        check(failed.ledger_state == LedgerState::kCommitted,
              "SC-10 ④ 归档失败**仍然**写了台账（ledger_state=kCommitted）");
        check(count_files(archive_root) == 0, "SC-10 失败时归档目录里没有文件");

        ArchiveRecord row;
        const bool found = ledger.find(parsed.identity.key, &row);
        check(found, "SC-10 ④ 台账里查得到这条失败记录（不是「整条不写」）");
        check(row.archive_state == ArchiveState::kFailed, "SC-10 台账行 archive_state=kFailed");
        check(row.failure_code == "no_space_left", "SC-10 台账行记下稳定失败码");
        check(row.ledger_state == LedgerState::kCommitted,
              "SC-10 两个状态分离可查：archive_state=kFailed / ledger_state=kCommitted");

        // ---- 重试成功必须能把台账从 kFailed 升级（否则"待归档清单"永远排不空）----
        service.set_copy_fault_injector(ArchiveService::CopyFaultInjector{});
        const ArchiveOutcome retried = service.archive(parsed);
        check(retried.verified(), "SC-10 ⑤ 去掉故障后重试成功");
        check(!retried.already_archived, "SC-10 ⑤ 失败记录不会被当成幂等命中（否则永远不重试）");
        check(count_files(archive_root) == 1, "SC-10 ⑤ 重试只产生 1 份副本（覆盖同一目标）");

        ArchiveRecord upgraded;
        ledger.find(parsed.identity.key, &upgraded);
        check(upgraded.archive_state == ArchiveState::kVerified,
              "SC-10 ⑤ 台账行升级为 kVerified（kFailed → kVerified 允许，kVerified 不可降级）");
        check(ledger.size() == 1, "SC-10 ⑤ 升级不产生第二条台账");

        std::error_code ec;
        fs::remove_all(root, ec);
    }

    // ================================== 另一个方向：拷贝成功但台账写不进去
    {
        const fs::path root = make_temp_root("ledgerfail");
        const fs::path archive_root = root / "archive";
        const fs::path source = root / "src" / "ok.dxd";
        write_file(source, repeat('v', 512));

        ArchiveConfig cfg;
        cfg.root = dva::application::path_to_utf8(archive_root);
        InMemoryLedgerSink ledger;
        ArchiveService service(cfg, ledger);

        ParsedRun parsed = make_parsed(source, 0, 12);
        ledger.fail_next_record(1);

        const ArchiveOutcome out = service.archive(parsed);
        check(out.verified(), "台账失败不把归档状态拖下水（archive_state 仍是 kVerified）");
        check(out.ledger_state == LedgerState::kFailed, "台账写失败如实回报 ledger_state=kFailed");
        check(count_files(archive_root) == 1, "文件确实落盘了");
        ArchiveRecord row;
        check(!ledger.find(parsed.identity.key, &row), "台账里没有这一行（不是「写了但状态错」）");

        std::error_code ec;
        fs::remove_all(root, ec);
    }

    // ================================================== 哈希校验（strong / mismatch）
    {
        const fs::path root = make_temp_root("hash");
        const fs::path archive_root = root / "archive";
        const fs::path source = root / "src" / "hash.dxd";
        write_file(source, repeat('h', 300));

        ArchiveConfig cfg;
        cfg.root = dva::application::path_to_utf8(archive_root);
        cfg.verify_hash = true;
        InMemoryLedgerSink ledger;
        ArchiveService service(cfg, ledger);

        ParsedRun parsed = make_parsed(source, 0, 13);
        parsed.identity.content.state = FingerprintState::kOk;
        parsed.identity.content.algo = "fnv1a64";
        parsed.identity.content.value = "match-me";
        parsed.identity.content.scope = "full";

        service.set_content_hasher([](const std::string &, const std::string &algo) {
            return algo == "fnv1a64" ? std::string("match-me") : std::string();
        });

        const ArchiveOutcome strong = service.archive(parsed);
        check(strong.verified(), "哈希一致 → kVerified");
        check(strong.verify_level == "strong", "哈希一致 → verify_level == strong");

        std::error_code ec;
        fs::remove_all(root, ec);
    }

    {
        const fs::path root = make_temp_root("hashbad");
        const fs::path archive_root = root / "archive";
        const fs::path source = root / "src" / "hashbad.dxd";
        write_file(source, repeat('q', 300));

        ArchiveConfig cfg;
        cfg.root = dva::application::path_to_utf8(archive_root);
        cfg.verify_hash = true;
        InMemoryLedgerSink ledger;
        ArchiveService service(cfg, ledger);

        ParsedRun parsed = make_parsed(source, 0, 14);
        parsed.identity.content.state = FingerprintState::kOk;
        parsed.identity.content.algo = "fnv1a64";
        parsed.identity.content.value = "expected";
        service.set_content_hasher([](const std::string &, const std::string &) {
            return std::string("different"); // 归档后的内容与冻结身份不一致
        });

        const ArchiveOutcome out = service.archive(parsed);
        check(!out.verified(), "哈希不一致 → kFailed（不是「照收」）");
        check(out.error_code == "hash_mismatch", "哈希不一致的 error_code 是 hash_mismatch");
        check(out.ledger_state == LedgerState::kCommitted, "哈希不一致也记台账（这个文件接入过）");

        std::error_code ec;
        fs::remove_all(root, ec);
    }

    // ============================== 源文件已在归档目录里（历史文件导入形态）
    //
    // 旧系统的历史文件就躺在 `<root>/Item_N/` 下面。重新登记它们时若照常走
    // "复制到 `<root>/Item_N/<name>`"，源与目标是**同一个文件**——`copy_chunked`
    // 先开读、再以 trunc 开写同一个文件。实测（2026-10-31，加守卫之前）：
    // `size_after=0`，即**原文件被截成 0 字节**，然后才报 `size_mismatch`。
    // 所以这条用例的核心断言不是"归档成功"，而是"文件一个字节都没少"。
    {
        const fs::path root = make_temp_root("already_inside");
        const fs::path archive_root = root / "archive";
        const fs::path source = archive_root / "Item_2" / "history.dxd";
        write_file(source, repeat('h', 4096));

        ArchiveConfig cfg;
        cfg.root = dva::application::path_to_utf8(archive_root);
        InMemoryLedgerSink ledger;
        ArchiveService service(cfg, ledger);

        FileIdentity identity;
        identity.key = make_discovery_key("vol", dva::application::path_to_utf8(source), 4096, 1);

        const ArchiveOutcome out = service.archive_source(identity, 2);
        check(out.verified(), "源已在归档位置：直接判 kVerified（不再复制）");
        check(out.already_archived, "源已在归档位置：标记 already_archived");
        check(fs::file_size(source) == 4096,
              "源已在归档位置：**原文件字节数不变**（不是被截成 0）");
        check(count_files(archive_root) == 1, "源已在归档位置：没有产生第二份副本");

        ArchiveRecord row;
        check(ledger.find(identity.key, &row) && row.archive_state == ArchiveState::kVerified,
              "源已在归档位置：台账记 kVerified（下次直接幂等命中）");

        // 再登记一次：仍然不能动文件。
        const ArchiveOutcome again = service.archive_source(identity, 2);
        check(again.verified() && fs::file_size(source) == 4096,
              "源已在归档位置：重复登记仍然不动文件");

        std::error_code ec;
        fs::remove_all(root, ec);
    }

    // =============================================== 未启用 / 归档根为空
    {
        ArchiveConfig cfg;
        cfg.enabled = false;
        InMemoryLedgerSink ledger;
        ArchiveService service(cfg, ledger);

        const fs::path root = make_temp_root("disabled");
        const fs::path source = root / "src" / "d.dxd";
        write_file(source, "x");
        ParsedRun parsed = make_parsed(source, 0, 15);

        const ArchiveOutcome out = service.archive(parsed);
        check(out.archive_state == ArchiveState::kNotRequired
                      && out.ledger_state == LedgerState::kNotRequired,
              "未启用归档 → 两个状态都是 kNotRequired");
        check(ledger.size() == 0, "未启用归档不写台账");

        std::error_code ec;
        fs::remove_all(root, ec);
    }

    {
        ArchiveConfig cfg; // root 为空
        InMemoryLedgerSink ledger;
        ArchiveService service(cfg, ledger);
        const fs::path root = make_temp_root("noroot");
        const fs::path source = root / "src" / "d.dxd";
        write_file(source, "x");
        ParsedRun parsed = make_parsed(source, 0, 16);

        const ArchiveOutcome out = service.archive(parsed);
        check(!out.verified() && out.error_code == "empty_root",
              "归档根为空 → 显式失败（empty_root），不是写到当前目录");

        std::error_code ec;
        fs::remove_all(root, ec);
    }

    evidence.set_failures(failures);
    if (failures == 0) {
        std::printf("\nP5_ARCHIVE_PASSED\n");
        return 0;
    }
    std::printf("\nP5_ARCHIVE_FAILED: %d\n", failures);
    return 1;
}
