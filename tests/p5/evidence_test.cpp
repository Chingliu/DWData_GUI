// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 证据生成器（P5-S1-09，对应 P5 详细设计 §11.7）
//
// 这个用例证明的不是"能写文件"，而是三条**会做假绿**的规则真的生效：
//   1. 脏工作区**不写目录**（规则 3）——写出来再让门禁拒，等于给"目录存在即证据"
//      留下口子；
//   2. `skipped > 0` 时 `result` 必须是 `not_run` 而不是 `pass`（§11.8 纪律 1）；
//   3. `test_id` 是路径的一段，`..` 必须被拒（否则证据能写到目录外面去）。
//
// 另外逐条核 §11.7 样例里的 11 个字段名——字段少一个，门禁的解析就会静默拿到
// 空值，而"空值当通过"是这类脚本最常见的假绿。
//
// DVA_MUTATION：
//   * 删掉 `write_impl` 里的 `if (git_dirty_)` 早退 → "脏工作区不写目录"变红；
//   * 把 `result_string()` 的 `skipped_ > 0` 分支删掉 → "skipped 不判 pass"变红；
//   * 删掉 `valid_test_id` 的字符白名单 → "`..` 被拒"变红。

#include "evidence.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

int failures = 0;

/// §11.7 证据：`main` 返回时落 `run.json`。`DVA_TEST_ID` 由 CMake 按 target
/// 注入（`dva_p5_x` → `p5.x`），与本用例的 ctest 名是同一个字符串。
/// 本文件内部那些 `ev` 是**临时目录里的探针**，与这一份互不干扰。
dva::test::Evidence evidence(DVA_TEST_ID);

