// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 设置页的**窄接口**（设计 §3.8/§3.9）。
//
// 为什么不让页面直接读 `apps/dva/settings.h`：`ui` 层不认识 `apps`（分层规则），
// 更不认识 `dva::json`。所以这里只暴露"字符串进、字符串出"的视图结构 + 四个动作，
// 实现放在 `apps/dva`（与 `IOfflineWorkflow` 同一个套路）。
//
// 三个动作的语义：
//   * `apply`   —— 落盘 + 生效（引擎切换会重建 worker 会话）。**返回 false 时页面不改状态**。
//   * `probe`   —— 真探针：设环境变量 → `engine.configure` → `engine.catalog`。
//                  不是"查文件存在"（那只能证明目录像 MCR，证明不了能算）。
//   * `refresh` —— 重新探测当前选中的引擎（切引擎后刷新卡片亮灭用）。

#pragma once

#include <QString>
#include <QStringList>

namespace dva {
namespace ui {
namespace shell {

/// 设置页要显示的**全部**内容（纯字符串，页面不解析 JSON）。
struct SettingsView
{
    // 分析引擎
    QString engine_default = QStringLiteral("m2c"); ///< "m2c" / "matlab"
    QString mcr_root;
    QString engine_status; ///< 状态行（探针结论，可直接上屏）
    bool engine_ok = false; ///< 探针是否通过（决定状态点颜色）
    QString scope_note; ///< 作用域说明（"本版只有离线生效"）

    // 数据接入（旧系统 7 项；本版只记录不生效，界面必须标出来）
    QString data_source_dir;
    QString data_local_dir;
    QString data_result_dir;
    /// 监控启动策略：`only_new` / `backfill` / `manual`（配置文本原样）
    QString data_start_policy = QStringLiteral("only_new");
    /// `backfill` 的回补窗口（天）。0 = 不限。
    int data_backfill_days = 90;
    QString share_ip;
    QString share_user;
    QString share_password;
    QString share_folder;

    // 界面偏好
    QString theme = QStringLiteral("light");
    double font_px = 13.0;

    // 诊断
    QString config_path; ///< 实际生效的配置文件路径（"配置写到哪了"必须可见）
    QString diagnostic; ///< 版本 / 插件 / MCR 摘要（多行）

    // ---- 日志（LOG-DESIGN §6，schema v2）
    bool log_enabled = true; ///< 普通运行日志开关
    bool diag_enabled = true; ///< 诊断日志开关
    QString log_default_level = QStringLiteral("info"); ///< trace…critical
    QString log_dir; ///< 生效的日志目录（相对 exe）
    QString log_runtime_note; ///< 运行态应用结果（"已生效"/"需重启"）
};

class ISettingsPanel
{
public:
    virtual ~ISettingsPanel() = default;

    virtual SettingsView view() const = 0;
    /// 保存并生效。失败时 `*error` 是可直接上屏的中文原因。
    /// **只有保存与运行态应用都成功才返回 true**（LOG-DESIGN §6.3 冻结）。
    ///
    /// `restart_changed` 非空且保存成功时，写入**本次修改里只有重启 dva.exe 才生效的项**
    /// 的中文清单（没有则清空）。判据由实现给出（它认识配置结构），页面只负责上屏。
    virtual bool apply(const SettingsView &view, QString *error,
                       QStringList *restart_changed = nullptr) = 0;
    /// 用给定目录做一次真探针，返回状态文案（同时刷新 `engine_status`）。
    virtual QString probe(const QString &mcr_root, bool *ok) = 0;
};

} // namespace shell
} // namespace ui
} // namespace dva
