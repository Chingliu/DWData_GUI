// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `dva::log::load_event_catalog()` 的用例（LOG-VIEWER-REDESIGN §6）。
//
// 为什么要有这条：事件目录的读取从 `src/ui/shell/LogEventCatalog.cpp` 搬到
// platform（`ui` 不许 include `json`，`arch_check` C-05）。搬完之后它就是
// **平台能力**，必须有独立于界面的用例——否则下次再改路径策略时，只有 p9 的
// 界面用例会红，而那条用例跑在 `DVA_BUILD_UI=ON` 的树上。
//
// 覆盖：显式路径（正常 / 缺失 / 损坏 / 缺 events / 空目录）、条目按 event 排序、
// 缺 event 名的条目被跳过、error 文案可直接上屏。

#include "dva/platform/LogEventCatalog.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#ifndef DVA_TEST_TMP_DIR
#  define DVA_TEST_TMP_DIR "."
#endif

namespace {

int g_failures = 0;

void check(bool ok, const char *what, const std::string &detail = std::string())
{
    if (ok) {
        std::printf("  [ok]   %s\n", what);
        return;
    }
    ++g_failures;
    std::printf("  [FAIL] %s%s%s\n", what, detail.empty() ? "" : " — ", detail.c_str());
}

std::string write_file(const std::string &name, const std::string &content)
{
    const std::string path = std::string(DVA_TEST_TMP_DIR) + "/" + name;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << content;
    return path;
}

} // namespace

int main()
{
    namespace fs = std::filesystem;
    std::printf("log_event_catalog: 开始\n");

    // 1) 正常目录：字段齐全，按 event 字典序返回。
    {
        const std::string path = write_file(
                "log-events-ok.json",
                "{\"events\":[{\"event\":\"io.dxd.slots\",\"category\":\"io\",\"channel\":\"log\"},"
                "{\"event\":\"app.start\",\"category\":\"app\",\"channel\":\"log\"}]}\n");
        const dva::log::EventCatalog catalog = dva::log::load_event_catalog(path);
        check(catalog.ok(), "正常目录解析成功", catalog.error);
        check(catalog.entries.size() == 2, "读出 2 条", std::to_string(catalog.entries.size()));
        if (catalog.entries.size() == 2) {
            check(catalog.entries[0].event == "app.start", "按 event 字典序排序（第一条）",
                  catalog.entries[0].event);
            check(catalog.entries[1].category == "io", "category 被读出来",
                  catalog.entries[1].category);
            check(catalog.entries[1].channel == "log", "channel 被读出来",
                  catalog.entries[1].channel);
        }
    }

    // 2) 缺 event 名的条目被跳过（不是塞个空项，否则下拉里会出现空白行）。
    {
        const std::string path = write_file("log-events-blank.json",
                                            "{\"events\":[{\"category\":\"io\"},{\"event\":\"app."
                                            "start\",\"category\":\"app\"}]}\n");
        const dva::log::EventCatalog catalog = dva::log::load_event_catalog(path);
        check(catalog.ok() && catalog.entries.size() == 1, "缺 event 名的条目被跳过",
              std::to_string(catalog.entries.size()));
    }

    // 3) 文件不存在 → 有 error、不抛、entries 为空。
    {
        const dva::log::EventCatalog catalog = dva::log::load_event_catalog(
                std::string(DVA_TEST_TMP_DIR) + "/no-such-catalog.json");
        check(!catalog.ok() && catalog.entries.empty() && !catalog.error.empty(),
              "文件不存在时给出原因且不抛异常", catalog.error);
    }

    // 4) 损坏的 JSON → error 文案里带"解析失败"（界面直接显示它）。
    {
        const std::string path = write_file("log-events-broken.json", "{ this is not json");
        const dva::log::EventCatalog catalog = dva::log::load_event_catalog(path);
        check(!catalog.ok() && catalog.error.find("解析失败") != std::string::npos,
              "损坏的 JSON 被判为解析失败", catalog.error);
    }

    // 5) 缺 events 数组 → 明确报错，而不是"目录为空"。
    {
        const std::string path = write_file("log-events-no-array.json", "{\"version\":1}\n");
        const dva::log::EventCatalog catalog = dva::log::load_event_catalog(path);
        check(!catalog.ok() && catalog.error.find("events") != std::string::npos,
              "缺 events 数组时报出这一点", catalog.error);
    }

    // 6) events 是空数组 → 报"为空"。这跟"缺失"是两件事，文案不能混。
    {
        const std::string path = write_file("log-events-empty.json", "{\"events\":[]}\n");
        const dva::log::EventCatalog catalog = dva::log::load_event_catalog(path);
        check(!catalog.ok() && catalog.error.find("为空") != std::string::npos, "空目录报「为空」",
              catalog.error);
    }

    // 7) 真实目录（仓库里的 ops/log-events.json）：自动探测必须能找到它。
    //    找不到也算失败——那说明"沿可执行文件目录往上找"的层级不够。
    {
        const dva::log::EventCatalog catalog = dva::log::load_event_catalog();
        check(catalog.ok() && catalog.entries.size() >= 90,
              "默认路径能自动找到 ops/log-events.json",
              catalog.ok() ? std::to_string(catalog.entries.size()) + " 条" : catalog.error);
    }

    std::printf("log_event_catalog: %s (%d failure(s))\n", g_failures == 0 ? "PASS" : "FAIL",
                g_failures);
    return g_failures == 0 ? 0 : 1;
}
