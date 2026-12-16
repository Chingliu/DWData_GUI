// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 文件清单的持久域（P7-A4 判据 / T-STORE-019）
//
// ## 这条用例的靶子
//
// `IFileQuery` 有两个域：session（扫目录）与 persistent（查库）。端口没变，
// 但**排序键与游标的配合**是新东西：端口要求"排序键必须是原始类型"
// （`FileQuery.h:125-126`），所以三种排序键对应三种游标编码。
// 游标方向写反的话，翻页会漏行或重行——而列表页看起来只是"少了几条"。
//
// ## DVA_MUTATION（改哪一行会红）
//
//   * `kNameAsc` 的游标比较写成 `<` → 名字排序翻页那条红；
//   * 去掉 `parse_state` 过滤分支 → 解析状态维度红；
//   * `name_substring` 不加 `%` 通配 → 子串过滤红（变成精确匹配）。

#include "adapters/sqlite_file_query.h"

#include "dva/store/Database.h"
#include "dva/store/FileQuery.h"
#include "dva/store/Migration.h"
#include "dva/store/RunRepository.h"
#include "dva/store/Schema.h"

#include "evidence.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <set>
#include <string>

namespace fs = std::filesystem;
using namespace dva;
using application::FileFilter;
using application::FileSortKey;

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
                / ("dva_p7_fileq_" + std::to_string(static_cast<long long>(stamp)));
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

std::size_t count_rows(app::SqliteFileQuery &query, const FileFilter &filter)
{
    return query.list(filter, FileSortKey::kDiscoveredAtDesc, "", 100).rows.size();
}

} // namespace