void check(bool ok, const char *what)
{
    // 本文件验的是 `Evidence` 类本身，所以内部那些 `ev` 是临时目录里的探针；
    // **但这一份**（全局 `evidence`）才是它自己的证据，同样要记账——
    // 否则本用例的 run.json 会写 `assertions:0`，恰好演示了它自己要抓的毛病。
    evidence.add_assertions(1);
    if (!ok) {
        std::printf("[FAIL] %s\n", what);
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

std::string slurp(const std::filesystem::path &p)
{
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

/// 数一数某个 run.json 里出现了几个 §11.7 的顶层字段。
std::size_t required_field_hits(const std::string &json)
{
    const char *keys[] = { "\"test_id\"",   "\"started_at\"", "\"duration_ms\"", "\"git_commit\"",
                           "\"git_dirty\"", "\"platform\"",   "\"sdk\"",         "\"data\"",
                           "\"command\"",   "\"seed\"",       "\"result\"",      "\"assertions\"",
                           "\"skipped\"" };
    std::size_t hits = 0;
    for (const char *k : keys) {
        if (json.find(k) != std::string::npos) {
            ++hits;
        }
    }
    return hits;
}

} // namespace

int main()
{
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "dva_evidence_test";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);

    // ---- 1. 脏工作区：不写 --------------------------------------------------
    {
        dva::test::Evidence ev("p5.dirty_probe", root.string(), /*git_dirty=*/true, "deadbeef");
        ev.set_failures(0);
        const bool ok = ev.finish();
        check(!ok, "§11.7 规则 3：脏工作区 finish() 返回 false");
        check(ev.error().find("dirty") != std::string::npos, "失败原因写明是脏工作区");
        check(!fs::exists(root / "p5.dirty_probe"),
              "§11.7 规则 3：脏工作区**不创建目录**（不是写了再拒）");
    }

    // ---- 2. 干净工作区：字段齐全 -------------------------------------------
    fs::path produced;
    {
        dva::test::Evidence ev("p5.clean_probe", root.string(), /*git_dirty=*/false, "cafebabe");
        ev.set_command({ "ctest", "-R", "^p5\\.clean_probe$", "-V" });
        ev.set_seed(20261028);
        ev.add_assertions(47);
        ev.set_sdk("DWDataReaderLib64.dll", "5.0.8", "9f41cea1");
        ev.add_data({ "R-01", "data/dxd/my_data_zhongjian.dxd", 109086208, "335a374f" });
        const bool ok = ev.finish();
        check(ok, "干净工作区 finish() 返回 true");
        check(!ev.dir().empty(), "回报了证据目录");
        produced = fs::path(ev.dir());
    }
    const fs::path run_json = produced / "run.json";
    check(fs::exists(run_json), "§11.7 目录约定：<root>/<TEST-ID>/<yyyymmdd-HHMMSS>/run.json");

    const std::string json = slurp(run_json);
    check(required_field_hits(json) == 13, "§11.7 十三个顶层字段全部出现（少一个就会静默取空值）");
    check(json.find("\"git_dirty\": false") != std::string::npos, "git_dirty 如实写成 false");
    check(json.find("\"git_commit\": \"cafebabe\"") != std::string::npos, "git_commit 来自注入值");
    check(json.find("\"result\": \"pass\"") != std::string::npos, "无失败无跳过 → result=pass");
    check(json.find("\"assertions\": 47") != std::string::npos, "assertions 计数写入");
    check(json.find("\"seed\": 20261028") != std::string::npos, "seed 写入（可复现性）");
    check(json.find("R-01") != std::string::npos && json.find("335a374f") != std::string::npos,
          "data[] 带 id / sha256");
    check(json.find("DWDataReaderLib64.dll") != std::string::npos, "sdk 信息写入");
    check(json.find("\"os\": ") != std::string::npos
                  && json.find("\"arch\": ") != std::string::npos,
          "platform 带 os / arch");
    check(json.find("ctest") != std::string::npos, "command[] 写入（最小复现命令）");
    check(json.back() == '\n', "文件以换行结尾（diff 友好）");

    // ---- 3. skipped 不得判 pass -------------------------------------------
    {
        dva::test::Evidence ev("p5.skip_probe", root.string(), false, "cafebabe");
        ev.add_skipped(3);
        check(ev.finish(), "有跳过时仍然写证据（缺 SDK 也要留痕）");
        const std::string j = slurp(fs::path(ev.dir()) / "run.json");
        check(j.find("\"result\": \"not_run\"") != std::string::npos,
              "§11.8 纪律 1：skipped>0 → result=not_run（**不是** pass）");
        check(j.find("\"skipped\": 3") != std::string::npos, "skipped 计数写入");
    }

    // ---- 4. 有失败 → fail --------------------------------------------------
    {
        dva::test::Evidence ev("p5.fail_probe", root.string(), false, "cafebabe");
        ev.set_failures(2);
        check(ev.finish(), "有失败时仍然写证据（失败现场最需要留痕）");
        const std::string j = slurp(fs::path(ev.dir()) / "run.json");
        check(j.find("\"result\": \"fail\"") != std::string::npos, "failures>0 → result=fail");
    }

    // ---- 4b. 子进程模式：disable() 一律不写 --------------------------------
    //
    // 用例会 `fork`+`execv` 自己（`scenario_s2` 的 `--open`/`--probe`、
    // `dvres_store` 的 `--verify`）。子进程继承了全局 `Evidence`，若不拦就会
    // 写出一份 `assertions:0, result:pass`——读者无法与真跑完的父进程区分。
    // 实测：修之前 `p5.scenario_s2` 一个用例写了 3 份 run.json（1 份 70 断言
    // + 2 份 0 断言）。这两条断言就是那个缺陷的哨兵。
    {
        dva::test::Evidence ev("p5.disabled_probe", root.string(), false, "cafebabe");
        ev.disable("子进程只做打开，不代表用例结论");
        check(ev.disabled(), "disable() 后 disabled() 为真");
        check(!ev.finish(), "disable() 后 finish() 返回 false（不写）");
        check(!fs::exists(root / "p5.disabled_probe"), "子进程模式**不创建目录**（不是写了再拒）");
        check(ev.error().find("disabled") != std::string::npos,
              "未写原因写明是 disabled（不是 IO 失败）");
    }

    // ---- 5. test_id 是路径的一段 -------------------------------------------
    {
        dva::test::Evidence ev("../escaped", root.string(), false, "cafebabe");
        check(!ev.finish(), "`..` 出现在 test_id 里被拒");
        check(!fs::exists(root.parent_path() / "escaped"), "没有写到目录外面去");
    }
    {
        dva::test::Evidence ev("", root.string(), false, "cafebabe");
        check(!ev.finish(), "空 test_id 被拒（没注入宏就表现为没有证据，不是写到默认目录）");
    }

    // ---- 6. JSON 转义 ------------------------------------------------------
    check(dva::test::json_escape("a\"b\\c\nd") == "a\\\"b\\\\c\\nd",
          "json_escape 处理引号/反斜杠/换行");
    check(dva::test::json_escape(std::string("x\x01y", 3)) == "x\\u0001y",
          "json_escape 处理控制字符");

    // ---- 7. finish() 幂等 --------------------------------------------------
    {
        dva::test::Evidence ev("p5.idem_probe", root.string(), false, "cafebabe");
        const bool first = ev.finish();
        const std::string dir_first = ev.dir();
        const bool second = ev.finish();
        check(first && second && ev.dir() == dir_first, "finish() 幂等：重复调用不再写第二份");
    }

    std::printf("\n证据样例：%s\n", run_json.string().c_str());
    std::printf("（临时目录，用例结束不清理：失败时要能看现场）\n");

    evidence.set_failures(failures);
    if (failures != 0) {
        std::printf("\n%d 处失败\n", failures);
        return 1;
    }
    std::printf("\n全部通过\n");
    return 0;
}
