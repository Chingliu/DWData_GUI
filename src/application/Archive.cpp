// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 归档服务的文件系统实现（P5-S3-02 / S3-03，对应 §10.4、ADR-P5-B、F-06、F-07、SC-10）
//
// 三件事在这个文件里被刻意分开：
//   ① `plan_archive_path()` 只算路径、只做校验，**不碰文件系统**——所以 F-07 的
//      中文/空格/`..`/超长四种输入可以脱离磁盘断言；
//   ② `copy_chunked()` 只负责搬字节，块间检查取消；
//   ③ `archive()` 负责编排"幂等 → 拷贝 → 校验 → 台账"，并把三个状态分别带回。
//
// 合成一个函数的后果是"哪个环节失败"只能靠错误码猜，而 SC-10 要求
// `archive_state` 与 `ledger_state` **分别**可查。

#include "dva/application/Archive.h"

#include "dva/application/PathText.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace dva {
namespace application {
namespace {

/// 把 `\` 与 `/` **都**当分隔符切开。
///
/// 这不是"多此一举"：Linux 上 `\` 不是分隔符，`"..\\..\\evil.dxd"` 会被
/// `fs::path::filename()` 当成**一个普通文件名**（含反斜杠），于是"穿越检查通过"，
/// 而把同一个串交给 Windows 就变成两级上跳。跨平台代码里"按本平台规则切"
/// 是漏洞来源，所以这里对两种分隔符一视同仁。
std::vector<std::string> split_components(const std::string &path)
{
    std::vector<std::string> parts;
    std::string current;
    for (const char ch : path) {
        if (ch == '/' || ch == '\\') {
            if (!current.empty()) {
                parts.push_back(current);
                current.clear();
            }
            continue;
        }
        current.push_back(ch);
    }
    if (!current.empty()) {
        parts.push_back(current);
    }
    return parts;
}

/// `child` 的路径组件序列是否以 `parent` 开头（即 child 在 parent 之下或相等）。
bool is_below(const fs::path &child, const fs::path &parent)
{
    auto p = parent.begin();
    auto c = child.begin();
    for (; p != parent.end(); ++p, ++c) {
        if (c == child.end() || *c != *p) {
            return false;
        }
    }
    return true;
}

std::uint64_t size_of(const std::string &path)
{
    std::error_code ec;
    const std::uintmax_t n = fs::file_size(path_from_utf8(path), ec);
    if (ec) {
        return 0;
    }
    return static_cast<std::uint64_t>(n);
}

ArchiveOutcome fail_outcome(const char *code, const std::string &message)
{
    ArchiveOutcome out;
    out.archive_state = ArchiveState::kFailed;
    out.error_code = code;
    out.error_message = message;
    return out;
}

} // namespace

// ------------------------------------------------------------------ 路径规划

ArchivePathPlan plan_archive_path(const ArchiveConfig &cfg, std::uint32_t test_item_index,
                                  const std::string &source_path)
{
    ArchivePathPlan plan;

    if (cfg.root.empty()) {
        plan.error_code = "empty_root";
        plan.error_message = "归档根目录未配置，无法计算目标路径";
        return plan;
    }
    if (source_path.empty()) {
        plan.error_code = "empty_source";
        plan.error_message = "源文件路径为空，无法归档";
        return plan;
    }

    const std::vector<std::string> parts = split_components(source_path);
    if (parts.empty()) {
        plan.error_code = "invalid_basename";
        plan.error_message = "源文件路径没有文件名部分，无法归档";
        return plan;
    }

    const std::string &basename = parts.back();
    if (basename == "." || basename == "..") {
        plan.error_code = "invalid_basename";
        plan.error_message =
                "源文件路径的文件名部分是 `" + basename + "`，归档目标会指向目录而不是文件";
        return plan;
    }
    // `:` 在 Windows 上是盘符或 NTFS 数据流分隔符（`a.dxd:evil` 会写到备用数据流里，
    // 目录里看不到文件但字节确实写下去了）；NUL 会截断后续路径。
    if (basename.find(':') != std::string::npos || basename.find('\0') != std::string::npos) {
        plan.error_code = "invalid_basename";
        plan.error_message = "源文件名含非法字符（`:` 或 NUL），拒绝作为归档目标";
        return plan;
    }

    const std::string item_dir = "Item_" + std::to_string(test_item_index);
    const fs::path root = path_from_utf8(cfg.root).lexically_normal();
    // `item_dir` / `basename` 都是 UTF-8 文本（前者是 ASCII，后者来自源路径），
    // `operator/` 的重载接 `std::string` 时会走 ACP 解释，所以这里显式转。
    const fs::path target =
            (root / path_from_utf8(item_dir) / path_from_utf8(basename)).lexically_normal();

    // 穿越检查落在**拼出来的目标**上，而不是"源路径里有没有 `..`"：
    // `../data/x.dxd` 是完全合法的相对路径，一律拒绝会误伤正常用法。
    // 真正要防的是"算出来的目标跑到归档根外面去了"。
    if (!is_below(target, root)) {
        plan.error_code = "traversal";
        plan.error_message = "规范化后的归档目标不在归档根目录之下，拒绝穿越";
        return plan;
    }

    const std::string target_text = path_to_utf8(target);
    if (target_text.size() > cfg.max_path_chars) {
        // **不截断**：截断会让两个不同的文件映射到同一个目标，
        // 后一个静默覆盖前一个——那正是"以为归档了、其实只有一份"的来源。
        plan.error_code = "path_too_long";
        plan.error_message = "归档目标路径长度 " + std::to_string(target_text.size()) + " 超过上限 "
                + std::to_string(cfg.max_path_chars) + "，拒绝截断（截断会造成目标冲突）";
        return plan;
    }

    plan.ok = true;
    plan.target = target_text;
    plan.item_dir = item_dir;
    plan.basename = basename;
    return plan;
}

// ------------------------------------------------------------------ ArchiveService

ArchiveService::ArchiveService(const ArchiveConfig &cfg, ILedgerSink &ledger)
    : cfg_(cfg), ledger_(ledger)
{
}

void ArchiveService::set_content_hasher(ContentHasher hasher)
{
    hasher_ = std::move(hasher);
}

void ArchiveService::set_copy_fault_injector(CopyFaultInjector injector)
{
    injector_ = std::move(injector);
}

void ArchiveService::set_progress(std::function<void(std::uint64_t, std::uint64_t)> fn)
{
    progress_ = std::move(fn);
}

bool ArchiveService::copy_chunked(const std::string &source, const std::string &target,
                                  StopToken stop, std::string *err)
{
    // `path_from_utf8` 在非法 UTF-8 上返回空 path（DEV-025 的失败语义）。
    // 空 path 交给 `ifstream` / `fs::equivalent` 是未定义行为，所以先显式拒绝。
    const fs::path src_path = path_from_utf8(source);
    if (src_path.empty()) {
        *err = "invalid_source_path";
        return false;
    }
    std::ifstream in(src_path, std::ios::binary);
    if (!in) {
        *err = "open_source_failed";
        return false;
    }

    std::error_code ec;
    fs::path parent = path_from_utf8(target).parent_path();
    if (!parent.empty()) {
        fs::create_directories(parent, ec);
        // 建目录失败**不当场返回**：目标目录可能已经存在且可写（`ec` 在
        // "已存在"时也会被置位的老实现在某些平台上如此），真正的判据是
        // 下面能不能打开目标文件。
    }

    std::ofstream out(path_from_utf8(target), std::ios::binary | std::ios::trunc);
    if (!out) {
        *err = "open_target_failed";
        return false;
    }

    const std::uint64_t total = size_of(source);
    const std::size_t chunk =
            static_cast<std::size_t>(cfg_.chunk_bytes > 0 ? cfg_.chunk_bytes : 65536);
    std::vector<char> buffer(chunk);
    std::uint64_t copied = 0;

    for (;;) {
        // 取消点放在块边界上：一次 100 MB 的整块拷贝中间没有任何可中断的位置，
        // 用户点"取消"要等整块写完——这就是旧系统"取消按钮像没反应"的成因。
        if (stop.stop_requested()) {
            *err = "cancelled";
            out.close();
            std::error_code ignored;
            fs::remove(path_from_utf8(target), ignored); // 半截文件不得留在归档目录里
            return false;
        }
        in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize got = in.gcount();
        if (got <= 0) {
            break;
        }
        out.write(buffer.data(), got);
        if (!out) {
            *err = "write_failed";
            return false;
        }
        copied += static_cast<std::uint64_t>(got);
        if (progress_) {
            progress_(copied, total);
        }
    }

    if (in.bad()) {
        *err = "read_failed";
        return false;
    }
    out.flush();
    if (!out) {
        *err = "flush_failed";
        return false;
    }
    return true;
}

ArchiveOutcome ArchiveService::copy_and_record(const FileIdentity &identity,
                                               const std::string &source_path,
                                               std::uint32_t test_item_index, TestRunId run,
                                               const ArchivePathPlan &plan,
                                               std::optional<BatchId> batch, StopToken stop)
{
    ArchiveOutcome out;
    out.target_path = plan.target;
    out.bytes_expected = identity.key.size;

    bool verified = false;
    std::string last_error = "copy_failed";

    for (std::uint32_t attempt = 1; attempt <= cfg_.max_attempts; ++attempt) {
        out.attempts = attempt;

        if (stop.stop_requested()) {
            last_error = "cancelled";
            break;
        }

        std::string err;
        // 故障注入与真实拷贝走同一个"这次算失败"的落点：两个分支体相同，
        // 写成 `||` 而不是 if/else-if 两个 `failed = true`（tidy 的
        // bugprone-branch-clone 会把重复分支体当缺陷报出来，这里确实是重复）。
        // 短路语义与原写法一致：注入了就不再拷贝。
        const bool injected = injector_ && injector_(attempt, &err);
        bool failed = injected || !copy_chunked(source_path, plan.target, stop, &err);

        if (!failed) {
            out.bytes_actual = size_of(plan.target);
            if (out.bytes_actual == out.bytes_expected) {
                verified = true;
                break;
            }
            err = "size_mismatch";
            failed = true;
        }

        last_error = err;
        if (err == "cancelled") {
            break; // 取消不重试
        }
        notes_.push_back("copy attempt " + std::to_string(attempt) + " failed: " + err);

        if (attempt < cfg_.max_attempts) {
            const std::size_t index = static_cast<std::size_t>(attempt - 1);
            const std::uint32_t backoff =
                    index < cfg_.backoff_ms.size() ? cfg_.backoff_ms[index] : 0;
            if (backoff > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(backoff));
            }
        }
    }

