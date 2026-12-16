// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 配置服务（T-UI-016）。关闭 P9 的 A16「保存设置」缺口。
//
// ## 为什么在 `apps/` 而不是 `application/`
//
// 消费者全在 `apps`（离线工作流、引擎路由、装配）与 `ui`（设置页），
// `application` 里没有任何代码需要读配置。加一个 `ISettingsStore` 端口等于
// 为一个不存在的跨层依赖付契约维护成本（端口数量是有预算的：现在 10 个）。
// 这与 ADR-0010 的分工一致：**需要 json 的适配器放 apps**。
//
// ## 存哪
//
// `config/dva-settings.json`（exe 同级）——与旧系统的 `Config\SystemPara.ini` 同一个
// 习惯：整目录拷走就带走了配置（现场是"绿色部署"，没有安装器）。
// 不可写时退 `%LOCALAPPDATA%\DVA\`，并把**实际生效路径**报给界面——
// "配置写到哪了"必须能看见，否则现场永远在猜"为什么改了不生效"。
//
// ## 写盘纪律
//
// 先写 `.tmp` 再 rename：半截 JSON 比没有配置更糟（下次启动解析失败 → 全默认值，
// 用户以为设置被"重置"了，实际是文件坏了）。

#pragma once

#include <cstddef>
#include <map>
#include <string>
#include <vector>

namespace dva {
namespace app {

/// 引擎选择的作用域。
///
/// **不要用 `TaskClass` 代替它**：`TaskClass` 是调度优先级（交互/批/后台），
/// 这里问的是"谁在调用"。两者混用后，"在线降级成批处理"这类改动会连带改掉引擎选择。
enum class EngineScope {
    kOffline = 0,
    kOnline = 1,
    kBatch = 2,
};

const char *engine_scope_name(EngineScope scope) noexcept;

/// 引擎的稳定 id（插件 manifest 的 id，不是短名）。
constexpr const char *kEngineIdM2c = "org.dva.engine.m2c";
constexpr const char *kEngineIdMatlab = "org.dva.engine.matlab";

/// 配置里的短名（`m2c` / `matlab`）→ 引擎 id。未知短名返回空串。
std::string engine_id_from_name(const std::string &name);
/// 引擎 id → 短名（给界面显示）。未知返回空串。
std::string engine_name_from_id(const std::string &id);

/// 监控启动策略的配置值（`config/dva-settings.json` 的 `data.start_policy`）。
///
/// 为什么不在这里 include `MonitorSession.h`：`settings` 是配置的**文本**层，
/// 它只负责"字符串 ↔ 枚举"，枚举本身属于 application。转换函数放这里，
/// 是为了让"配置里写了什么"与"策略是哪个"只有**一处**映射（两处必然漂移：
/// 一处认 `only-new`、另一处认 `only_new`，表现是"配了不生效"）。
constexpr const char *kStartPolicyOnlyNew = "only_new";
constexpr const char *kStartPolicyBackfill = "backfill";
constexpr const char *kStartPolicyManual = "manual";

bool valid_start_policy(const std::string &name);

/// 日志配置段（LOG-DESIGN §6.1 冻结）。默认/范围见设计 §6.1 表。
struct LogSettings
{
    bool enabled = true; ///< log channel 开关（不影响 diag 的必要错误）
    bool diag_enabled = true; ///< diag channel 开关
    std::string default_level = "info"; ///< trace/debug/info/warn/error/critical
    std::map<std::string, std::string> category_levels; ///< 分类 → 级别
    std::string log_dir = "logs"; ///< 相对 exe 目录（设计 §6.1）
    std::size_t queue_capacity = 8192;
    std::size_t max_file_bytes = std::size_t{ 10 } * 1024 * 1024;
    std::size_t max_files = 5;
    bool async = true;
};

/// 一份完整配置。字段与旧系统 `Config\SystemPara.ini [SystemPara_1]` 逐项对应，
/// 另加引擎选择（新系统独有）与日志段（schema v2）。
struct Settings
{
    int schema_version = 2;

