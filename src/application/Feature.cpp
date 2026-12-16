// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 特征子集与注册表（P5-S0-10 / S4-02 / S4-03，对应 §3.5 / §8.5 / T-APP-014 / T-APP-028）
//
// `position_of()` 只服务显示排序。旧系统 `FormResultRecord.cs:1183` 用可见子集
// 下标当列号，12/13 个项目读错——所以这里**只提供 id → 位置**这一个方向，
// 反向（位置 → id）由调用方显式取 `feature_ids[position]`，不可能"顺手"当列号。
//
// ## 注册表的两个来源互证
//
// `FeatureItems.ini`（UTF-16LE，0-based 0..34）与 `Model/AnalyseResult.cs` 的
// `ResultValue1..35` 常量是两个**独立**文件，内容逐项相同。任何一个被人改错，
// 另一个不会跟着变——所以"第 11 项是峭度"这句话有两个出处，不是口口相传。
//
// ## 解析器不"修复"配置
//
// `4= …32,33.34` / `10= …21,22.26,30,32` 两处少逗号，各丢 2 个特征。把
// `33.34` 拆成 33 和 34 是**猜意图**：也可能本意是写 `33,34`，也可能本意是
// 删掉 33 只留 34。猜错的代价是"某一项特征被算了但项目不需要"，没人会发现。
// 所以这里只报告，不恢复。

#include "dva/application/Feature.h"