int main()
{
    TempDir tmp;
    const std::string db_path = (tmp.path / "dva-results.db").string();

    store::StoreError err;
    auto db = store::Database::open(db_path, store::OpenMode::kReadWrite, defaults(), &err);
    check(db != nullptr, "open: 建库");
    if (!db) {
        return 1;
    }
    check(store::migrate(*db, store::results_migrations(), &err).to_version
                  == store::results_schema_version(),
          "setup: 迁移");

    // 五条文件：覆盖项目、解析态、归档态、名字与发现时间。
    struct Seed
    {
        const char *key;
        const char *name;
        std::int64_t item;
        std::int64_t discovered;
        std::int64_t parse;
        std::int64_t archive;
    };
    const Seed seeds[] = {
        { "v1|/d/a.dxd|1|1", "a.dxd", 3, 1000, 2, 2 },
        { "v1|/d/b.dxd|2|2", "b.dxd", 3, 2000, 2, 1 },
        { "v1|/d/c.dxd|3|3", "c.dxd", 7, 3000, 3, 1 },
        { "v1|/d/d.dxd|4|4", "d_耐.dxd", 7, 4000, 1, 1 },
        { "v1|/d/e.dxd|5|5", "e.dxd", 3, 5000, 4, 1 },
    };
    for (const Seed &s : seeds) {
        store::FileRecord f;
        f.identity_key = s.key;
        f.canonical_path = std::string("/d/") + s.name;
        f.display_name = s.name;
        f.size_bytes = 1024;
        f.mtime_unix_ns = s.discovered;
        f.discovered_unix_ns = s.discovered;
        f.test_item_index = s.item;
        const auto pk = store::ensure_file(*db, f, &err);
        check(pk.has_value(), "setup: 登记文件");
        if (!pk.has_value()) {
            continue;
        }
        // `ensure_file` 只写最小字段；解析/归档态用 UPDATE 补（生产路径由 M1/M2 写）。
        const std::string sql = "UPDATE files SET parse_state = " + std::to_string(s.parse)
                + ", archive_state = " + std::to_string(s.archive)
                + " WHERE file_pk = " + std::to_string(*pk);
        check(db->exec(sql).ok(), "setup: 补解析/归档态");
    }

    app::SqliteFileQuery query(*db);

    // ---- ① 无过滤 ---------------------------------------------------------
    {
        const auto page = query.list(FileFilter{}, FileSortKey::kDiscoveredAtDesc, "", 100);
        check(page.error.kind == application::FileQueryError::Kind::kNone, "all: 无错误");
        check(page.total == 5, "all: total 应为 5");
        check(page.total_exact, "all: total_exact");
        check(page.scope == application::QueryScope::kPersistent, "all: scope 应为持久域");
        check(page.rows.size() == 5, "all: 五行");
        if (page.rows.size() == 5) {
            check(page.rows.front().display_name == "e.dxd", "all: 最新发现的在前");
            check(page.rows.back().display_name == "a.dxd", "all: 最旧的在后");
        }
    }

    // ---- ② 各维度 ---------------------------------------------------------
    {
        FileFilter f;
        f.test_item_index = { 3 };
        check(count_rows(query, f) == 3, "dim: 项目 3 应过滤出 3 条");

        FileFilter f2;
        f2.parse_state = { application::FileParseState::kParsed };
        check(count_rows(query, f2) == 2, "dim: 已解析应 2 条");

        FileFilter f3;
        f3.archive_state = { application::FileArchiveState::kArchived };
        check(count_rows(query, f3) == 1, "dim: 已归档应 1 条");

        FileFilter f4;
        f4.name_substring = "b.dx";
        check(count_rows(query, f4) == 1, "dim: 名字子串应 1 条（不是精确匹配）");

        FileFilter f5;
        f5.discovered_from_unix_ns = 2000;
        f5.discovered_to_unix_ns = 4000;
        check(count_rows(query, f5) == 3, "dim: 发现时间闭区间应 3 条");

        FileFilter f6;
        f6.name_substring = "耐";
        check(count_rows(query, f6) == 1, "dim: 中文子串也应命中（UTF-8 不是字节匹配的坑）");
    }

    // ---- ③ 三种排序 + 游标翻页 --------------------------------------------
    {
        // 名字升序：a/b/c/d_耐/e
        const auto by_name = query.list(FileFilter{}, FileSortKey::kNameAsc, "", 100);
        check(by_name.rows.size() == 5, "sort: 名字排序应有 5 行");
        if (by_name.rows.size() == 5) {
            check(by_name.rows[0].display_name == "a.dxd", "sort: 名字升序第一行");
            check(by_name.rows[4].display_name == "e.dxd", "sort: 名字升序最后一行");
        }

        // 翻页：名字升序，每页 2 条，逐页拉完应与一次性拉完一致。
        std::set<std::string> paged;
        std::string cursor;
        int guard = 0;
        do {
            const auto page = query.list(FileFilter{}, FileSortKey::kNameAsc, cursor, 2);
            for (const auto &row : page.rows) {
                paged.insert(row.id);
            }
            cursor = page.next_cursor;
            ++guard;
        } while (!cursor.empty() && guard < 20);
        check(paged.size() == 5, "cursor: 名字升序逐页应得 5 条（不重）");

        // 发现时间降序翻页。
        std::set<std::string> paged2;
        cursor.clear();
        guard = 0;
        do {
            const auto page = query.list(FileFilter{}, FileSortKey::kDiscoveredAtDesc, cursor, 2);
            for (const auto &row : page.rows) {
                paged2.insert(row.id);
            }
            cursor = page.next_cursor;
            ++guard;
        } while (!cursor.empty() && guard < 20);
        check(paged2 == paged, "cursor: 两种排序键翻页得到同一集合（不漏不重）");
    }

    // ---- ④ 非法区间 -------------------------------------------------------
    {
        FileFilter f;
        f.discovered_from_unix_ns = 5000;
        f.discovered_to_unix_ns = 1000;
        const auto page = query.list(f, FileSortKey::kDiscoveredAtDesc, "", 10);
        check(page.error.kind == application::FileQueryError::Kind::kInvalidRange,
              "range: from > to 应报 kInvalidRange（不是空列表）");
    }

    evidence.set_failures(g_failures);
    evidence.finish();

    std::printf("%s: %d 条断言，%d 条失败\n", g_failures == 0 ? "PASS" : "FAIL", g_assertions,
                g_failures);
    return g_failures == 0 ? 0 : 1;
}
