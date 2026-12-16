// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果仓库（P7-A2 / 设计 §5.2）
//
// ## 它是什么、不是什么
//
// 它是**存储层**的仓库：只认 `ResultRecord`（一个把所有 JSON 列当不透明字符串的结构），
// 不认识 `application::AnalysisResult`。`AnalysisResult` ↔ `ResultRecord` 的翻译在
// `apps/dva/adapters/`（DEV-039：store 不能 include application）。
//
// 这么切的好处：JSON 序列化留在能 include `dva::json` 的那一层，store 不需要
// 为了写一列 `axis` 去引 JSON 库（C-25 只允许 `src/json/Json.cpp` 引 nlohmann）。
//
// ## 一次写入 = 一个事务，且**载荷先行**
//
// ```
// BEGIN IMMEDIATE
//   INSERT results ... ON CONFLICT DO NOTHING   ← 影响 0 行 = 幂等命中，直接 COMMIT
//   for each output:
//       写 payloads/<id>/<i>.dvpy（tmp → fsync → rename）
//       INSERT result_outputs
//   INSERT feature_points
// COMMIT
// ```
//
// 反过来的顺序（先插行再写文件）会让 `query()` 读到"有元数据、没数据"的中间态——
// 那是**错误数据**。现在的顺序最坏留下"有文件、没行"，那是**可清理的垃圾**，
// 由启动恢复的孤儿扫描处理（§5.9）。
//
// 失败时：ROLLBACK + 删掉本事务内写出的所有载荷（补偿，不是回滚——文件系统没有事务）。

#pragma once

#include "dva/store/Database.h"
#include "dva/store/Payload.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace dva {
namespace store {

/// 一路输出。JSON 列以字符串原样存取（见文件头）。
struct OutputRecord
{
    std::string output_id;
    std::string dims_json = "[]";
    std::string unit;
    bool unit_unknown = false;
    std::string axis_json = "{}";
    std::string dim_labels_json = "[]";
    std::optional<int> quality; ///< `nullopt` = 后端没报（不许用默认值代替）
    std::uint64_t element_count = 0;

    /// 写：非空则写入载荷文件；读：`load_payload` 为真时从文件填回。
    std::vector<double> data;

    /// 读回时填（相对**结果目录**，含 `payloads/` 前缀）。写时由仓库生成。
    std::string payload_rel;
};

/// 特征序列的一个点（`feature_points` 的一行）。
///
/// 用 `index` 而不是只靠 `t_s` 排序：`L/fs` 不是整数时两个段可能落在同一秒上，
/// 只按时间排会丢点。
struct FeaturePoint
{
    std::int64_t index = 0;
    double t_s = 0.0;
    double value = 0.0;
};

/// `results` 的一行 + 它的输出 + 特征点。
///
/// 字段名与列名一一对应，不做"顺手改名"——改名会让"这个字段到底存哪一列"变成
/// 需要查两次的问题。
struct ResultRecord
{
    std::int64_t result_id = 0;
    std::int64_t task_id = 0;
    std::int64_t request_id = 0;

    std::optional<std::int64_t> batch_id;
    std::int64_t batch_index = 0;
    std::int64_t batch_total = 0;

    std::optional<std::int64_t> run_id;
    std::optional<std::int64_t> file_pk;
    std::int64_t channel_id = 0;

    std::string input_source;
    std::string input_fingerprint = "nohash";
    std::string input_ranges_json = "[]";

    std::string op_id;
    std::string op_version;
    std::string parameters_json = "{}";
    std::string engine_id;
    std::string engine_version;

    std::string app_version;
    std::string platform;
    std::string arch;

    int quality = 0;
    std::string quality_note;
    int terminal_state = 0;
    std::string terminal_reason;
    int persistence = 0;
    int archive_state = 0;
    std::optional<std::int64_t> recomputed_of;

    std::int64_t started_unix_ms = 0;
    std::int64_t finished_unix_ms = 0;
    std::int64_t elapsed_ms = 0;
    std::uint64_t plan_peak_bytes = 0;
    std::uint64_t rss_peak_bytes = 0;

    std::optional<double> segment_start_s;
    std::optional<int> feature_id;
    std::string diagnostics_json = "[]";

    std::optional<std::int64_t> user_id;
    std::string operator_name;
    std::int64_t test_item_index = -1; ///< 旧索引兼容列；未知写 -1，**不写 0**
    std::string test_item_name; ///< 入口时点的显示名快照
    /// v2：稳定 `TestItemId` / 快照主键。空 = 历史/导入行（显示 `Legacy/Unknown`）。
    std::string test_item_id;
    std::string test_item_snapshot_id;
    std::string channel_name;

    std::string imported_from;

    /// 结果缓存键（schema v5）。空 = 这一行不参与缓存（历史行、无文件来源的合成数据）。
    /// 非空时 `ux_results_cache` 保证全局唯一——冲突即"同样的输入算过"。
    std::string cache_key;

    std::vector<OutputRecord> outputs;
    std::vector<FeaturePoint> points;
};

/// 写入。`result_dir_utf8` 是**结果目录**（载荷落在它下面的 `payloads/`）。
///
/// 幂等：`result_id` 已存在时**不覆盖、不报错**，返回 ok。
/// `crash` 只给测试用（见 `Payload.h` 的 `CrashPoint`）。
///
/// `existing_result_id`（可空）：`cache_key` 撞上已有行时回填**那一行**的 id。
/// 调用方必须用它替换自己的 id——否则随后 `find(自己的 id)` 查不到（那行没写进去），
/// 症状是"分析成功但结果取不回来"。冲突时**不写载荷**（载荷目录随新 id 一起丢弃）。
StoreError insert(Database &db, const ResultRecord &record, const std::string &result_dir_utf8,
                  CrashPoint crash = CrashPoint::kNone,
                  std::int64_t *existing_result_id = nullptr);

/// 读回。不存在返回 `nullopt`。
///
/// `load_payload` 为真时把每个输出的载荷读进 `OutputRecord::data`；
/// 为假只读元数据（列表页要的就是这个，读 92 MB 载荷去画一行文本是浪费）。
std::optional<ResultRecord> find(Database &db, std::int64_t result_id,
                                 const std::string &result_dir_utf8, bool load_payload,
                                 StoreError *err);

/// 删一行（`result_outputs` / `feature_points` 靠 CASCADE）并删掉它的载荷目录。
///
/// 顺序：先删行、后删目录。反过来的话，删目录成功而事务回滚，就会留下
/// "有行没载荷"——而那是**错误数据**，不是垃圾。
StoreError erase(Database &db, std::int64_t result_id, const std::string &result_dir_utf8);

/// 按缓存键找一行**可复用**的结果 id（schema v5）。
///
/// 三个条件缺一不可：`cache_key` 相等、终态是成功、载荷齐（`payload_state = 0`）。
/// 载荷缺失的行看起来"命中"，但 `acquire` 会拿到空图——那比 miss 糟得多，所以
/// 在查询里就排掉，让调用方走重算。
///
/// `succeeded_terminal_state` 由**调用方**给：store 层不认识 `TaskState`（依赖规则
/// 里 store 不依赖 application），把枚举数值当参数传进来与 `ResultQuerySpec`
/// 的 `terminal_states` 同一条路子。
///
/// `err` 只在**真出错**时非空；"没有这一行"返回 `nullopt` + ok。
std::optional<std::int64_t> find_by_cache_key(Database &db, const std::string &cache_key,
                                              int succeeded_terminal_state, StoreError *err);

/// 结果条数（诊断用）。
std::int64_t count(Database &db, StoreError *err);

} // namespace store
} // namespace dva