    // ---- 副本必须"像源文件"：size（上面已比）+ mtime ----
    //
    // 顺序不能换：先让副本带上源的 mtime，再校验。校验放在 `verified` 之后、
    // 哈希之前——mtime 不一致时算哈希是白算，而它的失败原因比哈希更具体。
    if (verified && cfg_.preserve_mtime) {
        std::error_code ec_src;
        std::error_code ec_dst;
        const fs::file_time_type src_time =
                fs::last_write_time(path_from_utf8(source_path), ec_src);
        if (ec_src) {
            notes_.push_back("preserve_mtime_failed: 读不到源文件 mtime");
        } else {
            fs::last_write_time(path_from_utf8(plan.target), src_time, ec_dst);
            if (ec_dst) {
                notes_.push_back("preserve_mtime_failed: 目标文件系统不接受该 mtime");
            }
        }
    }
    if (verified && cfg_.verify_copy_meta) {
        // 两边都用 `fs::file_time_type` 直接比较：**不转 unix ns**。
        // 转一次就要处理 `file_time_type` 的纪元差异（C++17 未定义，libstdc++ 与
        // MSVC 不同），而这里比较的是同一台机器上的两个文件，同纪元天然可比。
        std::error_code ec_src;
        std::error_code ec_dst;
        const fs::file_time_type src_time =
                fs::last_write_time(path_from_utf8(source_path), ec_src);
        const fs::file_time_type dst_time =
                fs::last_write_time(path_from_utf8(plan.target), ec_dst);
        const bool meta_ok = !ec_src && !ec_dst && src_time == dst_time;
        if (!meta_ok) {
            // 这里**判失败**，不是降级：解析侧 T2 会用 T1 冻结的 mtime 比副本，
            // 放过去的结果是解析阶段报 `kChangedSinceAdmission`——一个把
            // "副本元数据没保住"伪装成"源文件在变"的错误，排查方向会完全跑偏。
            notes_.push_back("copy_meta_mismatch: 副本 size/mtime 与源不一致");
            out.archive_state = ArchiveState::kFailed;
            out.error_code = "copy_meta_mismatch";
            out.error_message = "归档副本的修改时间与源文件不一致，副本不能作为解析输入"
                                "（目标文件系统可能不支持该时间精度）";
            ArchiveRecord record;
            record.identity = identity;
            record.run = run;
            record.batch = batch;
            record.test_item_index = test_item_index;
            record.item_dir = plan.item_dir;
            record.archive_state = ArchiveState::kFailed;
            record.ledger_state = LedgerState::kCommitted;
            record.failure_code = "copy_meta_mismatch";
            record.bytes_written = out.bytes_actual;
            std::string ledger_err;
            out.ledger_state = ledger_.record(record, &ledger_err) ? LedgerState::kCommitted
                                                                   : LedgerState::kFailed;
            if (out.ledger_state == LedgerState::kFailed) {
                notes_.push_back("ledger record failed: " + ledger_err);
            }
            return out;
        }
    }

