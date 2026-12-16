// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果落盘 + 历史索引（S3）。
//
// ## 这条用例的靶子
//
// 改造前：生产用的是 `InMemoryResultStore`，进程一退结果就没了；`IResultStore`
// 又**没有枚举方法**，所以"历史里有哪几次分析"这个问题在端口上根本表达不出来。
// 于是"同一份文件、同一个方法，离线跑过一次、在线又跑过一次"永远无法对账。
//
// 判据四条：
//   ① 落盘之后**换一个 store 实例**还能读回来（模拟重启，不是同一份内存）；
//   ② `ResultIndex` 重建后能列出这条，算子/数据集/通道都对得上；
//   ③ 坏文件（截断）进 `bad_files` 且**不中断**重建——一个坏文件不该让历史消失；
//   ④ 中文目录名能落盘能读回（DEV-025 的剩余项：这一层原来是 ANSI Win32）。
//
// ## DVA_MUTATION
//
//   * 把 `list_with_suffix` 换回 `_findfirst`（ACP 解释）→ ④ 在中文目录上崩或读空；
//   * 让 `ResultIndex::rebuild` 遇到坏文件 `return false` → ③ 变红（历史整片消失）；
//   * 让索引的 `op_id` 从文件名猜而不是从文件读 → ② 变红。

#include "adapters/dvres_store.h"
#include "result_index.h"

#include "dva/application/PathText.h"
#include "dva/application/Result.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace dva;

namespace {

int failures = 0;

void check(bool ok, const char *what, const std::string &detail = {})
{
    if (!ok) {
        std::printf("[FAIL] %s%s%s\n", what, detail.empty() ? "" : " — ", detail.c_str());
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

application::AnalysisResult make_result(application::ResultId id, const std::string &op,
                                        application::TestRunId run, application::ChannelId channel)
{
    application::AnalysisResult r;
    r.result_id = id;
    r.task_id = 7;
    r.test_run_id = run;
    r.channel_id = channel;
    r.op_id = op;
    r.op_version = "1.0.0";
    r.engine_id = "org.dva.engine.m2c";
    r.engine_version = "0.1.0";
    r.app_version = "test";
    r.platform = "win";
    r.arch = "x64";
    r.quality = application::QualityLevel::kExact;
    r.started_unix_ms = 1000;
    r.finished_unix_ms = 2000;

    application::OutputDesc out;
    out.output_id = "amp";
    out.unit = "g";
    out.dims = { 3 };
    out.data = { 1.0, 2.0, 3.0 };
    r.outputs.push_back(std::move(out));
    return r;
}

std::filesystem::path make_root(const char *name)
{
    std::error_code ec;
    std::filesystem::path base = std::filesystem::temp_directory_path(ec) / "dva_result_persist";
    std::filesystem::remove_all(base, ec);
    std::filesystem::create_directories(base, ec);
    return base / application::path_from_utf8(name);
}

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    // ---- ④ 中文目录名：这一层原来全是 `_access`/`_mkdir`/`_findfirst` ----
    const std::filesystem::path dir = make_root("结果 目录");
    const std::string dir_utf8 = application::path_to_utf8(dir);

    {
        app::DvresResultStore writer(dir_utf8);
        std::string err;
        const bool ok = writer.commit(make_result(11, "spectrum.envelope", 3, 1), &err);
        check(ok, "中文目录：结果能落盘", err);
        std::error_code exists_ec;
        check(std::filesystem::exists(dir, exists_ec),
              "中文目录：目录真的被创建出来了（不是静默失败）");
    }

    // ---- ① 换一个实例读回来（模拟重启）----
    {
        app::DvresResultStore reader(dir_utf8);
        application::AnalysisResult back;
        const bool ok = reader.query(11, &back);
        check(ok, "重启后：新实例能按 id 读回结果");
        check(ok && back.op_id == "spectrum.envelope", "重启后：算子一致");
        check(ok && back.test_run_id == 3 && back.channel_id == 1, "重启后：数据集与通道一致");
        check(ok && back.outputs.size() == 1 && back.outputs[0].data.size() == 3,
              "重启后：输出载荷逐值回来");
        check(reader.size() == 1, "重启后：size() 认得磁盘上的那一份");
    }

    // ---- ② 索引 ----
    {
        app::DvresResultStore writer(dir_utf8);
        std::string err;
        writer.commit(make_result(12, "trend.svm", 4, 2), &err);

        app::ResultIndex index(dir_utf8);
        std::string idx_err;
        check(index.rebuild(&idx_err), "索引：重建成功", idx_err);
        check(index.size() == 2, "索引：列出两条历史");
        check(index.bad_files().empty(), "索引：没有坏文件");

        const std::vector<app::ResultIndexEntry> all = index.list();
        check(!all.empty() && all.front().id == 12,
              "索引：按完成时间降序（两条同毫秒时按 id 降序，否则界面会跳）");
        bool found = false;
        for (const app::ResultIndexEntry &e : all) {
            if (e.id == 11 && e.op_id == "spectrum.envelope" && e.run == 3 && e.channel == 1
                && e.output_count == 1 && e.bytes > 0) {
                found = true;
            }
        }
        check(found, "索引：条目字段来自文件内容（算子/数据集/通道/输出路数/字节数）");

        app::ResultFilter by_op;
        by_op.op_id = "trend.svm";
        check(index.list(by_op).size() == 1, "索引：按算子过滤");
        app::ResultFilter by_run;
        by_run.run = 3;
        check(index.list(by_run).size() == 1, "索引：按数据集过滤");
    }

    // ---- ③ 坏文件不中断重建 ----
    {
        const std::filesystem::path bad = dir / "99.dvres";
        // **不能用 `fopen(path_to_utf8(...).c_str())`**：那正是 DEV-025 的坑
        // ——窄字符串交给 CRT 会按 ACP 解释，中文目录直接失败。用 `ofstream` +
        // `path_from_utf8`（Windows 上走宽字符重载）。
        std::ofstream f(application::path_from_utf8(application::path_to_utf8(bad)),
                        std::ios::binary | std::ios::trunc);
        check(static_cast<bool>(f), "坏文件：能创建测试文件");
        if (f) {
            // 32 字节：够过"最小长度"检查，于是命中的是 **magic 不对**
            // （8 字节会先被判 `truncated`，那是另一个错误码，测不到 magic 分支）。
            const char junk[32] = { 'X', 'X', 'X', 'X', 'X', 'X', 'X', 'X', 'X', 'X', 'X',
                                    'X', 'X', 'X', 'X', 'X', 'X', 'X', 'X', 'X', 'X', 'X',
                                    'X', 'X', 'X', 'X', 'X', 'X', 'X', 'X', 'X', 'X' };
            f.write(junk, sizeof(junk));
            f.close();
        }

        app::ResultIndex index(dir_utf8);
        std::string idx_err;
        const bool ok = index.rebuild(&idx_err);
        check(ok, "坏文件：重建仍然成功（一个坏文件不该让历史消失）");
        check(index.size() == 2, "坏文件：两条好结果仍在索引里");
        check(index.bad_files().size() == 1 && index.bad_files()[0].name == "99.dvres",
              "坏文件：被如实记进 bad_files（不是静默丢弃）");
        check(!index.bad_files().empty() && index.bad_files()[0].error_code == "bad_magic",
              "坏文件：带稳定错误码");
    }

    std::error_code ec;
    std::filesystem::remove_all(dir.parent_path(), ec);

    if (failures != 0) {
        std::printf("\n%d 处失败\n", failures);
        return 1;
    }
    std::printf("\n全部通过\n");
    return 0;
}
