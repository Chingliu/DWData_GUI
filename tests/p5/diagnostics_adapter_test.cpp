// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 诊断端口的日志适配器（P5-S1-01 / S1-08）
//
// 这个用例存在的唯一理由：`apps/dva/adapters/LogDiagnosticsSink.h` 是一段
// **只被 include、不一定被调用**的代码。本项目已经吃过"工具写了测了没人调用"
// 的亏（P4 的一条独立缺陷类型），所以这里不看"文件存在"，只看两件可观测的事：
//   1. `note()` 真的让 `log::submitted_count()` 涨了（不是空函数体）；
//   2. `DiagLevel` → `log::level` 的映射是三档全映射，不是漏一档落到默认值。
//
// 另外断言"路径被压成 basename"：隐私三条硬规则由 `log::write` 负责，
// 但**适配器不能把它绕过去**——`subject` 走 kv 文本，同样要被 scrub。
//
// DVA_MUTATION：
//   * 把 `LogDiagnosticsSink::note` 改成空函数体 → "note 真的落盘"变红；
//   * 把 `to_log_level` 的 `kError` 分支删掉（落到 return warn）→ 映射表用例变红。

#include "adapters/LogDiagnosticsSink.h"

#include "dva/application/ports/DiagnosticsSink.h"
#include "dva/platform/Log.h"

#include "evidence.h"
#include <cstdint>
#include <cstdio>
#include <string>
namespace {

int failures = 0;

/// §11.7 证据：`main` 返回时落 `run.json`。`DVA_TEST_ID` 由 CMake 按 target
/// 注入（`dva_p5_x` → `p5.x`），与本用例的 ctest 名是同一个字符串。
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

} // namespace

int main()
{
    using dva::application::DiagLevel;
    using dva::log::level;

    // ---- 级别映射：三档全映射（漏一档就会静默落到默认值） ------------------
    check(dva::app::LogDiagnosticsSink::to_log_level(DiagLevel::kInfo) == level::info,
          "映射 kInfo → info");
    check(dva::app::LogDiagnosticsSink::to_log_level(DiagLevel::kWarn) == level::warn,
          "映射 kWarn → warn");
    check(dva::app::LogDiagnosticsSink::to_log_level(DiagLevel::kError) == level::error,
          "映射 kError → error（§9.5.1 规则 2 的 error 级靠它落地）");
    check(dva::application::to_string(DiagLevel::kError) == std::string("error"),
          "DiagLevel 的名字是稳定的（日志 schema 里有它）");

    // ---- note() 真的写日志 -------------------------------------------------
    dva::log::config cfg;
    cfg.log_dir = "logs";
    cfg.async = false; // 同步写：计数在 note() 返回时就该涨，用例不必等 flush
    const bool ready = dva::log::init(cfg);
    check(ready, "日志初始化成功（否则后面的断言没有意义）");
    dva::log::reset_counters();

    dva::app::LogDiagnosticsSink sink;
    sink.note("event_bus", "terminal_delivery_degraded", "max attempts reached", 42,
              DiagLevel::kError);
    check(dva::log::submitted_count() == 1, "note() 真的落了一条日志（不是空函数体）");
    check(dva::log::written_count() == 1, "同步模式下这条日志已写出（不是只进队列）");

    sink.note("scheduler", "executor_threw", "boom", -1, DiagLevel::kError);
    sink.note("shutdown", "shutdown_blocked", "uncancellable_running", -1, DiagLevel::kWarn);
    check(dva::log::submitted_count() == 3, "连续三次 note 计数一致");

    // 空指针不许崩：诊断是最后一道防线，它自己不能成为崩溃源。
    sink.note(nullptr, nullptr, nullptr, -1, DiagLevel::kWarn);
    check(dva::log::submitted_count() == 4, "空指针入参不崩且仍记一条");

    // ---- 隐私：subject 里的路径也要被压成 basename --------------------------
    dva::log::reset_counters();
    sink.note("D:\\客户\\某型号\\试验12.dxd", "plugin_load_failed", "bad abi", -1,
              DiagLevel::kError);
    const std::string path = dva::log::current_log_path();
    check(dva::log::submitted_count() == 1, "带路径的 subject 仍记一条");
    check(!path.empty(), "日志文件路径可见（dva-cli diag 要用）");

    dva::log::shutdown(); // flush，之后才能读文件

    // 断言"确实被 scrub 了"，而不是"我们相信 log::write 会 scrub"。
    // 只数条数等于没测隐私——隐私是**内容**性质，不是计数性质。
    std::string text;
    if (!path.empty()) {
        std::FILE *fp = std::fopen(path.c_str(), "rb");
        if (fp != nullptr) {
            char buf[4096];
            std::size_t n = 0;
            while ((n = std::fread(buf, 1, sizeof(buf), fp)) > 0) {
                text.append(buf, n);
            }
            std::fclose(fp);
        }
    }
    check(!text.empty(), "读到了日志内容（否则隐私断言是空的）");
    check(text.find("客户") == std::string::npos,
          "隐私：目录名没有落盘（subject 里的路径被压成 basename）");
    check(text.find("plugin_load_failed") != std::string::npos,
          "该条诊断确实写进了日志（不是被丢掉）");
    check(text.find("terminal_delivery_degraded") != std::string::npos,
          "前面那条 error 级诊断也在日志里");

    evidence.set_failures(failures);
    if (failures != 0) {
        std::printf("\n%d 处失败\n", failures);
        return 1;
    }
    std::printf("\n全部通过\n");
    return 0;
}
