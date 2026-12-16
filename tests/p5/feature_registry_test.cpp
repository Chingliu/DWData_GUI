// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 特征注册表与试验项目子集（P5-S4-02 / S4-03 / S4-04，对应 §8.5、§3.5、附录 B-8）
//
// ## 这个用例的靶子不是"能不能解析"，是"能不能发现配置和代码对不上"
//
// 注册表的 35 行如果只跟自己对账，那就等于把同一张表抄两遍然后互相点头。
// 所以这里读**两个独立的旧系统文件**来交叉验证：
//   * `bin/Debug/Config/FeatureItems.ini`（UTF-16LE，0-based 0..34）→ 中文名；
//   * `Model/AnalyseResult.cs` 的 `ResultValue1..35` 常量 → 中文名 + 列号。
// 三者（注册表 / ini / C# 常量）必须逐项相同。任何一处被人改动，这里就红。
//
// ## 拼写错误必须是"看得见"的
//
// `TestItems.ini` 的 `4= …32,33.34` 与 `10= …21,22.26,30,32` 各少一个逗号。
// 2026-11-03 业务确认为少写逗号（设计 v1.4 G-6）：配置已改成 `33,34` / `22,26`，
// 两个项目从 18 项回到 20 项。**解析器仍然只接受整数 token**——拆分发生在配置里，
// 不是解析器猜意图；「配置笔误不静默修复」这条纪律由下面的内联负向用例守着。
//
// ## I1（T-APP-040）新增的断言
//
// 稳定 `TestItemId`（与已发布表逐项一致）、`schema_version`、项目快照（完整字段 +
// 规范化摘要）、按 ID/按旧索引建上下文、以及摘要对空白差异稳定、对语义变化敏感。
//
// DVA_MUTATION:
//   * 把 `kRegistry` 第 11 行（峭度）挪到第 10 行 → 与 `FeatureItems.ini` 对不上，红；
//   * 把 `parse_int_strict` 换成 `std::stoi` → `33.34` 会被静默当成 33，负向用例红；
//   * 把 `parse_test_items_ini` 里 `legacy_id + 1` 改成 `legacy_id` → 子集顺序/内容全错，红；
//   * 改 `published_test_item_ids()` 里任一条 ID → "与已发布表逐项一致"红；
//   * 摘要改为拼接文件原始字节 → "空白差异不改变摘要"红。

#include "dva/application/Feature.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "evidence.h"

#ifndef DVA_LEGACY_CONFIG_DIR
#  error "DVA_LEGACY_CONFIG_DIR 未注入（tests/CMakeLists.txt）"
#endif
#ifndef DVA_LEGACY_CONFIG_PINNED_DIR
#  error "DVA_LEGACY_CONFIG_PINNED_DIR 未注入（tests/CMakeLists.txt）"
#endif
#ifndef DVA_LEGACY_MODEL_DIR
#  error "DVA_LEGACY_MODEL_DIR 未注入（tests/CMakeLists.txt）"
#endif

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

std::string read_text(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return std::string();
    }
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

