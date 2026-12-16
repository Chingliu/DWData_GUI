// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 目录扫描 + 三态（S2-I2，判据 A2 / A3）
//
// A2：真实 `.dxd` 进表，且字段与文件事实一致（名字/大小/状态）；
// A3：`无数据` / `不可用` / `失败` 三态各一条，**且能区分**——
//     三者压成"空表"就是 D-14 要防的那种"看起来一样、下一步动作完全不同"。
//
// 输出：`p9.file_scan: PASS` / `FAIL: <n> 项`

#include "adapters/file_query.h"
#include "adapters/file_scan.h"

#include "dva/application/ports/FileQuery.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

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

std::string find_real_dir()
{
    static const char *kCands[] = {
        "../data/dxd",
        "data/dxd",
        "../../data/dxd",
    };
    for (const char *c : kCands) {
        if (std::filesystem::is_directory(c)) {
            return c;
        }
    }
    return {};
}

} // namespace

int main()
{
    using namespace dva::application;

    // ---------------------------------------------------------------- A3 态①：无数据
    {
        const auto tmp = std::filesystem::temp_directory_path() / "p9_scan_empty";
        std::error_code ec;
        std::filesystem::remove_all(tmp, ec);
        std::filesystem::create_directories(tmp, ec);

        dva::app::FileQueryAdapter q;
        const dva::app::ScanSummary s = dva::app::scan_directory(tmp.string(), 0, q);
        const FileQueryPage p = q.list(FileFilter{}, FileSortKey::kDiscoveredAtDesc, "", 50);
        check(s.ok && s.discovered == 0, "A3① 空目录：扫描成功、0 个文件");
        check(p.rows.empty() && p.error.kind == FileQueryError::Kind::kNone,
              "A3① 空目录 =『无数据』：无错误、空行（可与『失败』区分）");
        std::filesystem::remove_all(tmp, ec);
    }

    // ---------------------------------------------------------------- A3 态②：失败（目录不可达）
    {
        dva::app::FileQueryAdapter q;
        const dva::app::ScanSummary s = dva::app::scan_directory("no_such_dir_for_p9_scan", 0, q);
        const FileQueryPage p = q.list(FileFilter{}, FileSortKey::kDiscoveredAtDesc, "", 50);
        check(!s.ok && s.error_code == "directory_unreadable", "A3② 目录不可达：扫描报错",
              s.error_code);
        check(p.error.kind == FileQueryError::Kind::kDirUnreachable,
              "A3② 表格能拿到『失败』而不是空表");
    }

    // ---------------------------------------------------------------- A3 态③：不可用（端口未装配）
    {
        // 未装配 = 调用方根本没有 `IFileQuery`。UI 侧据此显示"查询端口未装配"。
        // 这里断言的是**契约能表达这个态**：注入 kUnavailable 后查询返回它。
        dva::app::FileQueryAdapter q;
        FileQueryError e;
        e.kind = FileQueryError::Kind::kUnavailable;
        e.code = "port_not_assembled";
        q.set_error(e);
        check(q.list(FileFilter{}, FileSortKey::kDiscoveredAtDesc, "", 50).error.kind
                      == FileQueryError::Kind::kUnavailable,
              "A3③ 『端口未装配』是可表达的第三态（不压成空表）");
    }

    // ---------------------------------------------------------------- A2 真实文件进表
    const std::string real_dir = find_real_dir();
    if (real_dir.empty()) {
        std::printf("p9.file_scan: SKIP — 找不到 data/dxd 目录\n");
        return 2;
    }

    dva::app::FileQueryAdapter q;
    const dva::app::ScanSummary s = dva::app::scan_directory(real_dir, 3, q);
    check(s.ok && s.discovered >= 1, "A2 扫描真实目录：登记 ≥1 个 .dxd",
          std::to_string(s.discovered) + " 个（" + real_dir + "）");

    const FileQueryPage p = q.list(FileFilter{}, FileSortKey::kDiscoveredAtDesc, "", 50);
    check(!p.rows.empty(), "A2 表格有行");
    if (!p.rows.empty()) {
        const FileRow &r = p.rows.front();
        // 与文件系统事实比对：名字存在、大小 > 0、状态是 kPending（扫描只登记不解析）
        const std::filesystem::path fp(r.path);
        const bool exists = std::filesystem::exists(fp);
        const auto actual_size = exists ? std::filesystem::file_size(fp) : std::uintmax_t{ 0 };
        check(exists, "A2 行里的路径真实存在", r.path);
        check(r.bytes > 0 && r.bytes == actual_size, "A2 行里的大小 == 文件实际大小",
              std::to_string(r.bytes) + " vs " + std::to_string(actual_size));
        check(r.parse_state == FileParseState::kPending, "A2 扫描只登记（kPending），不顺手解析");
        check(r.test_item_index == 3, "A2 项目号来自调用方，不由扫描器猜",
              std::to_string(r.test_item_index));
        check(p.scope == QueryScope::kSession, "A2 结果域如实标 kSession");
    }

    if (g_failures == 0) {
        std::printf("p9.file_scan: PASS\n");
        return 0;
    }
    std::printf("p9.file_scan: FAIL: %d 项\n", g_failures);
    return 1;
}
