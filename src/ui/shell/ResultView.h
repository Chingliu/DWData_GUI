// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果记录页看到的**窄接口**（S3b）。
//
// ## 为什么不是 `IResultStore`
//
// `IResultStore` 只有 `commit / query(id) / acquire(id) / erase / size`——**没有枚举**。
// "历史里有哪几次分析"这个问题在端口上根本无法表达，而补一个 `list()` 到端口上
// 就等于要求每个实现都维护一份清单（`ResultStore.h` 的头注释明确不做这件事）。
//
// 所以历史走 app 层的 `ResultIndex`：它扫 `.dvres` 目录**当场重建**，索引与文件
// 同生共死，不存在"清单说有三条、目录里只剩两条"的分叉。页面只认这个窄接口。
//
// ## 为什么 `status()` 要区分"没配目录"与"目录里没结果"
//
// 两种空态对用户的下一步完全不同：前者去设置页配目录，后者去跑一次分析。
// 混成一句"暂无结果"会让第一种用户一直等。

#pragma once

#include <QString>

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace dva {
namespace ui {
namespace shell {

struct ResultRow
{
    std::uint64_t id = 0;
    QString op_id;
    std::uint64_t run = 0; ///< 数据集 id（`TestRunId`）
    int channel = -1; ///< 通道下标（-1 = 未知，不猜 0）
    QString engine_id;
    std::int64_t started_unix_ms = 0;
    std::int64_t finished_unix_ms = 0;
    std::uint32_t output_count = 0;
    std::uint64_t bytes = 0; ///< `.dvres` 文件大小（磁盘占用）
    /// 结果记录页的"实质字段"。空/0 表示**这一行写入时没记录**，显示"未记录"，
    /// 不拿文件 mtime 或默认值冒充（见 RESULT-RECORDS-REFACTOR-PLAN.md）。
    QString operator_name;
    QString file_display_name;
    int feature_id = 0; ///< 0 = 非特征结果或未记录
    /// 试验项目归属（设计 §7.5）。空 = 历史/导入行：显示 `—`，**不拿旧索引反推**。
    QString test_item_name;
    QString test_item_id;
    /// 来源（设计 §7.5 / §3.6）：经 `run_id → runs.source_occurrence_id` 反查。
    /// -1 = 没有来源事件（历史/导入行，显示 `—`）；0=监控 1=离线导入 2=手动。
    int origin = -1;
    QString occurrence_state; ///< pending/parsed/parse_failed/rejected；空 = 无来源
};

struct ResultCatalogStatus
{
    /// 结果目录是否配置。**false 时 `rebuild()` 什么也不做**，页面走"去配目录"。
    bool configured = false;
    /// 有没有成功重建过（false + configured = 还没扫过或扫失败）。
    bool indexed = false;
    QString directory;
    /// 重建失败时的稳定码与中文原因（成功时为空）。
    QString error_code;
    QString error_message;
    /// 读不出来的文件数（CRC 坏 / 截断 / 魔数不对）。**不静默丢弃**。
    std::size_t bad_files = 0;
    std::size_t entries = 0;
    /// 上一次重建读了多少字节（"重建很慢"要可量化）。
    std::uint64_t scanned_bytes = 0;
};

/// 七维过滤的**页面视图**（P7-A4 / DEV-035 的关闭判据）。
///
/// ## 为什么用 `int` 而不是枚举
///
/// 每一维都要能表达"全部"，而枚举没有这个值。用 `-1` 当"全部"是 UI 的惯例，
/// 但**必须写在这里**——让每个调用点各自约定一个哨兵值，迟早有一处把 `0` 当"全部"，
/// 而 `0` 是一个合法的项目号/通道号/状态值。
///
/// ## 为什么字段是"单值"而不是 `vector`
///
/// 下拉框一次只选一个。多选是另一个交互（勾选列表），本版不做——需要时再加
/// `vector` 版本，而不是把单值接口硬撑成多值。
struct ResultFilterView
{
    int test_item_index = -1; ///< -1 = 全部
    QString file_id; ///< 空 = 全部（`files.identity_key`）
    QString batch_id; ///< 空 = 全部；文本，可填数字
    QString op_id; ///< 空 = 全部
    int channel_index = -1;
    /// 时间闭区间（毫秒）。0 = 不限。
    std::int64_t from_unix_ms = 0;
    std::int64_t to_unix_ms = 0;
    int compute_state = -1; ///< -1 = 全部（`ResultComputeState` 数值）
    int save_state = -1; ///< -1 = 全部（`ResultSaveState` 数值）
    int quality = -1; ///< -1 = 全部（`QualityLevel` 数值）

    bool empty() const
    {
        return test_item_index < 0 && file_id.isEmpty() && batch_id.isEmpty() && op_id.isEmpty()
                && channel_index < 0 && from_unix_ms == 0 && to_unix_ms == 0 && compute_state < 0
                && save_state < 0 && quality < 0;
    }
};

/// 下拉框的候选值。从数据里来，不是写死的常量——写死的话，界面上会出现
/// "项目 1..13" 而用户的数据只有 3 和 7 两个。
struct ResultFilterOptions
{
    std::vector<int> test_item_index;
    std::vector<std::pair<QString, QString>> files; ///< (identity_key, 显示名)
    std::vector<QString> op_ids;
    std::vector<int> channels;
};

class IResultCatalog
{
public:
    virtual ~IResultCatalog() = default;

    virtual ResultCatalogStatus status() const = 0;
    /// 扫目录重建索引。返回是否成功（失败原因在 `status()` 里）。
    virtual bool rebuild() = 0;
    /// 索引内容，**按完成时间降序**（最新的在前）。
    virtual std::vector<ResultRow> rows() = 0;

    /// 按七维过滤取行。**默认实现忽略过滤、返回全集**——
    /// 旧的 `.dvres` 目录实现（`ResultIndex`）没有这些字段，让它假装能过滤
    /// 就是"有控件、返回全集"那种假绿。页面据 `filter_options()` 是否为空
    /// 决定要不要禁用过滤条。
    virtual std::vector<ResultRow> rows(const ResultFilterView &) { return rows(); }

    /// 过滤条的下拉候选。空 = 这个实现不支持过滤（页面据此禁用控件）。
    virtual ResultFilterOptions filter_options() { return {}; }
};

} // namespace shell
} // namespace ui
} // namespace dva
