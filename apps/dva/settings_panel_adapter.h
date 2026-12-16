// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `ui::shell::ISettingsPanel` 的生产实现（T-UI-017）。装配在 `apps/dva`：
// 它要同时碰配置存储（json）、引擎门面（bridge）与能力探测，三者都不在 `ui` 层。
//
// ## "检测"为什么是真探针
//
// 查文件存在只能证明"这个目录长得像 MCR"：`runtime\win64\mclmcrrt9_9.dll` 在、
// `VersionInfo.xml` 也在，但 worker 可能因为缺 `bin\win64` 里的 MKL 而算不了 EMD
// （2026-10-31 实测踩过）。所以检测 = 设环境变量 → `engine.configure`（重建会话）
// → `engine.catalog`（真拉一次 worker、真读它自报的能力）。这三步任何一步失败，
// 状态行显示的都是**引擎给的原文**。

#pragma once

#include "engine_capabilities.h"
#include "engine_router.h"
#include "settings.h"

#include "adapters/engine_facade.h"
#include "SettingsPanel.h"

#include <QString>
#include <QStringList>

#include <string>

namespace dva {
namespace app {

class SettingsPanelAdapter final : public ui::shell::ISettingsPanel
{
public:
    SettingsPanelAdapter(SettingsStore &store, application::IEngineFacade &facade,
                         EngineCapabilities &caps, EngineRouter &router);

    ui::shell::SettingsView view() const override;
    bool apply(const ui::shell::SettingsView &view, QString *error,
               QStringList *restart_changed = nullptr) override;
    QString probe(const QString &mcr_root, bool *ok) override;

    /// 装配期探一次（m2c 总是探；MCR 只在配了目录时探）。
    void initial_probe();

private:
    /// 探一个引擎并把结论写进 `caps`；返回可上屏的一句话。
    QString probe_engine(const std::string &engine_id, const std::string &mcr_root);

    SettingsStore &store_;
    application::IEngineFacade &facade_;
    EngineCapabilities &caps_;
    EngineRouter &router_;
};

} // namespace app
} // namespace dva