    // ---- 分析引擎（新）
    std::string engine_default = "m2c"; ///< 短名；`scopes` 与 `ops` 为空时用它
    std::string mcr_root;               ///< MCR 目录（拷来的也行）
    std::string engine_scope_offline;   ///< 空 = 继承 default
    std::string engine_scope_online;
    std::string engine_scope_batch;
    /// 按算子覆盖：op_id → 短名。本版不渲染，但**解析**（避免下一版做配置迁移）。
    std::map<std::string, std::string> engine_ops;

    // ---- 数据接入（旧系统 7 项；本版只有记录作用，见报告）
    std::string data_source_dir;
    std::string data_local_dir;
    std::string data_result_dir;
    /// 监控启动策略（`only_new` / `backfill` / `manual`）。
    ///
    /// 默认 `only_new`（ADR-P5-J）：**启动那一刻目录里已有的文件不处理**。
    /// 现场第一次接入历史数据时必须显式改成 `backfill`，否则一个文件都不会被分析
    /// ——2026-11-06 实测踩过：目录里放好 `.dxd` 再启动，界面显示"监控中"、
    /// 什么都不发生，而日志里连"跳过了几个"都查不到。
    std::string data_start_policy = "only_new";
    /// `backfill` 的回补窗口（天）。0 = 不限（从最早的文件开始）。
    /// 旧系统隐含 90 天（`FormRTA.cs:1984` 的 `-90`），这里把它变成显式参数。
    int data_backfill_days = 90;
    std::string share_ip = "127.0.0.1";
    std::string share_user = "admin";
    std::string share_password;
    std::string share_folder = "Data";

    // ---- 界面偏好
    std::string ui_theme = "light";
    double ui_font_px = 13.0;

    // ---- 日志（schema v2，LOG-DESIGN §6.1）
    LogSettings log;

    /// 某个作用域实际生效的短名（空 → 继承 default）。
    const std::string &scope_value(EngineScope scope) const;
    /// 按算子 + 作用域解析出的短名（op 覆盖 > 作用域 > default）。
    std::string name_for(const std::string &op_id, EngineScope scope) const;
};

/// `before → after` 之间**只有重启 dva.exe 才生效**的项（中文名，可上屏）。
///
/// 判据是"消费者什么时候读它"：引擎/目录/监控策略在启动装配时一次性冻结，
/// 日志开关与级别走 `log::apply_runtime_config` 热切换。这份清单必须与
/// `SettingsPanelAdapter::apply` 里真正热应用的那几项保持一致。
std::vector<std::string> restart_required_changes(const Settings &before, const Settings &after);

class SettingsStore
{
public:
    /// 载入。文件不存在 → 保持默认值并返回 true（"没配过"不是错误）。
    /// 文件存在但解析失败 → 返回 false 且**不改动**当前值（连同 `error` 说明）。
    bool load(std::string *error);

    /// 原子写（`.tmp` + rename）。失败返回 false 并给中文原因。
    bool save(const Settings &settings, std::string *error);

    const Settings &current() const { return current_; }
    const std::string &path() const { return path_; }
    /// 配置文件所在目录是否可写（决定是 exe 同级还是 %LOCALAPPDATA%）。
    bool using_fallback_dir() const { return fallback_; }

private:
    Settings current_;
    std::string path_;
    bool fallback_ = false;
};

/// 配置文件路径决策（`exe_dir` 为空的测试场景下退到临时目录）。
/// 抽成自由函数是为了让探针能直接断言"不可写时怎么选"，不必先造一个只读目录。
std::string resolve_settings_path(bool *fallback);

/// 把配置写进进程环境（`DVA_MCR_ROOT`），供 engine.matlab 的 worker 读取。
///
/// 为什么用环境变量而不是 `engine.configure` 的参数：`engine.configure` 只转发
/// **目录声明过**的参数（`catalog.json` 里只有 `fft_backend`），而目录是跨引擎契约，
/// 不该为一个引擎的配置项改动。详见 `plugins/engine.matlab/src/module_entry.cpp` 头注释。
void apply_engine_environment(const Settings &settings);

} // namespace app
} // namespace dva