    // ---- 校验级别：先按身份判断，再看能不能算哈希 ----
    std::string verify_level = "weak";
    std::string archived_hash;
    if (verified && cfg_.verify_hash) {
        if (identity.has_content_hash() && hasher_) {
            archived_hash = hasher_(plan.target, identity.content.algo);
            if (archived_hash.empty()) {
                // 算不出来 ≠ 不一致。降级为 weak 并留诊断，不判失败——
                // 把"没算出哈希"当"内容不符"会让归档在网络盘上永远失败。
                notes_.push_back("archive_verify_weak: 哈希不可用，仅校验 size");
            } else if (archived_hash != identity.content.value) {
                notes_.push_back("archive hash mismatch: 归档内容与 T1 冻结身份不一致");
                out.archive_state = ArchiveState::kFailed;
                out.error_code = "hash_mismatch";
                out.error_message = "归档文件的内容哈希与解析时冻结的身份不一致"
                                    "（解析的与归档的不是同一份内容）";
                out.verify_level = "strong";
                out.archived_hash = archived_hash;
                // 内容不符也记一条：这个文件确实接入过，只是副本不可信。
                ArchiveRecord record;
                record.identity = identity;
                record.run = run;
                record.batch = batch;
                record.test_item_index = test_item_index;
                record.item_dir = plan.item_dir;
                record.archive_state = ArchiveState::kFailed;
                record.ledger_state = LedgerState::kCommitted;
                record.failure_code = "hash_mismatch";
                record.bytes_written = out.bytes_actual;
                record.archived_hash = archived_hash;
                record.verify_level = "strong";
                std::string ledger_err;
                out.ledger_state = ledger_.record(record, &ledger_err) ? LedgerState::kCommitted
                                                                       : LedgerState::kFailed;
                if (out.ledger_state == LedgerState::kFailed) {
                    notes_.push_back("ledger record failed: " + ledger_err);
                }
                return out;
            } else {
                verify_level = "strong";
            }
        } else if (identity.has_content_hash() && !hasher_) {
            notes_.push_back("archive_verify_weak: 未注入哈希函数，仅校验 size");
        } else {
            notes_.push_back("archive_verify_weak: identity 无内容哈希，仅校验 size");
        }
    }
    out.verify_level = verify_level;
    out.archived_hash = archived_hash;

