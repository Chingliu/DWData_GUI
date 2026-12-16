// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `IFileQuery` 的契约测试（S2-I1/I2，判据 A1 + A3）
//
// 对应 `docs/design/P9-T-UI-014-CONTRACT.md` 的 CQ-01…CQ-12。**不碰真实文件系统**：
// 端口契约与"文件系统能不能读"是两件事，混在一起会让失败原因不可分辨。
//
// 输出：`p9.file_query: PASS` / `FAIL: <n> 项`

#include "adapters/file_query.h"

#include "dva/application/ports/FileQuery.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

void check(bool ok, const char *what, const std::string &detail = std::string())
{
    if (!ok) {
        ++g_failures;
        std::printf("  [FAIL] %s%s%s\n", what, detail.empty() ? "" : " — ", detail.c_str());
    } else {
        std::printf("  [ok]   %s\n", what);
    }
}

dva::application::FileRow make_row(const char *name, std::int64_t ts, int project,
                                   dva::application::FileParseState state)
{
    dva::application::FileRow r;
    r.id = std::string(name) + "|" + std::to_string(ts);
    r.display_name = name;
    r.path = std::string("/data/") + name;
    r.test_item_index = project;
    r.parse_state = state;
    r.archive_state = dva::application::FileArchiveState::kNotArchived;
    r.discovered_at_unix_ns = ts;
    r.bytes = 1024;
    return r;
}

} // namespace

