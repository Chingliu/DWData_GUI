// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// LogReader —— 日志查看器与 `dva-cli diag` 的统一读取实现（LOG-DESIGN §7.2，L-D12 冻结）。
//
// ## 为什么在 platform
//
// 日志由 `dva::log`（platform）写，读也由 platform 提供**对称能力**：
//   * `platform.may_include` 已含 `json`，解析走 `dva::json`，不需要第二套 JSON；
//   * `ui.may_include` 已含 `platform`，查看器直接调用，不必绕 application 端口；
//   * CLI 与 UI 复用同一实现 → "CLI 和界面看到的行不一样"这类缺陷从源头消除。
//
// ## 线程模型
//
// 本 API 是**同步函数 + 游标**，不持线程、不回调、不引线程池。
// 后台线程由调用方（UI 的 worker、CLI 主线程）负责——这是 D06 冻结的语义。
//
// ## 版本兼容（§6.2.1）
//
//   * 行内 `schema_version == 2` → v2，正常解析；
//   * 行内无 `schema_version` → v1（历史行），`channel` 由 `cat=="diag"` 推导，
//     `seq` 回退读 `kv.seq`；
//   * 其它整数 → 计入 parse_errors，产出 `parse_error=true` 的记录（**不静默跳过**）。
//
// ## 不泄露 spdlog
//
// 头文件只暴露 POD 模型与自由函数，不含任何 spdlog/Qt 类型
// （`platform/AGENTS.md` 规则 2 仍适用）。

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace dva {
namespace log {
namespace reader {

enum class Level : std::uint8_t {
    trace = 0,
    debug = 1,
    info = 2,
    warn = 3,
    error = 4,
    critical = 5,
};

enum class Channel : std::uint8_t {
    log = 0,
    diag = 1,
};

const char *level_name(Level lv) noexcept;
const char *channel_name(Channel ch) noexcept;
/// 解析 `info`/`warn`/… 之类字符串；未知返回 info 并把 *ok 置 false。
Level level_from_name(const std::string &name, bool *ok) noexcept;

/// 一条日志记录。`parse_error==true` 时只有 `raw_line` 与 `error` 有意义。
///
/// `tid` 是**进程内稳定标识**（facade 用 `std::hash<std::thread::id>` 得到），
/// **不是**操作系统线程号，可能为负——不要拿它去对 `ps`/任务管理器（§3.1）。
struct Record
{
    Level level = Level::info;
    Channel channel = Channel::log;
    std::string category;
    std::string proc;
    long long pid = 0;
    long long tid = 0;
    long long seq = 0; ///< facade 提交序号；旧日志无序号时为 0
    std::string session;
    std::string task;
    std::string module_name;
    std::string op;
    std::string run_id;
    std::string span_id;
    std::string event;
    std::string message;
    std::string timestamp; ///< 原样保留的 ts 字符串（UTC ISO-8601）
    std::string kv_json; ///< kv 对象的原始 JSON 文本（供详情面板展示）
    int schema_version = 0; ///< 0 = 无版本字段（v1 历史行）
    bool truncated = false; ///< 尾部不完整行
    bool parse_error = false; ///< 解析失败的异常记录
    std::string raw_line; ///< 原始行（parse_error 时用于展示）
    std::string error; ///< 解析失败原因（parse_error 时）
};

/// 过滤条件。**不同维度之间 AND，同一维度多选之间 OR**（§7.3）。
/// 空集合 / 空串 = 该维度不过滤。
///
/// 维度语义分两类，**只有 `text` 是子串**（查看器的自由搜索框）：
///   * `text`：message 的大小写不敏感**子串**匹配；
///   * 其余多值维度：**精确相等**匹配（`categories` / `sessions` / `events` /
///     `tasks` / `modules` / `span_ids`）。
/// 多值是给下拉多选用的（`LOG-VIEWER-REDESIGN.md` §7.1）：候选值本身就是从数据里
/// 统计出来的，再拿它去做子串匹配只会让"选了 `io` 却匹配到 `io.legacy`"这种结果
/// 出现。旧的单值子串字段（`event`/`task`/`module`/`span_id`）已删除，不并存。
struct Filter
{
    bool any_level = true; ///< false 时按 `levels` 过滤
    std::vector<Level> levels;

    bool any_channel = true; ///< false 时按 `channels` 过滤
    std::vector<Channel> channels;

    std::vector<std::string> categories; ///< 空 = 不过滤
    std::vector<std::string> sessions; ///< 空 = 不过滤
    std::vector<std::string> events; ///< 空 = 不过滤
    std::vector<std::string> tasks; ///< 空 = 不过滤
    std::vector<std::string> modules; ///< 空 = 不过滤
    std::vector<std::string> span_ids; ///< 空 = 不过滤（§9.2 按 span 聚合）

    std::string text; ///< 在 message 中做大小写不敏感包含匹配
    std::string time_from; ///< UTC ISO-8601 闭区间下界；空 = 不限
    std::string time_to; ///< UTC ISO-8601 闭区间上界；空 = 不限

    bool include_parse_errors = true; ///< 是否把损坏行作为异常记录返回
};

struct QueryResult
{
    std::vector<Record> records;
    std::uint64_t scanned = 0;
    std::uint64_t matched = 0;
    std::uint64_t truncated = 0;
    std::uint64_t parse_errors = 0;
    std::uint64_t read_errors = 0;
};

/// 扫描游标：记录已读到的文件与行数，供"实时跟随"增量读取（§7.4）。
struct FilePosition
{
    std::string path;
    std::uint64_t lines_read = 0;
    std::uint64_t bytes_read = 0;
    std::uint64_t device_id = 0;
    std::uint64_t file_id = 0;
};

struct SessionSequence
{
    std::string session;
    long long seq = 0;
};

struct Cursor
{
    // 兼容旧调用者的最近文件快照；增量读取以 positions 为准。
    std::string path;
    std::uint64_t lines_read = 0;
    std::uint64_t bytes_read = 0;
    std::vector<FilePosition> positions; ///< 每个轮转文件独立进度，避免反复重读旧文件
    std::vector<SessionSequence>
            session_sequences; ///< rename/rotation 去重（旧行无 seq 则退化为路径游标）
};

/// 一个维度的候选值（下拉候选用，`LOG-VIEWER-REDESIGN.md` §7.2）。
struct Facet
{
    std::string value; ///< 空串表示"该记录缺这个字段"
    std::uint64_t count = 0; ///< 命中条数
};

/// 某个维度被 `cap_per_field` 截断后剩下的条目数。
struct FacetDim
{
    std::vector<Facet> values; ///< count 降序，同 count 按 value 字典序
    std::uint64_t dropped = 0; ///< 被截断掉的 distinct 值个数（>0 时 UI 要如实提示）
};

/// 各维度的候选值统计。`values` 为空且 `dropped==0` 表示"该维度在当前条件下一项都没有"，
/// **不等于"不过滤"** —— 调用方要能区分"没有可选值"和"用户没选"。
struct Facets
{
    FacetDim sessions;
    FacetDim categories;
    FacetDim events;
    FacetDim tasks;
    FacetDim modules;
    FacetDim span_ids;
    std::uint64_t scanned = 0;
    std::uint64_t parse_errors = 0;
    std::uint64_t files = 0;
};

/// 发现某个 logs 根目录下所有会话目录的 `dva.log`（含轮转文件），按路径排序。
/// 返回的是**文件路径**，不是目录。
std::vector<std::string> discover_log_files(const std::string &logs_root);

/// 统计各维度的 distinct 值与命中数（一次全量 pass，供查看器装载下拉候选）。
///
/// `filter` 里的**同一个维度会被忽略**：例如统计 `events` 时不受 `filter.events`
/// 影响，否则用户已选中的值会在候选里消失、无法取消。其余维度照常生效。
/// 每维度最多返回 `cap_per_field` 条，被砍掉的个数写进 `FacetDim.dropped`。
Facets scan_facets(const std::string &logs_root, const Filter &filter,
                   std::size_t cap_per_field = 200);

/// 解析单行。失败时 `record.parse_error=true` 且 `record.raw_line` 为原文。
/// 空行返回 false 且不产出记录（调用方应跳过）。
bool parse_line(const std::string &line, Record *record);

/// 从文件读取全部匹配记录（从头）。
QueryResult query_file(const std::string &path, const Filter &filter);

/// 从所有可发现文件读取（"全部日志"，§7.3 末条）。
QueryResult query_all(const std::string &logs_root, const Filter &filter);

/// 增量读取：从 `cursor` 处继续。首次调用（`cursor->path` 为空）等价于读新文件。
/// 返回本次新增匹配记录，并更新 cursor。用于"实时跟随"。
QueryResult query_follow(const std::string &logs_root, Filter filter, Cursor *cursor);

} // namespace reader
} // namespace log
} // namespace dva