    if (!verified) {
        out.archive_state = ArchiveState::kFailed;
        out.error_code = last_error;
        out.error_message = (last_error == "cancelled")
                ? "归档已取消"
                : ("归档拷贝连续 " + std::to_string(out.attempts)
                   + " 次失败，文件已进入待归档清单（分析结果不受影响）");
        // ★ SC-10 断言 ④：归档失败**也要写台账**（`ledger_state=kCommitted`），
        //   否则这个文件在"待归档清单"里查不到，重启后也无从判断它到底接入过没有。
        //   `archive_state=kFailed` 让下一次 `archive()` 不会把它当幂等命中跳过。
        ArchiveRecord record;
        record.identity = identity;
        record.run = run;
        record.batch = batch;
        record.test_item_index = test_item_index;
        record.item_dir = plan.item_dir;
        record.archive_state = ArchiveState::kFailed;
        record.ledger_state = LedgerState::kCommitted;
        record.failure_code = last_error;
        record.bytes_written = out.bytes_actual;
        record.verify_level = verify_level;
        std::string ledger_err;
        out.ledger_state = ledger_.record(record, &ledger_err) ? LedgerState::kCommitted
                                                               : LedgerState::kFailed;
        if (out.ledger_state == LedgerState::kFailed) {
            notes_.push_back("ledger record failed: " + ledger_err);
        }
        return out;
    }