int main()
{
    using namespace dva::application;

    // ---------------------------------------------------------------- CQ-01 空库
    {
        dva::app::FileQueryAdapter q;
        const FileQueryPage p = q.list(FileFilter{}, FileSortKey::kDiscoveredAtDesc, "", 50);
        check(p.rows.empty() && p.error.kind == FileQueryError::Kind::kNone,
              "CQ-01 空库：空行 + 无错误");
        check(p.total == 0 && p.total_exact, "CQ-01 total=0 且精确");
        check(p.scope == QueryScope::kSession, "CQ-11 scope 如实标 kSession（S2 只有会话域）");
    }

    // ---------------------------------------------------------------- CQ-02/03 错误不是空列表
    {
        dva::app::FileQueryAdapter q;
        FileQueryError e;
        e.kind = FileQueryError::Kind::kDirUnreachable;
        e.code = "directory_unreadable";
        q.set_error(e);
        const FileQueryPage p = q.list(FileFilter{}, FileSortKey::kDiscoveredAtDesc, "", 50);
        check(p.error.kind == FileQueryError::Kind::kDirUnreachable,
              "CQ-02 目录不可达：填 error，不是空列表", p.error.code);
        check(p.rows.empty(), "CQ-02 此时 rows 为空（但调用方据 error 区分）");

        FileQueryError e2;
        e2.kind = FileQueryError::Kind::kIndexMissing;
        q.set_error(e2);
        check(q.list(FileFilter{}, FileSortKey::kDiscoveredAtDesc, "", 50).error.kind
                      == FileQueryError::Kind::kIndexMissing,
              "CQ-03 索引未建：kIndexMissing");

        q.clear_error();
        check(q.list(FileFilter{}, FileSortKey::kDiscoveredAtDesc, "", 50).error.kind
                      == FileQueryError::Kind::kNone,
              "CQ-03b 清掉错误后恢复正常");
    }

    // ---------------------------------------------------------------- 造 5 行
    dva::app::FileQueryAdapter q;
    q.upsert(make_row("a.dxd", 100, 0, FileParseState::kParsed));
    q.upsert(make_row("b.dxd", 200, 0, FileParseState::kFailed));
    q.upsert(make_row("c.dxd", 300, 1, FileParseState::kParsed));
    q.upsert(make_row("d.dxd", 400, 1, FileParseState::kPending));
    q.upsert(make_row("e.dxd", 500, 2, FileParseState::kParsed));
    check(q.size() == 5, "五行入库", std::to_string(q.size()));

    // ---------------------------------------------------------------- CQ-04 过滤
    {
        FileFilter f;
        f.test_item_index = { 1 };
        const FileQueryPage p = q.list(f, FileSortKey::kDiscoveredAtDesc, "", 50);
        check(p.rows.size() == 2 && p.rows[0].test_item_index == 1
                      && p.rows[1].test_item_index == 1,
              "CQ-04 按项目过滤", std::to_string(p.rows.size()));

        FileFilter f2;
        f2.parse_state = { FileParseState::kParsed };
        check(q.list(f2, FileSortKey::kDiscoveredAtDesc, "", 50).rows.size() == 3,
              "CQ-04b 按解析状态过滤");

        FileFilter f3;
        f3.name_substring = "c.";
        check(q.list(f3, FileSortKey::kDiscoveredAtDesc, "", 50).rows.size() == 1,
              "CQ-04c 按名字子串过滤");
    }

    // ---------------------------------------------------------------- CQ-05 时间范围
    {
        FileFilter f;
        f.discovered_from_unix_ns = 200;
        f.discovered_to_unix_ns = 400;
        const FileQueryPage p = q.list(f, FileSortKey::kDiscoveredAtAsc, "", 50);
        check(p.rows.size() == 3, "CQ-05 时间范围闭区间", std::to_string(p.rows.size()));
        check(p.rows.front().discovered_at_unix_ns == 200
                      && p.rows.back().discovered_at_unix_ns == 400,
              "CQ-05b 升序两端都在（闭区间）");

        FileFilter empty_range;
        empty_range.discovered_from_unix_ns = 400;
        empty_range.discovered_to_unix_ns = 200;
        check(q.list(empty_range, FileSortKey::kDiscoveredAtAsc, "", 50).rows.empty(),
              "CQ-05c from > to 时为空（不是全量）");
    }

    // ---------------------------------------------------------------- CQ-06 游标翻页不重不漏
    {
        std::vector<FileRow> all = q.list(FileFilter{}, FileSortKey::kDiscoveredAtDesc, "", 0).rows;
        check(all.size() == 5, "一次取全量 = 5 行");

        std::vector<std::string> paged_ids;
        std::string cursor;
        int guard = 0;
        while (guard++ < 10) {
            const FileQueryPage p = q.list(FileFilter{}, FileSortKey::kDiscoveredAtDesc, cursor, 2);
            for (const FileRow &r : p.rows) {
                paged_ids.push_back(r.id);
            }
            if (p.next_cursor.empty()) {
                break;
            }
            cursor = p.next_cursor;
        }
        bool same = paged_ids.size() == all.size();
        if (same) {
            for (std::size_t i = 0; i < all.size(); ++i) {
                if (paged_ids[i] != all[i].id) {
                    same = false;
                    break;
                }
            }
        }
        check(same, "CQ-06 游标逐页拉完 = 一次拉全（不重不漏）",
              std::to_string(paged_ids.size()) + " vs " + std::to_string(all.size()));
    }

    // ---------------------------------------------------------------- CQ-07 翻页期间新增
    {
        dva::app::FileQueryAdapter q2;
        for (int i = 0; i < 4; ++i) {
            q2.upsert(make_row(("f" + std::to_string(i) + ".dxd").c_str(), 100 + i, 0,
                               FileParseState::kParsed));
        }
        const FileQueryPage p1 = q2.list(FileFilter{}, FileSortKey::kDiscoveredAtDesc, "", 2);
        // 新增一个"更旧"的文件（排序上落在已翻过的位置之后）与一个"更新"的。
        q2.upsert(make_row("old.dxd", 50, 0, FileParseState::kParsed));
        q2.upsert(make_row("new.dxd", 900, 0, FileParseState::kParsed));

        std::vector<std::string> seen;
        for (const FileRow &r : p1.rows) {
            seen.push_back(r.id);
        }
        std::string cursor = p1.next_cursor;
        int guard = 0;
        while (!cursor.empty() && guard++ < 10) {
            const FileQueryPage p =
                    q2.list(FileFilter{}, FileSortKey::kDiscoveredAtDesc, cursor, 2);
            for (const FileRow &r : p.rows) {
                seen.push_back(r.id);
            }
            cursor = p.next_cursor;
        }
        bool dup = false;
        for (std::size_t i = 0; i < seen.size() && !dup; ++i) {
            for (std::size_t j = i + 1; j < seen.size(); ++j) {
                if (seen[i] == seen[j]) {
                    dup = true;
                    break;
                }
            }
        }
        check(!dup, "CQ-07 翻页期间新增文件不产生重复行", std::to_string(seen.size()) + " 行");
    }

    // ---------------------------------------------------------------- CQ-12 排序稳定
    {
        dva::app::FileQueryAdapter q3;
        q3.upsert(make_row("same1.dxd", 100, 0, FileParseState::kParsed));
        q3.upsert(make_row("same2.dxd", 100, 0, FileParseState::kParsed));
        const FileQueryPage a = q3.list(FileFilter{}, FileSortKey::kDiscoveredAtDesc, "", 0);
        const FileQueryPage b = q3.list(FileFilter{}, FileSortKey::kDiscoveredAtDesc, "", 0);
        check(a.rows.size() == 2 && a.rows[0].id == b.rows[0].id && a.rows[1].id == b.rows[1].id,
              "CQ-12 同时间戳顺序确定（按 id 兜底）");
    }

    // ---------------------------------------------------------------- 状态回填
    {
        dva::app::FileQueryAdapter q4;
        FileRow r = make_row("x.dxd", 100, 0, FileParseState::kPending);
        q4.upsert(r);
        q4.set_parse_state(r.id, FileParseState::kFailed, "dxd_truncated");
        const FileQueryPage p = q4.list(FileFilter{}, FileSortKey::kDiscoveredAtDesc, "", 0);
        check(p.rows.size() == 1 && p.rows[0].parse_state == FileParseState::kFailed
                      && p.rows[0].error_code == "dxd_truncated",
              "A6 前置：状态回填带上稳定错误码", p.rows[0].error_code);
    }

    if (g_failures == 0) {
        std::printf("p9.file_query: PASS\n");
        return 0;
    }
    std::printf("p9.file_query: FAIL: %d 项\n", g_failures);
    return 1;
}