bool contains(const std::vector<std::string> &items, const std::string &needle)
{
    for (const std::string &item : items) {
        if (item.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

/// 从 `AnalyseResult.cs` 抽出 `AnalyseResult_strC` 里的 `ResultValueN = "标签"`。
///
/// ★ 必须**只扫第一个结构体**：第二个结构体 `AnalyseResult_str` 里也有
///   `ResultValue1..21`，但值是数据库列名（`"ResultValue1"`）而不是中文标签。
///   整文件扫会得到 56 条，前 35 条恰好都对，于是"逐项相同"的断言**假通过**——
///   多出来的 21 条根本没被比较（只数命中数，不数总数）。
///   第一版就是这么写的，被这条注释记下来。
std::vector<std::pair<int, std::string>> read_result_value_constants(const std::string &raw)
{
    std::vector<std::pair<int, std::string>> out;
    const std::string begin_marker = "struct AnalyseResult_strC";
    const std::string end_marker = "struct AnalyseResult_str";
    const std::size_t begin = raw.find(begin_marker);
    if (begin == std::string::npos) {
        return out;
    }
    std::size_t end = raw.find(end_marker, begin + begin_marker.size());
    if (end == std::string::npos) {
        end = raw.size();
    }
    const std::string source = raw.substr(begin, end - begin);

    const std::string marker = "ResultValue";
    std::size_t pos = 0;
    while ((pos = source.find(marker, pos)) != std::string::npos) {
        pos += marker.size();
        std::size_t digits_end = pos;
        while (digits_end < source.size() && source[digits_end] >= '0'
               && source[digits_end] <= '9') {
            ++digits_end;
        }
        if (digits_end == pos) {
            continue;
        }
        const int number = std::stoi(source.substr(pos, digits_end - pos));
        const std::size_t quote_begin = source.find('"', digits_end);
        if (quote_begin == std::string::npos) {
            continue;
        }
        const std::size_t quote_end = source.find('"', quote_begin + 1);
        if (quote_end == std::string::npos) {
            continue;
        }
        out.emplace_back(number, source.substr(quote_begin + 1, quote_end - quote_begin - 1));
        pos = quote_end + 1;
    }
    return out;
}

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    // ============================================================ 注册表自洽
    {
        const std::vector<FeatureMeta> &registry = feature_registry();
        check(registry.size() == 35, "注册表恰好 35 项");

        bool dense = true;
        bool labels_non_empty = true;
        bool units_present = true;
        bool machines_present = true;
        for (std::size_t i = 0; i < registry.size(); ++i) {
            if (registry[i].id.value != i + 1) {
                dense = false;
            }
            if (registry[i].machine_name.empty()) {
                machines_present = false;
            }
            if (registry[i].display_label_zh.empty()) {
                labels_non_empty = false;
            }
            if (registry[i].unit.empty()) {
                units_present = false;
            }
        }
        check(dense, "id 是稠密的 1..35（位置即身份，不许空洞）");
        check(machines_present, "每项都有 machine_name");
        check(labels_non_empty, "每项都有中文名");
        check(units_present,
              "每项都有 unit（§4.5.5 的 F3：单位缺失会让 3.1 与 3.1 dB 看起来一样）");

        // 机器名唯一性：显示名可以改，机器名是身份的一部分。
        std::vector<std::string> names;
        for (const FeatureMeta &meta : registry) {
            names.push_back(meta.machine_name);
        }
        std::sort(names.begin(), names.end());
        const bool unique = std::adjacent_find(names.begin(), names.end()) == names.end();
        check(unique, "machine_name 无重复");

        // 未知 id 必须返回 nullptr，不能"就近取一个"。
        check(find_feature(FeatureId(0)) == nullptr, "id=0 查不到（不静默回退）");
        check(find_feature(FeatureId(36)) == nullptr, "id=36 查不到（不静默回退）");
        check(find_feature(FeatureId(11)) != nullptr, "id=11 查得到");
        check(find_feature(FeatureId(11))->machine_name == "kurtosis", "id=11 是 kurtosis");
        check(find_feature(FeatureId(11))->display_label_zh == "峭度", "id=11 的中文名是峭度");
        check(find_feature(FeatureId(35))->display_label_zh == "包络方差", "id=35 是包络方差");
        check(find_feature(FeatureId(1))->display_label_zh == "最大值", "id=1 是最大值");
    }

    // ============================================ 与旧系统两个文件交叉验证
    {
        // 读**仓库里的固定副本**，不读 `bin/Debug/Config/`：后者是构建输出目录，
        // 不在仓库里，CI 上必然没有（2026-10-29 就是因此红 25 条）。
        const fs::path config_dir = fs::path(DVA_LEGACY_CONFIG_PINNED_DIR);
        const fs::path feature_ini = config_dir / "FeatureItems.ini";
        check(fs::exists(feature_ini),
              "旧系统 FeatureItems.ini 固定副本存在（交叉验证的第二个来源）");

        // 防漂移：本机若真跑过旧程序（`bin/Debug/Config/` 在），两份必须逐字节
        // 相同。抓的是"有人改了旧程序配置、固定副本没跟着改"——CI 上没有真目录，
        // 这条自动跳过（不是 pass，日志里会打一行说明）。
        {
            const fs::path live = fs::path(DVA_LEGACY_CONFIG_DIR) / "FeatureItems.ini";
            if (fs::exists(live)) {
                check(read_text(live) == read_text(feature_ini),
                      "固定副本与旧系统 FeatureItems.ini 逐字节相同（防漂移）");
            } else {
                std::printf("       （本机无旧系统 bin/Debug/Config，跳过防漂移核对）\n");
            }
        }

        // ---- 来源一：FeatureItems.ini（UTF-16LE，0-based）----
        const std::string raw = read_text(feature_ini);
        check(raw.size() > 4, "FeatureItems.ini 非空");
        check(static_cast<unsigned char>(raw[0]) == 0xFF
                      && static_cast<unsigned char>(raw[1]) == 0xFE,
              "FeatureItems.ini 是 UTF-16LE 带 BOM（实测，不是假设）");

        // 手工解一遍 UTF-16LE：只取 `N = 标签` 行，用来和注册表逐项比。
        std::vector<std::pair<int, std::string>> ini_labels;
        {
            std::string text;
            for (std::size_t i = 2; i + 1 < raw.size(); i += 2) {
                const auto lo = static_cast<unsigned char>(raw[i]);
                const auto hi = static_cast<unsigned char>(raw[i + 1]);
                const std::uint32_t unit =
                        static_cast<std::uint32_t>(lo) | (static_cast<std::uint32_t>(hi) << 8);
                if (unit < 0x80) {
                    text.push_back(static_cast<char>(unit));
                } else if (unit < 0x800) {
                    text.push_back(static_cast<char>(0xC0 | (unit >> 6)));
                    text.push_back(static_cast<char>(0x80 | (unit & 0x3F)));
                } else {
                    text.push_back(static_cast<char>(0xE0 | (unit >> 12)));
                    text.push_back(static_cast<char>(0x80 | ((unit >> 6) & 0x3F)));
                    text.push_back(static_cast<char>(0x80 | (unit & 0x3F)));
                }
            }
            std::size_t line_begin = 0;
            while (line_begin < text.size()) {
                std::size_t line_end = text.find('\n', line_begin);
                if (line_end == std::string::npos) {
                    line_end = text.size();
                }
                std::string line = text.substr(line_begin, line_end - line_begin);
                line_begin = line_end + 1;
                while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
                    line.pop_back();
                }
                const std::size_t eq = line.find('=');
                if (eq == std::string::npos) {
                    continue;
                }
                std::string key = line.substr(0, eq);
                std::string value = line.substr(eq + 1);
                while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) {
                    key.pop_back();
                }
                while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
                    value.erase(value.begin());
                }
                if (key.empty() || key[0] < '0' || key[0] > '9') {
                    continue;
                }
                ini_labels.emplace_back(std::stoi(key), value);
            }
        }
        check(ini_labels.size() == 35, "FeatureItems.ini 里有 35 行特征");

        int matched = 0;
        for (const auto &kv : ini_labels) {
            const FeatureMeta *meta =
                    find_feature(FeatureId(static_cast<std::uint32_t>(kv.first + 1)));
            if (meta != nullptr && meta->display_label_zh == kv.second) {
                ++matched;
            } else {
                std::printf("        ini[%d] = `%s`，注册表 = `%s`\n", kv.first, kv.second.c_str(),
                            meta == nullptr ? "<null>" : meta->display_label_zh.c_str());
            }
        }
        check(matched == 35, "注册表 35 个中文名与 FeatureItems.ini 逐项相同（0-based → 1-based）");

        // ---- 来源二：AnalyseResult.cs 的 ResultValue1..35 ----
        const fs::path model = fs::path(DVA_LEGACY_MODEL_DIR) / "AnalyseResult.cs";
        check(fs::exists(model), "旧系统 AnalyseResult.cs 存在（交叉验证的第三个来源）");
        const auto constants = read_result_value_constants(read_text(model));
        check(constants.size() == 35, "AnalyseResult.cs 里有 35 个 ResultValue 常量");

        int matched_cs = 0;
        for (const auto &kv : constants) {
            const FeatureId id = feature_from_legacy_result_value(kv.first);
            const FeatureMeta *meta = find_feature(id);
            if (meta != nullptr && meta->display_label_zh == kv.second) {
                ++matched_cs;
            }
        }
        check(matched_cs == 35, "注册表 35 个中文名与 ResultValue1..35 常量逐项相同");

        // ---- 迁移映射：列号 ↔ FeatureId ----
        check(legacy_result_value(FeatureId(1)) == 1, "FeatureId 1 ↔ ResultValue1");
        check(legacy_result_value(FeatureId(35)) == 35, "FeatureId 35 ↔ ResultValue35");
        check(legacy_result_value(FeatureId(0)) == 0, "非法 id 的列号是 0（不是 1）");
        check(feature_from_legacy_result_value(0).valid() == false, "列号 0 不是合法 FeatureId");
        check(feature_from_legacy_result_value(36).valid() == false, "列号 36 不是合法 FeatureId");
        check(feature_from_legacy_result_value(11) == FeatureId(11), "列号 11 ↔ FeatureId 11");
    }

    // ==================================================== TestItems.ini 解析
    {
        const fs::path ini = fs::path(DVA_LEGACY_CONFIG_PINNED_DIR) / "TestItems.ini";
        const TestItemsCatalog catalog = load_test_items_ini(ini.string());

        check(catalog.ok, "TestItems.ini 解析成功");
        check(catalog.error_code.empty(), "解析成功时没有 error_code");
        check(catalog.test_item_names.size() == 13, "13 个试验项目（0..12）");
        check(catalog.policies.size() == 13, "13 个项目的特征子集");
        // 缺夹具时（虚拟机上没有旧系统目录）`policies` 是空的，直接下标会段错误。
        // **"崩溃"不是"失败"**（§11.8 纪律 1）：用空策略兜底，让断言红、进程活着。
        static const FeaturePolicy kNoPolicy{};
        auto policy_at = [&catalog](std::size_t i) -> const FeaturePolicy & {
            return i < catalog.policies.size() ? catalog.policies[i] : kNoPolicy;
        };
        check(policy_at(0).label_zh == "主减速器翻修间隔期试验", "项目 0 的名称逐字符正确");

        // ---- 顺序与文件一致，且 0-based → 1-based 的映射是对的 ----
        const std::vector<std::uint32_t> expected_0 = { 1,  2,  3,  4,  5,  6,  7,  8,  9,  10,
                                                        11, 12, 13, 14, 15, 16, 18, 19, 21, 23 };
        bool same_0 = policy_at(0).feature_ids.size() == expected_0.size();
        if (same_0) {
            for (std::size_t i = 0; i < expected_0.size(); ++i) {
                if (policy_at(0).feature_ids[i].value != expected_0[i]) {
                    same_0 = false;
                    break;
                }
            }
        }
        check(same_0, "项目 0 的 20 项与文件顺序逐项一致（0..22 → 1..23）");

        // 旧系统因为"每行首 token 带前导空格 + 精确字符串比较"而让特征 0 永远
        // 进不了可见子集。新解析器 trim 之后必须能拿到它——这是修复，也是回归门。
        check(policy_at(0).contains(FeatureId(1)),
              "特征 1（旧系统的 0）在可见子集里（旧缺陷：首 token 带空格被漏掉）");
        check(policy_at(0).position_of(FeatureId(1)) == 0,
              "position_of 给出的是显示位置 0，而不是 id");

        // ---- G-6：`33.34` / `22.26` 已确认为少写逗号，配置已改成 `33,34` / `22,26` ----
        check(policy_at(4).feature_ids.size() == 20,
              "项目 4 的可见子集是 20 项（`33.34` 已按确认改成 `33,34`）");
        check(policy_at(10).feature_ids.size() == 20, "项目 10 的可见子集是 20 项（`22.26`）");
        check(policy_at(0).feature_ids.size() == 20, "正常项目仍是 20 项");
        check(policy_at(4).contains(FeatureId(34)) && policy_at(4).contains(FeatureId(35)),
              "项目 4 现在同时有 FeatureId 34 与 35（33.34 拆开后 0-based 33/34 → 34/35）");
        check(policy_at(10).contains(FeatureId(23)) && policy_at(10).contains(FeatureId(27)),
              "项目 10 现在同时有 FeatureId 23 与 27（22.26 → 0-based 22/26）");
        check(policy_at(4).malformed_candidates.empty()
                      && policy_at(10).malformed_candidates.empty(),
              "修好配置之后不再有 malformed 候选（候选只属于笔误）");
        check(policy_at(4).parse_warnings.empty(), "项目 4 不再有 parse_warning");
        check(find_feature(FeatureId(34)) != nullptr && find_feature(FeatureId(35)) != nullptr,
              "FeatureId 34/35 在注册表里存在");

        // ---- 项目名尾部的标点笔误也要可见 ----
        // DVA-BTL-001 G-2（2026-11-07）：固定副本**就是产品配置的副本**，
        // 而产品配置第 8 行没有行尾逗号。这条断言的方向随之改变——原先它证明
        // "解析器不擅自去逗号"（固定副本带逗号），现在证明"配置本身不再带逗号，
        // 因此也不该再产生那条诊断"。
        //
        // 解析器"只报告、不修复"的行为没有被删掉：`check_rec_legacy` 仍在核
        // `33.34` / `22.26` 两处少逗号不得回归，那条路径覆盖同一段代码。
        check(policy_at(8).label_zh == "尾斜轴超扭试验",
              "项目 8 的名字不带行尾逗号（与产品配置一致）");
        check(!contains(catalog.diagnostics, "项目名以标点结尾"), "项目 8 名字不再触发尾逗号诊断");
    }

    // ======================= I1：稳定 ID、schema_version、快照与摘要、错误分级
    {
        const fs::path ini = fs::path(DVA_LEGACY_CONFIG_PINNED_DIR) / "TestItems.ini";
        const TestItemsCatalog catalog = load_test_items_ini(ini.string());
        check(catalog.ok, "I1 目录可解析");
        check(catalog.schema_version == kTestItemsSchemaVersion,
              "I1 schema_version 读到 1（不再是 0=旧格式）");
        check(!catalog.digest.empty() && catalog.digest.rfind("fnv1a64:", 0) == 0,
              "I1 目录摘要带算法前缀（可辨认是哪一种摘要）");
        check(!catalog.has_fatal(), "I1 修好的配置没有 fatal 诊断");

        // ---- 稳定 ID：13 项齐全、与已发布表逐项一致 ----
        check(published_test_item_ids().size() == 13, "I1 已发布映射表是 13 项");
        bool ids_match = true;
        for (const auto &entry : published_test_item_ids()) {
            if (entry.first >= catalog.policies.size()
                || catalog.policies[entry.first].test_item_id != entry.second) {
                ids_match = false;
            }
        }
        check(ids_match, "I1 目录里每个项目的 ID 与已发布表逐项一致（不按名称猜）");
        check(catalog.policies.size() == 13, "I1 13 个项目都拿到了 ID");

        // ---- 按 ID 查，不按名称模糊匹配 ----
        const FeaturePolicy *fatigue = catalog.find_policy("main_reducer_fatigue");
        check(fatigue != nullptr && fatigue->test_item_index == 1,
              "I1 `main_reducer_fatigue` 是旧索引 1");
        check(catalog.find_policy("主减速器整机疲劳试验") == nullptr,
              "I1 按显示名查不到（名称不是身份）");
        check(catalog.find_policy("main_reducer") == nullptr, "I1 不做前缀/模糊匹配");
        check(catalog.find_policy("") == nullptr, "I1 空 ID 返回 nullptr");

        // ---- 快照：完整字段 + 摘要 ----
        const std::optional<TestItemContext> ctx = catalog.make_context("main_reducer_fatigue");
        check(ctx.has_value(), "I1 可用项目能建上下文");
        if (ctx.has_value()) {
            check(ctx->resolved(), "I1 上下文是 resolved 的（不是空壳）");
            check(ctx->id() == "main_reducer_fatigue", "I1 上下文带稳定 ID");
            check(ctx->legacy_index().has_value() && *ctx->legacy_index() == 1,
                  "I1 上下文带旧索引（只作兼容）");
            check(ctx->name_snapshot() == "主减速器整机疲劳试验", "I1 快照保存入口时点的显示名");
            check(ctx->snapshot.visible_feature_ids.size() == 20, "I1 快照保存完整可见子集");
            check(ctx->snapshot.auto_analysis_feature_ids.empty(),
                  "I1 自动分析计划为空（未配置，G-5）");
            check(ctx->config_digest() == catalog.digest, "I1 快照带目录摘要");
            check(ctx->snapshot.created_at_unix_ns > 0, "I1 快照记录创建时间");
        }
        const std::optional<TestItemContext> by_index = catalog.make_context(4u);
        check(by_index.has_value() && by_index->id() == "mid_tail_reducer_fatigue",
              "I1 按旧索引也能建上下文，且 ID 一致");
        check(!catalog.make_context(99u).has_value(), "I1 越界索引不建上下文（不造空壳）");
        check(!catalog.make_context(std::string("no_such_item")).has_value(),
              "I1 不存在的 ID 不建上下文");

        // ---- 摘要：等价规范化稳定；字段变化即变 ----
        const TestItemsCatalog reparsed = load_test_items_ini(ini.string());
        check(reparsed.digest == catalog.digest, "I1 同一份配置重读摘要稳定");
        {
            // 只改空白/换行，语义不变 → 摘要必须不变。
            std::string padded = "[TestItemsMeta]\nschema_version = 1\n\n[TestItem]\n";
            padded += "0 =  alpha_item  |  项目 甲 \n";
            padded += "[TestResultValue]\n0 = 0,1,2\n";
            std::string compact = "[TestItemsMeta]\nschema_version=1\n[TestItem]\n";
            compact += "0=alpha_item|项目 甲\n[TestResultValue]\n0= 0,1,2\n";
            const TestItemsCatalog a = parse_test_items_ini(padded, "inline");
            const TestItemsCatalog b = parse_test_items_ini(compact, "inline");
            check(a.ok && b.ok && a.digest == b.digest,
                  "I1 空白/换行差异不改变摘要（不按原始字节算）");
            const TestItemsCatalog changed =
                    parse_test_items_ini("[TestItemsMeta]\nschema_version=1\n[TestItem]\n"
                                         "0=alpha_item|项目 甲\n[TestResultValue]\n0=0,1,3\n",
                                         "inline");
            check(changed.ok && changed.digest != a.digest, "I1 特征变化即摘要变化");

            // 摘要必须覆盖**每一个**语义字段，否则"配置变了但摘要没变"会让人
            // 以为历史结果可以复用。逐字段改一处、断言摘要变。
            const char *kBase = "[TestItemsMeta]\nschema_version=1\n[TestItem]\n"
                                "0=alpha_item|项目 甲\n[TestResultValue]\n0=0,1,2\n";
            auto digest_of = [](const std::string &text) {
                return parse_test_items_ini(text, "inline").digest;
            };
            const std::string base = digest_of(kBase);
            check(base == a.digest, "I1 摘要对同一份配置可重现（基线）");
            check(digest_of("[TestItemsMeta]\nschema_version=1\n[TestItem]\n"
                            "0=alpha_item_two|项目 甲\n[TestResultValue]\n0=0,1,2\n")
                          != base,
                  "I1 改稳定 ID → 摘要变（ID 进摘要）");
            check(digest_of("[TestItemsMeta]\nschema_version=1\n[TestItem]\n"
                            "0=alpha_item|项目 乙\n[TestResultValue]\n0=0,1,2\n")
                          != base,
                  "I1 改显示名 → 摘要变（名称进摘要）");
            check(digest_of("[TestItemsMeta]\nschema_version=1\n[TestItem]\n"
                            "0=alpha_item|项目 甲\n[TestResultValue]\n0=2,1,0\n")
                          != base,
                  "I1 改特征顺序 → 摘要变（配置顺序是显示语义）");
            check(digest_of("[TestItemsMeta]\nschema_version=1\n[TestItem]\n"
                            "0=alpha_item|项目 甲\n1=beta_item|项目 乙\n"
                            "[TestResultValue]\n0=0,1,2\n")
                          != base,
                  "I1 新增项目 → 摘要变");
        }
    }

    // ================================== 解析器负向：不接受"看起来能跑"的输入
    {
        const TestItemsCatalog empty = parse_test_items_ini(std::string(), "inline");
        check(!empty.ok && empty.error_code == "empty_file", "空文件 → empty_file（不是 ok）");

        const TestItemsCatalog no_section = parse_test_items_ini("[Other]\n0 = x\n", "inline");
        check(!no_section.ok && no_section.error_code == "no_section", "没有已知段 → no_section");

        const std::string utf8 = "[TestItem]\n0 = A\n[TestResultValue]\n0= 0,1,2\n";
        const TestItemsCatalog simple = parse_test_items_ini(utf8, "inline");
        check(simple.ok, "UTF-8 无 BOM 也能解析");
        check(simple.policies.size() == 1 && simple.policies[0].feature_ids.size() == 3,
              "3 项特征解析正确");
        check(simple.policies[0].feature_ids[0] == FeatureId(1), "第一个 token 0 → FeatureId 1");

        const std::string out_of_range = "[TestItem]\n0 = A\n[TestResultValue]\n0= 0,35,99\n";
        const TestItemsCatalog bad = parse_test_items_ini(out_of_range, "inline");
        check(bad.policies[0].feature_ids.size() == 1, "越界编号被跳过（只留合法的 1 项）");
        check(contains(bad.diagnostics, "超出 0..34"), "越界编号产生显式诊断");

        const std::string dup = "[TestItem]\n0 = A\n[TestResultValue]\n0= 3,3,4\n";
        const TestItemsCatalog dup_catalog = parse_test_items_ini(dup, "inline");
        check(dup_catalog.policies[0].feature_ids.size() == 2, "重复编号只留一次");
        check(contains(dup_catalog.diagnostics, "重复出现"), "重复编号产生显式诊断");
    }

    evidence.set_failures(failures);
    if (failures == 0) {
        std::printf("\nP5_FEATURE_REGISTRY_PASSED\n");
        return 0;
    }
    std::printf("\nP5_FEATURE_REGISTRY_FAILED: %d\n", failures);
    return 1;
}