    // ---- 拷贝成功：写台账 ----
    out.archive_state = ArchiveState::kVerified;
    out.bytes_actual = size_of(plan.target);

    ArchiveRecord record;
    record.identity = identity;
    record.run = run;
    record.batch = batch;
    record.test_item_index = test_item_index;
    record.item_dir = plan.item_dir;
    record.archive_state = ArchiveState::kVerified;
    record.ledger_state = LedgerState::kCommitted;
    record.bytes_written = out.bytes_actual;
    record.archived_hash = archived_hash;
    record.verify_level = verify_level;

    std::string ledger_err;
    if (ledger_.record(record, &ledger_err)) {
        out.ledger_state = LedgerState::kCommitted;
    } else {
        // 文件在、台账没写：**归档状态不因此降级**（ADR-P5-B：两个事实分开）。
        // 后果是重启后这个文件会被再归档一次（覆盖同一目标，不产生第二份副本）。
        out.ledger_state = LedgerState::kFailed;
        notes_.push_back("ledger record failed: " + ledger_err);
    }
    return out;
}

ArchiveOutcome ArchiveService::archive_common(const FileIdentity &identity,
                                              const std::string &source_path,
                                              std::uint32_t test_item_index, TestRunId run,
                                              std::optional<BatchId> batch, StopToken stop)
{
    notes_.clear();

    if (!cfg_.enabled) {
        ArchiveOutcome out;
        out.archive_state = ArchiveState::kNotRequired;
        out.ledger_state = LedgerState::kNotRequired;
        return out;
    }

    const ArchivePathPlan plan = plan_archive_path(cfg_, test_item_index, source_path);
    if (!plan.ok) {
        ArchiveOutcome out = fail_outcome(plan.error_code.c_str(), plan.error_message);
        out.bytes_expected = identity.key.size;
        // 路径非法时**不写台账**：这个文件根本没进入归档流程，写一条 `kFailed`
        // 会让"待归档清单"里出现永远无法重试的条目（同一个路径下次还是非法）。
        out.ledger_state = LedgerState::kNotRequired;
        return out;
    }

    // ---- 源已经在归档位置：**不复制**（DEV-026）----
    //
    // 历史文件导入的形态：旧系统的归档副本就躺在 `<root>/Item_N/` 下，重新登记时
    // 算出来的目标与源是**同一个文件**。照常走 `copy_chunked` 的后果不是"多一份副本"，
    // 而是：先 `ifstream` 开读、再 `ofstream(trunc)` 开写同一个文件 → 文件被截成 0
    // 字节 → 读到 0 字节 → `size_mismatch` 判失败。**原文件已经没了**。
    // 实测（2026-10-31，`archive_test` 的 `already_inside` 用例）：`size_after=0`。
    //
    // 判据用 `fs::equivalent` 而不是字符串比较：大小写、短名（8.3）、符号链接、
    // 不同写法指向同一文件（`C:\a\..\a\x`）都只有文件系统自己说了算。
    // 代价是两次 stat，相对于一次复制可以忽略。
    //
    // **必须与 `plan_archive_path`/`copy_chunked` 走同一种路径解释**：三处都经
    // `path_from_utf8`（DEV-025 的统一约定）。若这里单独用别的转换方式，
    // "源与目标是不是同一个文件"的判定就会和"实际打开哪个文件"不一致——
    // 那正是这条守卫要防的事故的翻版。
    {
        std::error_code eq_ec;
        const fs::path src_p = path_from_utf8(source_path);
        const fs::path tgt_p = path_from_utf8(plan.target);
        // 任一侧为空（非法 UTF-8）就不做判等：`fs::equivalent` 对空 path 是未定义行为。
        // 空 path 会在 `copy_chunked` 里被显式拒成 `invalid_source_path`。
        const bool same_file =
                !src_p.empty() && !tgt_p.empty() && fs::equivalent(src_p, tgt_p, eq_ec);
        if (!eq_ec && same_file) {
            ArchiveOutcome out;
            out.target_path = plan.target;
            out.bytes_expected = identity.key.size;
            out.bytes_actual = size_of(plan.target);
            out.already_archived = true;
            // 已经在对的位置：**不拷、不动**。只校验它还是不是冻结身份里的那个大小。
            if (out.bytes_actual != out.bytes_expected) {
                out.archive_state = ArchiveState::kFailed;
                out.error_code = "inplace_size_mismatch";
                out.error_message = "文件已在归档位置，但大小与冻结身份不一致（未做任何写入）";
                // 不写台账：这条路径**没有**动过文件系统，写一条 kFailed 会让
                // "待归档清单"里出现一条永远无法通过重试消掉的行（重试还是同一个文件）。
                out.ledger_state = LedgerState::kNotRequired;
                notes_.push_back("inplace_size_mismatch: 未复制、未改写");
                return out;
            }
            out.archive_state = ArchiveState::kVerified;
            out.verify_level = "weak"; // 没有复制，也就没有"副本 vs 源"的比对可做
            notes_.push_back("inplace_verified: 源已在归档位置，未复制");

            ArchiveRecord record;
            record.identity = identity;
            record.run = run;
            record.batch = batch;
            record.test_item_index = test_item_index;
            record.item_dir = plan.item_dir;
            record.archive_state = ArchiveState::kVerified;
            record.ledger_state = LedgerState::kCommitted;
            record.bytes_written = out.bytes_actual;
            record.verify_level = out.verify_level;
            std::string ledger_err;
            out.ledger_state = ledger_.record(record, &ledger_err) ? LedgerState::kCommitted
                                                                   : LedgerState::kFailed;
            if (out.ledger_state == LedgerState::kFailed) {
                notes_.push_back("ledger record failed: " + ledger_err);
            }
            return out;
        }
    }

    // ---- 幂等：已校验过就只确认，不再拷贝（F-06）----
    ArchiveRecord existing;
    if (ledger_.find(identity.key, &existing)
        && existing.archive_state == ArchiveState::kVerified) {
        ArchiveOutcome out;
        out.archive_state = ArchiveState::kVerified;
        out.ledger_state = existing.ledger_state;
        out.already_archived = true;
        out.verify_level = existing.verify_level;
        out.archived_hash = existing.archived_hash;
        out.bytes_actual = existing.bytes_written;
        out.bytes_expected = identity.key.size;
        // 用**记录里的** `item_dir`，不是本次算出来的：同一身份可能在不同项目下
        // 被再次归档，副本只有一份，位置以第一次归档为准。
        out.target_path = path_to_utf8(path_from_utf8(cfg_.root) / path_from_utf8(existing.item_dir)
                                       / path_from_utf8(plan.basename));
        return out;
    }

    return copy_and_record(identity, source_path, test_item_index, run, plan, batch, stop);
}