#include "dva/application/PathText.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace dva {
namespace application {
namespace {

struct RegistryRow
{
    const char *machine_name;
    const char *label_zh;
    const char *unit;
};

/// 35 行，顺序即 `FeatureId`。**不要按字母序重排**：id 是身份，位置是历史。
/// 标签逐字取自 `FeatureItems.ini`（去掉了第 7 行末尾的填充空格，与
/// `AnalyseResult.cs` 的 `ResultValue8` 常量一致）。
const RegistryRow kRegistry[35] = {
    { "max", "最大值", "input" },
    { "min", "最小值", "input" },
    { "peak", "峰值", "input" },
    { "peak_to_peak", "峰峰值", "input" },
    { "mean", "均值", "input" },
    { "abs_mean", "绝对平均值(平均幅值)", "input" },
    { "root_amplitude", "方根幅值", "input" },
    { "variance", "方差", "input^2" },
    { "std_dev", "标准差", "input" },
    { "rms", "有效值(均方根)", "input" },
    { "kurtosis", "峭度", "1" },
    { "skewness", "偏度", "1" },
    { "waveform_factor", "波形因子", "1" },
    { "crest_factor", "峰值因子", "1" },
    { "impulse_factor", "脉冲因子", "1" },
    { "clearance_factor", "裕度因子", "1" },
    { "rms_amplitude_slope", "均方根振幅倾斜", "1" },
    { "mean_freq", "平均频率", "Hz" },
    { "centroid_freq", "重心频率", "Hz" },
    { "rms_freq", "频率均方根", "Hz" },
    { "std_freq", "频率标准差", "Hz" },
    { "interquartile_range", "四分位距", "input" },
    { "permutation_entropy", "排列熵", "1" },
    { "amplitude_moment_8", "八阶振幅矩", "1" },
    { "amplitude_moment_6", "六阶振幅矩", "1" },
    { "frequency_moment_4", "四阶频率矩", "1" },
    { "frequency_moment_0", "零阶频率矩", "1" },
    { "frequency_shape_factor", "频率形状因子", "1" },
    { "normalized_power_4", "四阶归一化功率", "1" },
    { "nkpev", "归一化峰度预测误差方差", "1" },
    { "gini", "基尼系数", "1" },
    { "peak_valley_count", "谷峰计数", "count" },
    { "zero_crossing_rate", "过零率", "1" },
    { "rolloff_freq", "滚降点频率", "Hz" },
    { "envelope_variance", "包络方差", "input^2" },
};

// ------------------------------------------------------------------ 编码

/// 码点 → UTF-8。
void append_utf8(std::string *out, std::uint32_t cp)
{
    if (cp < 0x80) {
        out->push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out->push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

/// UTF-16 码元序列 → UTF-8。代理对按标准合并；落单的代理项替换成 U+FFFD，
/// **不静默丢字符**（丢一个字符会让中文项目名少一个字，而界面看起来"只是短了"）。
std::string utf16_to_utf8(const std::string &raw, std::size_t start, bool little_endian)
{
    std::string out;
    out.reserve(raw.size());
    const std::size_t n = raw.size();
    const auto unit_at = [&raw, little_endian](std::size_t i) {
        const auto a = static_cast<unsigned char>(raw[i]);
        const auto b = static_cast<unsigned char>(raw[i + 1]);
        return little_endian
                ? (static_cast<std::uint32_t>(a) | (static_cast<std::uint32_t>(b) << 8))
                : (static_cast<std::uint32_t>(b) | (static_cast<std::uint32_t>(a) << 8));
    };
    std::size_t i = start;
    while (i + 1 < n) {
        const std::uint32_t unit = unit_at(i);
        i += 2;
        std::uint32_t cp = unit;
        if (unit >= 0xD800 && unit <= 0xDBFF) {
            if (i + 1 < n) {
                const std::uint32_t next = unit_at(i);
                if (next >= 0xDC00 && next <= 0xDFFF) {
                    cp = 0x10000 + ((unit - 0xD800) << 10) + (next - 0xDC00);
                    i += 2;
                } else {
                    cp = 0xFFFD;
                }
            } else {
                cp = 0xFFFD;
            }
        } else if (unit >= 0xDC00 && unit <= 0xDFFF) {
            cp = 0xFFFD;
        }
        append_utf8(&out, cp);
    }
    return out;
}

// ------------------------------------------------------------------ 文本工具

std::string trim(const std::string &text)
{
    std::size_t begin = 0;
    std::size_t end = text.size();
    const auto is_space = [](unsigned char ch) {
        return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
    };
    while (begin < end && is_space(static_cast<unsigned char>(text[begin]))) {
        ++begin;
    }
    while (end > begin && is_space(static_cast<unsigned char>(text[end - 1]))) {
        --end;
    }
    return text.substr(begin, end - begin);
}

std::vector<std::string> split_lines(const std::string &text)
{
    std::vector<std::string> lines;
    std::string current;
    for (const char ch : text) {
        if (ch == '\n') {
            lines.push_back(trim(current));
            current.clear();
            continue;
        }
        current.push_back(ch);
    }
    if (!current.empty()) {
        lines.push_back(trim(current));
    }
    return lines;
}

/// 严格整数：只接受可选负号 + 数字。
///
/// **不用 `std::stoi`**：它在 `"33.34"` 上返回 33 而不报错——那正是"静默取一半"，
/// 也就是旧系统丢掉特征 34 的方式。判据必须比库函数更严。
/// 稳定 ID 的字面规则：小写字母/数字，下划线或连字符分隔，首尾必须是字母数字。
/// **不接受中文、空格、点号**——ID 是跨表外键，不是给人读的名字。
bool is_valid_test_item_id(const std::string &id)
{
    if (id.empty() || id.size() > 64) {
        return false;
    }
    bool prev_separator = true; // 首字符不许是分隔符
    for (const char ch : id) {
        const bool lower = ch >= 'a' && ch <= 'z';
        const bool digit = ch >= '0' && ch <= '9';
        const bool separator = ch == '_' || ch == '-';
        if (separator) {
            if (prev_separator) {
                return false;
            }
            prev_separator = true;
            continue;
        }
        if (!lower && !digit) {
            return false;
        }
        prev_separator = false;
    }
    return !prev_separator; // 尾字符不许是分隔符
}

/// FNV-1a 64。摘要只做"是不是同一份配置"的比对，不需要抗碰撞强度；
/// 选它是因为跨平台结果稳定、没有库依赖、实现只有五行。
std::uint64_t fnv1a64(const std::string &text)
{
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    for (const unsigned char ch : text) {
        hash ^= static_cast<std::uint64_t>(ch);
        hash *= 0x100000001b3ULL;
    }
    return hash;
}

std::string to_hex64(std::uint64_t value)
{
    static const char kDigits[] = "0123456789abcdef";
    std::string out(16, '0');
    for (int i = 15; i >= 0; --i) {
        out[static_cast<std::size_t>(i)] = kDigits[value & 0xF];
        value >>= 4;
    }
    return out;
}

bool parse_int_strict(const std::string &token, int *out)
{
    if (token.empty()) {
        return false;
    }
    std::size_t i = 0;
    bool negative = false;
    if (token[0] == '-') {
        negative = true;
        i = 1;
        if (token.size() == 1) {
            return false;
        }
    }
    for (std::size_t k = i; k < token.size(); ++k) {
        if (token[k] < '0' || token[k] > '9') {
            return false;
        }
    }
    const int value = std::stoi(token.substr(i));
    *out = negative ? -value : value;
    return true;
}

} // namespace

// ------------------------------------------------------------------ 注册表

const std::vector<FeatureMeta> &feature_registry()
{
    // 函数内静态：C++17 保证线程安全初始化，且不依赖全局构造顺序。
    static const std::vector<FeatureMeta> registry = []() {
        std::vector<FeatureMeta> rows;
        rows.reserve(35);
        for (std::uint32_t i = 0; i < 35; ++i) {
            FeatureMeta meta;
            meta.id = FeatureId(i + 1);
            meta.machine_name = kRegistry[i].machine_name;
            meta.display_label_zh = kRegistry[i].label_zh;
            meta.unit = kRegistry[i].unit;
            meta.axis_kind = "time";
            meta.metadata_version = "1";
            rows.push_back(meta);
        }
        return rows;
    }();
    return registry;
}

const FeatureMeta *find_feature(FeatureId id) noexcept
{
    if (!id.valid()) {
        return nullptr;
    }
    const std::vector<FeatureMeta> &registry = feature_registry();
    return &registry[static_cast<std::size_t>(id.value - 1)];
}

int legacy_result_value(FeatureId id) noexcept
{
    return id.valid() ? static_cast<int>(id.value) : 0;
}

FeatureId feature_from_legacy_result_value(int column) noexcept
{
    if (column < 1 || column > 35) {
        return FeatureId{};
    }
    return FeatureId(static_cast<std::uint32_t>(column));
}

// ------------------------------------------------------------------ FeaturePolicy

bool FeaturePolicy::contains(FeatureId id) const noexcept
{
    for (const FeatureId &candidate : feature_ids) {
        if (candidate == id) {
            return true;
        }
    }
    return false;
}

int FeaturePolicy::position_of(FeatureId id) const noexcept
{
    for (std::size_t i = 0; i < feature_ids.size(); ++i) {
        if (feature_ids[i] == id) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

// ------------------------------------------------------------------ 稳定 ID 表

const std::vector<std::pair<std::uint32_t, TestItemId>> &published_test_item_ids()
{
    // 顺序即 legacy_index。**已发布的 ID 永不修改**：改一个字符串就是把历史结果
    // 挂到另一个项目上，而且不会有任何报错（设计 §2.3 / G-4）。
    static const std::vector<std::pair<std::uint32_t, TestItemId>> table = {
        { 0, "main_reducer_overhaul_interval" },
        { 1, "main_reducer_fatigue" },
        { 2, "main_reducer_dry_run" },
        { 3, "mid_tail_reducer_overhaul_interval" },
        { 4, "mid_tail_reducer_fatigue" },
        { 5, "mid_tail_reducer_dry_run" },
        { 6, "tail_horizontal_shaft_overtorque" },
        { 7, "tail_horizontal_shaft_critical_speed" },
        { 8, "tail_inclined_shaft_overtorque" },
        { 9, "tail_inclined_shaft_critical_speed" },
        { 10, "tail_horizontal_shaft_ballistic" },
        { 11, "input_stage_operation" },
        { 12, "planetary_gear_operation" },
    };
    return table;
}

namespace {

/// 上表里按旧索引查稳定 ID；查不到返回空串。
TestItemId published_id_for(std::uint32_t legacy_index)
{
    for (const auto &entry : published_test_item_ids()) {
        if (entry.first == legacy_index) {
            return entry.second;
        }
    }
    return std::string();
}

} // namespace

// ------------------------------------------------------------------ TestItems.ini

TestItemsCatalog parse_test_items_ini(const std::string &raw_bytes, const std::string &source)
{
    TestItemsCatalog catalog;
    catalog.source = source;

    if (raw_bytes.size() < 2) {
        catalog.error_code = "empty_file";
        catalog.error_message =
                "TestItems.ini 为空（" + std::to_string(raw_bytes.size()) + " 字节）";
        return catalog;
    }

    std::string text;
    const auto b0 = static_cast<unsigned char>(raw_bytes[0]);
    const auto b1 = static_cast<unsigned char>(raw_bytes[1]);
    if (b0 == 0xFF && b1 == 0xFE) {
        text = utf16_to_utf8(raw_bytes, 2, true);
    } else if (b0 == 0xFE && b1 == 0xFF) {
        text = utf16_to_utf8(raw_bytes, 2, false);
    } else if (b0 == 0xEF && b1 == 0xBB) {
        text = raw_bytes.substr(3); // UTF-8 BOM
    } else if (raw_bytes.size() >= 4 && raw_bytes[1] == '\0' && raw_bytes[3] == '\0') {
        // 无 BOM 的 UTF-16LE（记事本另存的情况）：ASCII 字符的高字节恒为 0。
        text = utf16_to_utf8(raw_bytes, 0, true);
    } else {
        text = raw_bytes;
    }

    std::vector<std::pair<int, std::string>> item_names; // (index, 显示名)
    std::vector<std::pair<int, std::string>> item_ids; // (index, 稳定 ID；可缺)
    std::vector<std::pair<int, std::string>> item_features; // (index, raw list)
    std::vector<int> feature_lines;
    std::vector<int> item_lines;

    const auto report = [&catalog](ConfigSeverity severity, int line_no, std::string message,
                                   std::optional<std::uint32_t> index = std::nullopt) {
        ConfigDiagnostic issue;
        issue.severity = severity;
        issue.message = std::move(message);
        issue.line = line_no;
        issue.test_item_index = index;
        catalog.issues.push_back(std::move(issue));
        catalog.diagnostics.push_back(catalog.issues.back().message);
        if (severity == ConfigSeverity::kFatal) {
            catalog.ok = false;
        }
    };

    enum class Section { kNone, kMeta, kTestItem, kTestResultValue };
    Section section = Section::kNone;

    const std::vector<std::string> lines = split_lines(text);
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const std::string &line = lines[i];
        const int line_no = static_cast<int>(i + 1);
        if (line.empty() || line[0] == ';' || line[0] == '#') {
            continue;
        }
        if (line.front() == '[' && line.back() == ']') {
            const std::string name = line.substr(1, line.size() - 2);
            if (name == "TestItemsMeta") {
                section = Section::kMeta;
            } else if (name == "TestItem") {
                section = Section::kTestItem;
            } else if (name == "TestResultValue") {
                section = Section::kTestResultValue;
            } else {
                section = Section::kNone;
            }
            continue;
        }
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos) {
            report(ConfigSeverity::kWarning, line_no,
                   "第 " + std::to_string(line_no) + " 行不是 key=value：" + line);
            continue;
        }
        const std::string key = trim(line.substr(0, eq));
        const std::string value = trim(line.substr(eq + 1));

        if (section == Section::kMeta) {
            if (key != "schema_version") {
                report(ConfigSeverity::kWarning, line_no,
                       "第 " + std::to_string(line_no) + " 行的 [TestItemsMeta] 键未知，已忽略："
                               + key);
                continue;
            }
            int version = 0;
            if (!parse_int_strict(value, &version) || version <= 0) {
                report(ConfigSeverity::kFatal, line_no,
                       "第 " + std::to_string(line_no) + " 行的 schema_version 不是正整数：`"
                               + value + "`");
                catalog.error_code = "bad_schema_version";
                catalog.error_message = "schema_version 不是正整数：" + value;
                continue;
            }
            catalog.schema_version = static_cast<std::uint32_t>(version);
            continue;
        }

        int index = 0;
        if (!parse_int_strict(key, &index) || index < 0) {
            report(ConfigSeverity::kWarning, line_no,
                   "第 " + std::to_string(line_no) + " 行的键不是非负整数：" + key);
            continue;
        }
        if (section == Section::kTestItem) {
            const std::size_t bar = value.find(kTestItemIdSeparator);
            if (bar == std::string::npos) {
                item_names.emplace_back(index, value);
            } else {
                item_ids.emplace_back(index, trim(value.substr(0, bar)));
                item_names.emplace_back(index, trim(value.substr(bar + 1)));
            }
            item_lines.push_back(line_no);
            const std::string &name = item_names.back().second;
            if (!name.empty() && (name.back() == ',' || name.back() == ';')) {
                report(ConfigSeverity::kWarning, line_no,
                       "第 " + std::to_string(line_no) + " 行的项目名以标点结尾：`" + name
                               + "`（配置笔误，名字会按原样显示）",
                       static_cast<std::uint32_t>(index));
            }
        } else if (section == Section::kTestResultValue) {
            item_features.emplace_back(index, value);
            feature_lines.push_back(line_no);
        } else {
            report(ConfigSeverity::kWarning, line_no,
                   "第 " + std::to_string(line_no) + " 行不在任何已知段内，已忽略：" + key);
        }
    }

    // schema_version：0 表示旧格式（没有 [TestItemsMeta]），照常可用；
    // 非 0 且主版本不认识 → fatal。只在 `0.x` 里演进时不升 major。
    if (catalog.schema_version != 0 && catalog.schema_version != kTestItemsSchemaVersion) {
        report(ConfigSeverity::kFatal, 0,
               "TestItems.ini 的 schema_version=" + std::to_string(catalog.schema_version)
                       + " 不是本程序认识的版本（支持 " + std::to_string(kTestItemsSchemaVersion)
                       + "）");
        catalog.error_code = "unsupported_schema_version";
        catalog.error_message =
                "不支持的 schema_version：" + std::to_string(catalog.schema_version);
    }

    if (item_names.empty() && item_features.empty()) {
        catalog.error_code = "no_section";
        catalog.error_message = "TestItems.ini 里没有 [TestItem] / [TestResultValue] 段";
        return catalog;
    }

    // ---- [TestItem] → 名称表（按索引定位；索引空洞显式报出来）----
    int max_item = -1;
    for (const auto &kv : item_names) {
        max_item = std::max(max_item, kv.first);
    }
    // 先转再 `+ 1`：`max_item` 是 int，`max_item + 1` 在 `INT_MAX` 上会溢出（UB），
    // 而 `static_cast<std::size_t>(-1) + 1` 按无符号回绕恰好是 0——空表的正确结果。
    // 写成 `static_cast<std::size_t>(max_item + 1)` 是"加宽位置错"
    // （tidy 的 bugprone-misplaced-widening-cast），既没消除溢出也没表达意图。
    catalog.test_item_names.assign(static_cast<std::size_t>(max_item) + 1, std::string());
    for (const auto &kv : item_names) {
        catalog.test_item_names[static_cast<std::size_t>(kv.first)] = kv.second;
    }
    for (std::size_t i = 0; i < catalog.test_item_names.size(); ++i) {
        if (catalog.test_item_names[i].empty()) {
            report(ConfigSeverity::kFatal, 0,
                   "项目索引 " + std::to_string(i) + " 没有名称（[TestItem] 里缺这一行）",
                   static_cast<std::uint32_t>(i));
            catalog.error_code = "missing_name";
            catalog.error_message = "项目 " + std::to_string(i) + " 没有名称";
        }
    }

    // ---- [TestResultValue] → 每个项目的可见子集；同时定稳定 ID ----
    catalog.policies.resize(catalog.test_item_names.size());
    std::vector<TestItemId> declared_ids(catalog.test_item_names.size());
    for (const auto &kv : item_ids) {
        const std::size_t i = static_cast<std::size_t>(kv.first);
        if (i < declared_ids.size()) {
            declared_ids[i] = kv.second;
        }
    }
    for (std::size_t i = 0; i < catalog.policies.size(); ++i) {
        FeaturePolicy &policy = catalog.policies[i];
        policy.test_item_index = static_cast<std::uint32_t>(i);
        policy.label_zh = catalog.test_item_names[i];

        // 稳定 ID 的来源：INI 里显式写的 > 已发布的映射表 > 没有（→ item-fatal）。
        // 缺失 ID 的代价是"这个项目不能被选"，而不是"随便给它编一个"。
        TestItemId id = declared_ids[i];
        if (id.empty() && !catalog.test_item_names[i].empty()) {
            id = published_id_for(static_cast<std::uint32_t>(i));
        }
        if (id.empty()) {
            // 只有"有名字但没 ID"才是这个项目的错；索引空洞（没有名字）已经在
            // 上面按 fatal 报过，这里不再重复报一遍同样的病。
            policy.state = TestItemState::kItemFatal;
            if (!catalog.test_item_names[i].empty()) {
                report(ConfigSeverity::kItemFatal, 0,
                       "项目 " + std::to_string(i) + "（" + catalog.test_item_names[i]
                               + "）没有稳定 ID，且不在已发布映射表里",
                       static_cast<std::uint32_t>(i));
            }
        } else if (!is_valid_test_item_id(id)) {
            report(ConfigSeverity::kItemFatal, 0,
                   "项目 " + std::to_string(i) + " 的稳定 ID `" + id
                           + "` 不是合法字面（小写字母/数字/下划线/连字符）",
                   static_cast<std::uint32_t>(i));
            policy.state = TestItemState::kItemFatal;
            id.clear();
        }
        policy.test_item_id = id;
    }

    // 重复 ID 是 fatal：身份一重，「按 ID 找项目」就没有唯一答案。
    // 重复 legacy_index 在语法上不可能（INI 靠行键下标定位），所以只查 ID。
    {
        std::vector<std::string> seen;
        for (const FeaturePolicy &policy : catalog.policies) {
            if (policy.test_item_id.empty()) {
                continue;
            }
            if (std::find(seen.begin(), seen.end(), policy.test_item_id) != seen.end()) {
                report(ConfigSeverity::kFatal, 0,
                       "稳定 ID `" + policy.test_item_id + "` 重复出现（项目 "
                               + std::to_string(policy.test_item_index) + "）",
                       policy.test_item_index);
                catalog.error_code = "duplicate_test_item_id";
                catalog.error_message = "重复的 TestItemId：" + policy.test_item_id;
            } else {
                seen.push_back(policy.test_item_id);
            }
        }
    }

    for (std::size_t k = 0; k < item_features.size(); ++k) {
        const int index = item_features[k].first;
        const int line_no = feature_lines[k];
        if (index < 0 || static_cast<std::size_t>(index) >= catalog.policies.size()) {
            report(ConfigSeverity::kWarning, line_no,
                   "第 " + std::to_string(line_no) + " 行的项目索引 " + std::to_string(index)
                           + " 没有对应的 [TestItem] 条目，整行忽略");
            continue;
        }
        FeaturePolicy &policy = catalog.policies[static_cast<std::size_t>(index)];

        std::vector<std::string> tokens;
        std::string current;
        for (const char ch : item_features[k].second) {
            if (ch == ',') {
                tokens.push_back(trim(current));
                current.clear();
                continue;
            }
            current.push_back(ch);
        }
        tokens.push_back(trim(current));

        for (const std::string &token : tokens) {
            if (token.empty()) {
                policy.parse_warnings.push_back("第 " + std::to_string(line_no)
                                                + " 行有空项（多余逗号）");
                continue;
            }
            int legacy_id = 0;
            if (!parse_int_strict(token, &legacy_id)) {
                // ★ 关键诊断：不静默丢，也不猜。既说"这一项丢了"，也说"可能丢了哪几项"。
                std::string hint;
                const std::size_t dot = token.find('.');
                if (dot != std::string::npos) {
                    int head = 0;
                    int tail = 0;
                    if (parse_int_strict(token.substr(0, dot), &head)
                        && parse_int_strict(token.substr(dot + 1), &tail)) {
                        hint = "；疑似少写逗号，可能同时丢失了特征 " + std::to_string(head + 1)
                                + " 与 " + std::to_string(tail + 1);
                        // 只记"候选"，不放回可见子集：放回去就是猜意图。
                        for (const int candidate : { head, tail }) {
                            if (candidate >= 0 && candidate <= 34) {
                                policy.malformed_candidates.push_back(
                                        FeatureId(static_cast<std::uint32_t>(candidate + 1)));
                            }
                        }
                    }
                }
                const std::string message = "第 " + std::to_string(line_no) + " 行的特征项 `"
                        + token + "` 不是整数，已跳过" + hint;
                policy.parse_warnings.push_back(message);
                catalog.diagnostics.push_back("项目 " + std::to_string(index) + "：" + message);
                continue;
            }
            if (legacy_id < 0 || legacy_id > 34) {
                const std::string message = "第 " + std::to_string(line_no) + " 行的特征项 "
                        + std::to_string(legacy_id) + " 超出 0..34（旧库是 0-based）";
                policy.parse_warnings.push_back(message);
                catalog.diagnostics.push_back("项目 " + std::to_string(index) + "：" + message);
                continue;
            }
            const FeatureId id = FeatureId(static_cast<std::uint32_t>(legacy_id + 1));
            if (policy.contains(id)) {
                const std::string message = "第 " + std::to_string(line_no) + " 行的特征 "
                        + std::to_string(id.value) + " 重复出现，保留第一次";
                policy.parse_warnings.push_back(message);
                catalog.diagnostics.push_back("项目 " + std::to_string(index) + "：" + message);
                continue;
            }
            policy.feature_ids.push_back(id);
        }
    }

    // Item-fatal：策略非法（design §8.3）。空策略不是"没有可见项"，而是配置坏了——
    // 按它跑会让自动分析静默算 0 个特征，而那看起来像"这个项目没有特征"。
    for (FeaturePolicy &policy : catalog.policies) {
        if (policy.test_item_id.empty() && policy.label_zh.empty()) {
            continue; // 索引空洞，已在上面报 fatal
        }
        if (policy.feature_ids.empty()) {
            policy.state = TestItemState::kItemFatal;
            report(ConfigSeverity::kItemFatal, 0,
                   "项目 " + std::to_string(policy.test_item_index) + " 的可见特征子集为空",
                   policy.test_item_index);
        }
    }

    // ok 只表示"能解析且没有 fatal"；warning/item-fatal 都不改这个值，
    // 但调用方必须看 `issues`——「有诊断」与「入口拒绝」是两件事（§8.3）。
    if (catalog.error_code.empty()) {
        catalog.ok = true;
    }
    if (catalog.ok) {
        catalog.digest = TestItemsCatalog::compute_digest(catalog);
    }
    return catalog;
}

// ------------------------------------------------------------------ Catalog 查询

std::string snapshot_id_of(const TestItemContext &context)
{
    return context.id() + "@"
            + (context.config_digest().empty() ? std::string("nodigest") : context.config_digest());
}

bool TestItemsCatalog::has_fatal() const noexcept
{
    for (const ConfigDiagnostic &issue : issues) {
        if (issue.severity == ConfigSeverity::kFatal) {
            return true;
        }
    }
    return false;
}

const FeaturePolicy *TestItemsCatalog::find_policy(const TestItemId &id) const noexcept
{
    if (id.empty()) {
        return nullptr;
    }
    for (const FeaturePolicy &policy : policies) {
        if (policy.test_item_id == id && policy.state == TestItemState::kUsable) {
            return &policy;
        }
    }
    return nullptr; // 不按名称模糊匹配，不回退到 0 号项目
}

const FeaturePolicy *
TestItemsCatalog::policy_at(std::optional<std::uint32_t> legacy_index) const noexcept
{
    if (!legacy_index.has_value()) {
        return nullptr;
    }
    const std::size_t index = *legacy_index;
    if (index >= policies.size()) {
        return nullptr;
    }
    return &policies[index];
}

std::optional<TestItemContext> TestItemsCatalog::make_context(const TestItemId &id) const
{
    const FeaturePolicy *policy = find_policy(id);
    if (policy == nullptr) {
        return std::nullopt;
    }
    return make_context(*policy);
}

std::optional<TestItemContext> TestItemsCatalog::make_context(std::uint32_t legacy_index) const
{
    const FeaturePolicy *policy = policy_at(std::optional<std::uint32_t>(legacy_index));
    if (policy == nullptr || policy->state != TestItemState::kUsable) {
        return std::nullopt;
    }
    return make_context(*policy);
}

std::optional<TestItemContext> TestItemsCatalog::make_context(const FeaturePolicy &policy) const
{
    // 不可用项目不建上下文：给它一个快照就是在说"这个项目能用"。
    if (policy.state != TestItemState::kUsable || policy.test_item_id.empty()
        || policy.label_zh.empty()) {
        return std::nullopt;
    }
    TestItemContext context;
    TestItemSnapshot &snapshot = context.snapshot;
    snapshot.test_item_id = policy.test_item_id;
    snapshot.legacy_index = policy.test_item_index;
    snapshot.name_snapshot = policy.label_zh;
    snapshot.catalog_version = schema_version;
    snapshot.visible_feature_ids = policy.visible_feature_ids();
    snapshot.auto_analysis_feature_ids = policy.auto_analysis_feature_ids();
    snapshot.config_digest = digest;
    snapshot.created_at_unix_ns = std::chrono::system_clock::now().time_since_epoch().count();
    return context;
}

std::string TestItemsCatalog::compute_digest(const TestItemsCatalog &catalog)
{
    // 规范化：固定字段顺序 + 显式分隔符；特征按**配置文件顺序**（顺序是显示语义）。
    // 不含路径、行号、诊断文本——换一个路径或改一句诊断话术都不该改摘要语义。
    std::string canonical = "testitems/v1\n";
    for (const FeaturePolicy &policy : catalog.policies) {
        canonical += std::to_string(policy.test_item_index);
        canonical += '\t';
        canonical += policy.test_item_id;
        canonical += '\t';
        canonical += policy.label_zh;
        canonical += '\t';
        for (const FeatureId id : policy.feature_ids) {
            canonical += std::to_string(id.value);
            canonical += ',';
        }
        canonical += '\t';
        for (const FeatureId id : policy.auto_analysis_feature_ids()) {
            canonical += std::to_string(id.value);
            canonical += ',';
        }
        canonical += '\n';
    }
    return "fnv1a64:" + to_hex64(fnv1a64(canonical));
}

TestItemsCatalog load_test_items_ini(const std::string &path)
{
    std::ifstream in(path_from_utf8(path), std::ios::binary);
    if (!in) {
        TestItemsCatalog catalog;
        catalog.source = path;
        catalog.error_code = "not_found";
        catalog.error_message = "读不到 TestItems.ini：" + path;
        return catalog;
    }
    const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return parse_test_items_ini(bytes, path);
}

} // namespace application
} // namespace dva
