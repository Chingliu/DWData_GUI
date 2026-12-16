// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 特征标识（P5-S0-10，对应 P5 详细设计 §8.5 / T-APP-014 / T-APP-028）
//
// 旧系统这条线上叠了三个缺陷：`currentTestItemIndex` 竞态导致结果串位、
// `FormResultRecord.cs:1183` 用可见子集下标当列号、`TestItems.ini` 里
// `33.34`/`22.26` 拼写错误让特征静默消失。三者都不是"算子算错了"，而是
// **索引与标识体系错了**——所以"显示子集位置"与 `FeatureId` 必须彻底分离。

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace dva {
namespace application {

/// 试验项目的**稳定机器 ID**（设计 v1.4 §2.3，G-4）。
///
/// 不因显示名修改、排序调整或新增项目而变化；不从名称、数组位置或路径运行时生成。
/// 旧索引（`TestItems.ini` 的行号）只作 `legacy_index`，**不是身份**。
using TestItemId = std::string;

/// 项目级可判定状态（设计 §8.3，M-08）。
///
/// 「有诊断」与「入口拒绝」是两件事：策略解析出 warning 仍然可用（只是不许
/// 静默当成完整白名单），出 item-fatal 才禁止该项目被选。
enum class TestItemState {
    kUsable = 0, ///< 可用（可能带 warning）
    kItemFatal, ///< 该项目不可选：策略非法
};

/// 错误级别。`kFatal` 让整个 Catalog 不可用，`kItemFatal` 只影响单个项目。
enum class ConfigSeverity {
    kWarning = 0,
    kItemFatal,
    kFatal,
};

/// 与 P4 `feature.analysis` 的 `feature_id` 一致，取值 1..35。
/// 用强类型是为了让"可见下标"不能直接当 ID 传（旧缺陷的正面防线）。
struct FeatureId
{
    std::uint32_t value = 0;

    constexpr FeatureId() = default;
    constexpr explicit FeatureId(std::uint32_t v) : value(v) { }

    constexpr bool valid() const noexcept { return value >= 1 && value <= 35; }
    constexpr bool operator==(const FeatureId &o) const noexcept { return value == o.value; }
    constexpr bool operator<(const FeatureId &o) const noexcept { return value < o.value; }
};

struct FeatureMeta
{
    FeatureId id;
    std::string machine_name; // "max" / "kurtosis" / ...
    std::string display_label_zh; // "最大值" / "峭度" ...
    std::string unit; // 多数为无量纲
    std::string axis_kind; // "time"（特征序列的横轴）
    std::string metadata_version; // "1"
};

/// 35 项特征注册表（§8.5 / T-APP-014）。
///
/// `id` 与 `display_label_zh` **逐字取自** `bin/Debug/Config/FeatureItems.ini`
/// （该文件是 0-based 的 0..34，映射到 1..35），并与
/// `Model/AnalyseResult.cs` 的 `ResultValue1..35` 常量**逐项一致**——两个独立
/// 来源互证，所以"第 11 项是峭度"不再是注释里的口口相传。
///
/// `machine_name` / `unit` / `axis_kind` 是**新增元数据**：旧系统只有中文名，
/// 没有机器名也没有单位（架构文档 §4.5.5 的 F3：单位缺失会让"峭度 3.1"与
/// "峭度 3.1 dB"看起来一样）。取值口径：
///   * `"1"`      无量纲（比值、矩、熵、因子、率）
///   * `"Hz"`     频率量
///   * `"input"`  与输入通道同单位（幅值类）
///   * `"input^2"`幅值的平方（方差类）
///   * `"count"`  计数
/// 这些**不是**从旧系统迁移来的事实，别把它们当历史数据用。
const std::vector<FeatureMeta> &feature_registry();

/// 按 id 查元数据。不存在返回 nullptr——**不得**回退到某个默认特征
/// （§8.5：未知 FeatureId 保留原始 ID + 可诊断状态，不静默解释成另一个字段）。
const FeatureMeta *find_feature(FeatureId id) noexcept;

/// 旧库列号 ↔ `FeatureId`（`ResultValue1..35` 即 1..35）。
///
/// 恒等映射，但**必须显式表达**：把"列号就是 ID"留成隐含假设，将来加第 36 项
/// 或调整列序时就会静默错位，而这正是旧系统 `FormResultRecord.cs:1183` 的病根。
int legacy_result_value(FeatureId id) noexcept; // 1..35；非法 0
FeatureId feature_from_legacy_result_value(int column) noexcept; // 非法返回 FeatureId{}

/// 试验项目 → 可用特征子集（§3.5）。子集来自 `TestItems.ini`，**顺序与文件一致**，
/// 且"位置"不是身份——`column_of()` 只做映射，不允许反向把列号当 ID。
struct FeaturePolicy
{
    TestItemId test_item_id; ///< 稳定 ID；空 = 该行没配 ID（Catalog 报 item-fatal）
    std::uint32_t test_item_index = 0; ///< 旧索引；只兼容旧库，不是身份
    std::string label_zh;
    std::vector<FeatureId> feature_ids; // 20 项（13 个项目各 20 项）
    std::vector<std::string> parse_warnings; // 拼写错误等**可见**的诊断

    /// 因配置笔误而"本该有、实际丢了"的**候选**编号。
    ///
    /// `33.34` 这类 token 的解析器不猜意图（不把它拆成 33 和 34 放回子集），
    /// 但会把可能的两个编号记在这里，供 REC-02 的对账使用。
    /// **候选**不是结论：也可能是本意只要 33、或本意只要 34。
    std::vector<FeatureId> malformed_candidates;

    TestItemState state = TestItemState::kUsable;

    /// 设自动分析计划（I1 不填：`TestItems.ini` 没有这一段的配置语法）。
    /// 留这一个 setter 是为了让 I2 的持久化/快照路径有明确入口，而不是让调用方
    /// 去改 `feature_ids` 冒充自动计划。
    void set_auto_analysis_feature_ids(const std::vector<FeatureId> &ids)
    {
        auto_feature_ids_ = ids;
        auto_configured_ = true;
    }

    bool contains(FeatureId id) const noexcept;
    /// 子集位置（0-based）；不存在返回 -1。**只用于显示排序**。
    int position_of(FeatureId id) const noexcept;

    /// 显示/可选子集（M-01）。与 `feature_ids` 是**同一份数据**，名字在这里说清语义：
    /// 这是「用户能选/能看」的集合，**不是**「自动分析要算」的白名单。
    const std::vector<FeatureId> &visible_feature_ids() const noexcept { return feature_ids; }

    /// 自动分析计划（M-01 / G-5）。**恒为空 = 未配置**：现有 `TestItems.ini` 只有
    /// 可见意图，在线任务集合沿用 `PipelineHost` 现状，不借这次改造改变算法集合。
    const std::vector<FeatureId> &auto_analysis_feature_ids() const noexcept
    {
        return auto_feature_ids_;
    }

    bool auto_analysis_configured() const noexcept { return auto_configured_; }

private:
    std::vector<FeatureId> auto_feature_ids_{};
    bool auto_configured_ = false;
};

/// `TestItems.ini` 的解析结果（§3.5 / T-APP-028）。
///
/// ## 为什么解析器要带回 `diagnostics` 而不是"尽力解析"
///
/// 配置里 `4= …32,33.34` 与 `10= …21,22.26,30,32` 两处少写了逗号。按整数解析
/// 会各丢 **2 个**特征（33/34 与 22/26），旧系统就是这么静默少算的。
/// 恢复（把 `33.34` 拆成 33 和 34）等于**猜用户的意图**——所以这里不恢复，
/// 而是把"第几行、哪个 token、丢了哪两个编号"写成诊断，让人去改配置。
/// 判据（S4-03）：拼写错误必须产生**显式诊断**，而不是静默消失。
struct ConfigDiagnostic
{
    ConfigSeverity severity = ConfigSeverity::kWarning;
    std::string message;
    int line = 0; ///< 0 = 不是某一行的错（文件级）
    std::optional<std::uint32_t> test_item_index;
};

/// 一条不可变的项目快照（设计 §3.2 / M-02）。
///
/// **保存完整字段**，不是"digest + 现在去读 INI"——`config_digest` 只回答
/// "是不是同一份配置"，不能还原项目名与策略。
struct TestItemSnapshot
{
    TestItemId test_item_id;
    std::optional<std::uint32_t> legacy_index;
    std::string name_snapshot;
    std::uint32_t catalog_version = 0;
    std::vector<FeatureId> visible_feature_ids;
    std::vector<FeatureId> auto_analysis_feature_ids;
    std::string config_digest;
    std::int64_t created_at_unix_ns = 0;
};

/// 一次业务入口的必需上下文（设计 §3.3）。**没有默认构造出的合法值**：
/// 要用它就必须先由 Catalog 解析出快照，禁止拿一个空壳当"项目 0"。
struct TestItemContext
{
    TestItemSnapshot snapshot;

    bool resolved() const noexcept
    {
        return !snapshot.test_item_id.empty() && !snapshot.name_snapshot.empty();
    }
    const TestItemId &id() const noexcept { return snapshot.test_item_id; }
    const std::optional<std::uint32_t> &legacy_index() const noexcept
    {
        return snapshot.legacy_index;
    }
    const std::string &name_snapshot() const noexcept { return snapshot.name_snapshot; }
    const std::string &config_digest() const noexcept { return snapshot.config_digest; }
};

/// 快照主键（M-02）：`<test_item_id>@<config_digest>`，无摘要时 `@nodigest`。
///
/// **公式只有这一处**。写快照（`ITestItemContextSink::persist_snapshot`）与
/// 按快照反查既有来源事件（`find_traced_occurrence`）必须用同一个键，否则
/// "同一条登记"会被认成两条——一处改了公式，另一处静默查不到。
std::string snapshot_id_of(const TestItemContext &context);

struct TestItemsCatalog
{
    bool ok = false;
    std::string source; // 文件路径或 "inline"
    std::uint32_t schema_version = 0; // 0 = 旧格式（无 schema_version 段）
    std::string digest; // 规范化后全目录的摘要；ok=false 时为空
    std::vector<std::string> test_item_names; // 索引即项目号
    std::vector<FeaturePolicy> policies; // 与 `test_item_names` 一一对应
    std::vector<std::string> diagnostics; // 解析期全部异常，一条不丢
    std::vector<ConfigDiagnostic> issues; // 同上，带级别与行号（新接口）
    std::string error_code; // ok=false 时有效
    std::string error_message;

    /// 按稳定 ID 找策略。找不到（或该项目 item-fatal）返回 nullptr——
    /// **不按名称模糊匹配，不回退到 0 号项目**。
    const FeaturePolicy *find_policy(const TestItemId &id) const noexcept;
    /// 按旧索引找策略（兼容路径）。越界返回 nullptr。
    const FeaturePolicy *policy_at(std::optional<std::uint32_t> legacy_index) const noexcept;

    /// 生成该项目在**现在**的定义快照（完整字段 + 规范化摘要）。
    /// 项目不存在/不可用返回 `nullopt`——拒绝建上下文，而不是造一个空壳。
    std::optional<TestItemContext> make_context(const TestItemId &id) const;
    std::optional<TestItemContext> make_context(std::uint32_t legacy_index) const;
    /// 从策略直接建（调用方已经拿到了 `policy_at()` 的结果）。
    std::optional<TestItemContext> make_context(const FeaturePolicy &policy) const;

    /// 规范化摘要（M-02）：UTF-8、固定字段顺序、特征列表按配置文件顺序。
    /// **不取文件原始字节**——空白/换行/BOM 变化不应改变语义。
    static std::string compute_digest(const TestItemsCatalog &catalog);

    /// fatal 诊断（整个目录不可用）与 item-fatal（单项目不可选）。
    bool has_fatal() const noexcept;
};

/// **已确认的 13 项 `legacy_index → TestItemId` 映射**（设计 §2.3，G-4）。
///
/// 表在代码里，不在 INI 里：INI 让用户可编辑，而"身份映射"一旦被改就是历史错位。
/// 新增项目从这里追加，**已发布的 ID 永不修改**。
const std::vector<std::pair<std::uint32_t, TestItemId>> &published_test_item_ids();

/// `[TestItem]` 行支持写成 `0 = main_reducer_fatigue | 主减速器整机疲劳试验`：
/// 竖线左边是稳定 ID，右边是**可含空格和标点**的显示名。没写 ID 的行回退到上表。
inline constexpr char kTestItemIdSeparator = '|';

/// 当前解析器认识的 `schema_version` 主版本（设计 §8.2：拒绝未知 major）。
inline constexpr std::uint32_t kTestItemsSchemaVersion = 1;

/// 解析 `TestItems.ini` 的**原始字节**（UTF-16 LE/BE 带 BOM，或 UTF-8）。
///
/// 不做 GBK：能读的编码与不能读的编码都必须是**显式**的。旧配置是 UTF-16LE
/// 带 BOM（实测 `FF FE`），按 GBK 猜会让中文项目名变成乱码而"看起来解析成功"。
///
/// 支持的段：`[TestItemsMeta]`（可选，`schema_version = 1`）、`[TestItem]`、
/// `[TestResultValue]`。`[TestItem]` 的值可写成 `id | 显示名`。
TestItemsCatalog parse_test_items_ini(const std::string &raw_bytes, const std::string &source);

/// 读文件并解析。文件不存在 → `ok=false` + `error_code="not_found"`。
TestItemsCatalog load_test_items_ini(const std::string &path);

} // namespace application
} // namespace dva