ArchiveOutcome ArchiveService::archive_source(const FileIdentity &identity,
                                              std::uint32_t test_item_index,
                                              std::optional<BatchId> batch, StopToken stop)
{
    // 源路径来自身份本身：`archive_source` 的调用方手里只有身份（解析还没发生）。
    // `run = 0` 表示"这次归档与哪次解析无关"——台账的幂等键是 L1，不是 run。
    return archive_common(identity, identity.key.canonical_path, test_item_index, 0, batch, stop);
}

ArchiveOutcome ArchiveService::archive(const ParsedRun &parsed, std::optional<BatchId> batch,
                                       StopToken stop)
{
    // 解析后的归档：只是把 `run` 与"解析实际读的那份路径"补上。
    // 注意 `source_path` 用 `parsed.source_path`（可能是归档副本本身——当流水线
    // 走"先复制后解析"时），而不是 `identity.key.canonical_path`（源文件）。
    // 两条路径在这里必须分开：身份回答"这是哪个文件"，source_path 回答"读的是哪份"。
    return archive_common(parsed.identity, parsed.source_path, parsed.test_item_index,
                          parsed.run_id, batch, stop);
}

void apply_archive_outcome(AnalysisResult *result, const ArchiveOutcome &outcome)
{
    if (result == nullptr) {
        return;
    }
    // 只有这一个赋值。`terminal_state` / `quality` / `persistence` 与归档无关：
    // 分析已经算完了，"文件有没有复制一份"不改变数值对不对。
    result->archive_state = outcome.archive_state;
}

} // namespace application
} // namespace dva
