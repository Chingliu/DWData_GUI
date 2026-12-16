// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 「保存后需要重启」的判据表（`restart_required_changes`）。
//
// ## 这条用例防什么
//
// 设置页的提示框只说"以下设置需要重启"，**点名哪几项**来自这里。判据错一边就
// 很糟：多报 → 用户以为热切换项也要重启，白关一次程序；少报 → 用户以为已经生效，
// 现场继续按旧目录/旧策略跑（2026-11-06 的"文件放好了、什么都不发生"就是这一类）。
//
// 所以这里**逐项**断言：
//   ① 热切换项（主题 / 字号 / 日志开关 / 诊断开关 / 日志级别 / 网络共享凭据）改了**不报**；
//   ② 每个需要重启的项单独改了**必须**报；
//   ③ 回补天数只在回补策略下报（非回补策略改天数不改变任何行为）。
//
// ## DVA_MUTATION（改哪一行会红）
//
//   * 顺手把 `ui_theme` / `log.default_level` 也加进清单 → ①红；
//   * 删掉任意一条比较 → ②对应用例红；
//   * 回补天数不看策略 → ③红。

#include "settings.h"

#include <cstdio>
#include <string>
#include <vector>

using dva::app::Settings;

namespace {

int g_failures = 0;

void check(bool ok, const char *what, const std::string &detail = std::string())
{
    if (!ok) {
        std::printf("[FAIL] %s%s%s\n", what, detail.empty() ? "" : " —— ", detail.c_str());
        ++g_failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

std::string join(const std::vector<std::string> &items)
{
    std::string text;
    for (const std::string &each : items) {
        text += (text.empty() ? "" : "、") + each;
    }
    return text;
}

/// 断言"从 base 改一个字段后的清单恰好是 expected"。
void expect(const char *what, const Settings &before, const Settings &after,
            const std::string &expected)
{
    const std::string got = join(dva::app::restart_required_changes(before, after));
    check(got == expected, what, got == expected ? std::string() : "实际：" + got);
}

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    const Settings base;

    // ---- 完全没改：不报 --------------------------------------------------
    expect("unchanged: 没改任何项不应报", base, base, "");

    // ---- ② 需要重启的项：逐个单独改，必须点名 ------------------------------
    {
        Settings after = base;
        after.engine_default = "matlab";
        expect("engine: 切引擎要报", base, after, "分析引擎");
    }
    {
        Settings after = base;
        after.mcr_root = "D:/mcr/v99";
        expect("mcr: 改 MCR 目录要报", base, after, "MCR 目录");
    }
    {
        Settings after = base;
        after.data_source_dir = "D:/data/source";
        expect("source: 改源数据文件夹要报", base, after, "源数据文件夹");
    }
    {
        Settings after = base;
        after.data_local_dir = "D:/data/local";
        expect("local: 改本地数据文件夹要报", base, after, "本地数据文件夹");
    }
    {
        Settings after = base;
        after.data_result_dir = "D:/data/result";
        expect("result: 改本地结果文件夹要报", base, after, "本地结果文件夹");
    }
    {
        Settings after = base;
        after.data_start_policy = "backfill";
        expect("policy: 改监控启动策略要报", base, after, "监控启动策略");
    }
    {
        Settings after = base;
        after.log.log_dir = "logs2";
        expect("log_dir: 改日志目录要报", base, after, "日志目录");
    }

    // ---- ③ 回补天数：只在回补策略下算数 ----------------------------------
    {
        Settings before = base;
        before.data_start_policy = "backfill";
        before.data_backfill_days = 90;
        Settings after = before;
        after.data_backfill_days = 7;
        expect("days: 回补策略下改天数要报", before, after, "回补天数");
    }
    {
        Settings before = base; // only_new
        Settings after = before;
        after.data_backfill_days = 7;
        expect("days: 只新文件策略下改天数不报（它根本不生效）", before, after, "");
    }
    {
        Settings before = base;
        before.data_start_policy = "manual";
        Settings after = before;
        after.data_backfill_days = 7;
        expect("days: manual 策略下改天数不报", before, after, "");
    }

    // ---- ① 热切换项：不报 -------------------------------------------------
    {
        Settings after = base;
        after.ui_theme = "dark";
        expect("hot: 主题不报", base, after, "");
    }
    {
        Settings after = base;
        after.ui_font_px = 16.0;
        expect("hot: 字号不报", base, after, "");
    }
    {
        Settings after = base;
        after.log.enabled = false;
        after.log.diag_enabled = false;
        after.log.default_level = "debug";
        expect("hot: 日志开关 / 诊断开关 / 级别都不报（apply_runtime_config 热切换）", base, after,
               "");
    }
    {
        Settings after = base;
        after.share_ip = "10.0.0.9";
        after.share_user = "guest";
        after.share_password = "secret";
        after.share_folder = "Other";
        expect("hot: 网络共享凭据不报（本版没有消费者）", base, after, "");
    }

    // ---- 多项同时改：全部点名 --------------------------------------------
    {
        Settings after = base;
        after.data_source_dir = "D:/a";
        after.log.log_dir = "logs2";
        expect("multi: 两项都点名", base, after, "源数据文件夹、日志目录");
    }

    if (g_failures != 0) {
        std::printf("P7_SETTINGS_RESTART_ITEMS_FAIL (%d)\n", g_failures);
        return 1;
    }
    std::printf("P7_SETTINGS_RESTART_ITEMS_OK\n");
    return 0;
}
