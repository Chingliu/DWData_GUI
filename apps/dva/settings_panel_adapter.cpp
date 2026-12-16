// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 设置页适配器的实现（T-UI-017）。

#include "settings_panel_adapter.h"

#include "dva/platform/Log.h"
#include "dva/platform/LogReader.h"

#include <QStringList>

namespace dva {
namespace app {
namespace {

QString to_q(const std::string &text)
{
    return QString::fromStdString(text);
}

} // namespace

SettingsPanelAdapter::SettingsPanelAdapter(SettingsStore &store, application::IEngineFacade &facade,
                                          EngineCapabilities &caps, EngineRouter &router)
    : store_(store), facade_(facade), caps_(caps), router_(router)
{
}

void SettingsPanelAdapter::initial_probe()
{
    // m2c 一定探：它是默认引擎，"默认引擎可用"是所有分析入口的前提。
    probe_engine(kEngineIdM2c, {});
    // MCR 只在配了目录时探：没配就 spawn 一个不带 --mcr-root 的 worker，
    // 它会在 HELLO 里报 mcr_ready=0 —— 那也能用，但没必要为"没配"付一次进程启动。
    if (!store_.current().mcr_root.empty()) {
        probe_engine(kEngineIdMatlab, store_.current().mcr_root);
    }
}

QString SettingsPanelAdapter::probe_engine(const std::string &engine_id,
                                          const std::string &mcr_root)
{
    // 环境变量是 MCR 目录的唯一通道（见 module_entry.cpp 头注释）。
    Settings probe_settings = store_.current();
    probe_settings.mcr_root = mcr_root;
    apply_engine_environment(probe_settings);

    const bool ok = caps_.refresh(facade_, engine_id);
    const EngineCapabilities::Info *info = caps_.info(engine_id);
    if (info == nullptr) {
        return QStringLiteral("探测失败：没有返回信息");
    }
    if (!ok) {
        return to_q(info->error);
    }
    QStringList parts;
    parts << QStringLiteral("✓ 可用");
    if (engine_id == kEngineIdMatlab) {
        const QString version = info->mcr_version.empty() ? QStringLiteral("未知")
                                                         : to_q(info->mcr_version);
        parts << QStringLiteral("MCR %1").arg(version);
    }
    parts << QStringLiteral("%1 个算子").arg(static_cast<int>(info->ops.size()));
    if (!info->engine_version.empty()) {
        parts << QStringLiteral("引擎 %1").arg(to_q(info->engine_version));
    }
    return parts.join(QStringLiteral(" · "));
}

ui::shell::SettingsView SettingsPanelAdapter::view() const
{
    ui::shell::SettingsView view;
    const Settings &settings = store_.current();
    view.engine_default = to_q(settings.engine_default);
    view.mcr_root = to_q(settings.mcr_root);
    view.data_source_dir = to_q(settings.data_source_dir);
    view.data_local_dir = to_q(settings.data_local_dir);
    view.data_result_dir = to_q(settings.data_result_dir);
    view.data_start_policy = to_q(settings.data_start_policy);
    view.data_backfill_days = settings.data_backfill_days;
    view.share_ip = to_q(settings.share_ip);
    view.share_user = to_q(settings.share_user);
    view.share_password = to_q(settings.share_password);
    view.share_folder = to_q(settings.share_folder);
    view.theme = to_q(settings.ui_theme);
    view.font_px = settings.ui_font_px;
    view.config_path = to_q(store_.path());

    const std::string current_engine = engine_id_from_name(settings.engine_default);
    const EngineCapabilities::Info *info = caps_.info(current_engine);
    if (info == nullptr || !info->probed) {
        view.engine_ok = false;
        view.engine_status = QStringLiteral("尚未检测");
    } else if (!info->ok) {
        view.engine_ok = false;
        view.engine_status = to_q(info->error);
    } else {
        view.engine_ok = true;
        QStringList parts;
        parts << QStringLiteral("✓ 可用");
        if (current_engine == kEngineIdMatlab) {
            parts << QStringLiteral("MCR %1")
                             .arg(info->mcr_version.empty() ? QStringLiteral("未知")
                                                            : to_q(info->mcr_version));
        }
        parts << QStringLiteral("%1 个算子").arg(static_cast<int>(info->ops.size()));
        view.engine_status = parts.join(QStringLiteral(" · "));
    }

    QStringList diag;
    for (const char *id : { kEngineIdM2c, kEngineIdMatlab }) {
        const EngineCapabilities::Info *each = caps_.info(id);
        const QString name = to_q(engine_name_from_id(id));
        if (each == nullptr || !each->probed) {
            diag << QStringLiteral("%1：未探测").arg(name);
        } else if (!each->ok) {
            diag << QStringLiteral("%1：不可用（%2）").arg(name, to_q(each->error));
        } else {
            diag << QStringLiteral("%1：%2 个算子，版本 %3")
                            .arg(name)
                            .arg(static_cast<int>(each->ops.size()))
                            .arg(to_q(each->engine_version));
        }
    }
    diag << QStringLiteral("配置目录：%1")
                    .arg(store_.using_fallback_dir() ? QStringLiteral("回退到 %LOCALAPPDATA%（exe 目录不可写）")
                                                     : QStringLiteral("exe 同级 config/"));
    diag << QStringLiteral("作用域：离线=%1（本版只有离线按引擎选择执行；online/batch 已预留但界面不渲染）")
                    .arg(settings.engine_scope_offline.empty() ? QStringLiteral("跟随默认")
                                                               : to_q(settings.engine_scope_offline));
    view.diagnostic = diag.join(QStringLiteral("\n"));

    // ---- 日志段（schema v2）
    view.log_enabled = settings.log.enabled;
    view.diag_enabled = settings.log.diag_enabled;
    view.log_default_level = to_q(settings.log.default_level);
    view.log_dir = to_q(settings.log.log_dir);
    if (dva::log::is_initialized()) {
        const std::uint64_t filtered = dva::log::filtered_count();
        view.log_runtime_note = QStringLiteral("运行中：会话目录 %1；已过滤 %2 条")
                                        .arg(to_q(dva::log::current_session_dir()))
                                        .arg(static_cast<unsigned long long>(filtered));
    } else {
        view.log_runtime_note = QStringLiteral("日志未初始化");
    }
    return view;
}

namespace {

dva::log::level level_from_setting(const std::string &name)
{
    if (name == "trace") {
        return dva::log::level::trace;
    }
    if (name == "debug") {
        return dva::log::level::debug;
    }
    if (name == "warn") {
        return dva::log::level::warn;
    }
    if (name == "error") {
        return dva::log::level::error;
    }
    if (name == "critical") {
        return dva::log::level::critical;
    }
    return dva::log::level::info;
}

bool valid_level(const std::string &name)
{
    return name == "trace" || name == "debug" || name == "info" || name == "warn"
            || name == "error" || name == "critical";
}

QStringList to_qstring_list(const std::vector<std::string> &items)
{
    QStringList out;
    for (const std::string &each : items) {
        out << to_q(each);
    }
    return out;
}

} // namespace

bool SettingsPanelAdapter::apply(const ui::shell::SettingsView &view, QString *error,
                                 QStringList *restart_changed)
{
    const Settings previous = store_.current();
    if (restart_changed != nullptr) {
        restart_changed->clear(); // 失败路径上不留上一次的结论
    }
    Settings next = previous;
    const std::string name = view.engine_default.toStdString();
    if (name != "m2c" && name != "matlab") {
        if (error != nullptr) {
            *error = QStringLiteral("引擎名不合法：%1").arg(view.engine_default);
        }
        return false;
    }
    next.engine_default = name;
    next.mcr_root = view.mcr_root.toStdString();
    next.data_source_dir = view.data_source_dir.toStdString();
    next.data_local_dir = view.data_local_dir.toStdString();
    next.data_result_dir = view.data_result_dir.toStdString();
    // 监控策略：非法值**拒绝保存**，不静默回退（与日志级别同一条纪律）。
    const std::string policy = view.data_start_policy.toStdString();
    if (!valid_start_policy(policy)) {
        if (error != nullptr) {
            *error = QStringLiteral("监控启动策略不合法：%1").arg(view.data_start_policy);
        }
        return false;
    }
    next.data_start_policy = policy;
    next.data_backfill_days = view.data_backfill_days < 0 ? 0 : view.data_backfill_days;
    next.share_ip = view.share_ip.toStdString();
    next.share_user = view.share_user.toStdString();
    next.share_password = view.share_password.toStdString();
    next.share_folder = view.share_folder.toStdString();
    next.ui_theme = view.theme.toStdString();
    next.ui_font_px = view.font_px;

    // ---- 日志段：先校验，非法即拒绝保存（§6.1：非法值不得静默回退默认）
    const std::string log_level = view.log_default_level.toStdString();
    if (!valid_level(log_level)) {
        if (error != nullptr) {
            *error = QStringLiteral("日志级别不合法：%1").arg(view.log_default_level);
        }
        return false;
    }
    next.log.enabled = view.log_enabled;
    next.log.diag_enabled = view.diag_enabled;
    next.log.default_level = log_level;
    if (!view.log_dir.isEmpty()) {
        next.log.log_dir = view.log_dir.toStdString();
    }

    // 选 MCR 但没配目录 → 拒绝保存。
    // 否则重启后一片灰，用户不知道为什么（"我明明选了 MCR"）。
    if (next.engine_default == "matlab" && next.mcr_root.empty()) {
        if (error != nullptr) {
            *error = QStringLiteral("选择 MCR 引擎时必须先指定 MCR 目录（点“浏览…”选到 v99 那一层）");
        }
        return false;
    }
    // 选 MCR 但探不通 → 也拒绝保存。判据是**真探一次**，不是查文件存在。
    if (next.engine_default == "matlab") {
        apply_engine_environment(next);
        const bool ok = caps_.refresh(facade_, kEngineIdMatlab);
        if (!ok) {
            const EngineCapabilities::Info *info = caps_.info(kEngineIdMatlab);
            if (error != nullptr) {
                *error = QStringLiteral("MCR 检测未通过，未保存：%1")
                                 .arg(info != nullptr ? to_q(info->error)
                                                      : QStringLiteral("未知原因"));
            }
            apply_engine_environment(store_.current()); // 还原环境变量
            return false;
        }
    }

    std::string save_error;
    if (!store_.save(next, &save_error)) {
        if (error != nullptr) {
            *error = QStringLiteral("保存失败：%1").arg(to_q(save_error));
        }
        return false;
    }

    // §6.3 冻结：保存成功 ≠ 生效。日志开关/级别是可热切换项，这里立即应用；
    // 结构性项（目录/队列/容量）需重启，不阻塞保存，但要在返回里说清楚。
    if (dva::log::is_initialized()) {
        dva::log::config runtime;
        runtime.enabled = next.log.enabled;
        runtime.diag_enabled = next.log.diag_enabled;
        runtime.default_level = level_from_setting(next.log.default_level);
        const char *unsupported = nullptr;
        if (!dva::log::apply_runtime_config(runtime, &unsupported)) {
            // 配置落盘成功但 runtime apply 失败：回滚磁盘配置与运行态，避免 UI 报失败而重启后却采用新值。
            std::string rollback_error;
            const bool disk_rolled_back = store_.save(previous, &rollback_error);
            dva::log::config previous_runtime;
            previous_runtime.enabled = previous.log.enabled;
            previous_runtime.diag_enabled = previous.log.diag_enabled;
            previous_runtime.default_level = level_from_setting(previous.log.default_level);
            const char *rollback_runtime_error = nullptr;
            const bool runtime_rolled_back =
                    dva::log::apply_runtime_config(previous_runtime, &rollback_runtime_error);
            for (const auto &kv : previous.log.category_levels) {
                dva::log::set_category_level(kv.first.c_str(), level_from_setting(kv.second));
            }
            if (error != nullptr) {
                *error = QStringLiteral("日志运行态应用失败：%1；配置回滚：磁盘 %2，运行态 %3%4")
                                .arg(unsupported != nullptr ? to_q(unsupported)
                                                          : QStringLiteral("未知原因"))
                                .arg(disk_rolled_back ? QStringLiteral("成功")
                                                      : QStringLiteral("失败（%1）").arg(to_q(rollback_error)))
                                .arg(runtime_rolled_back ? QStringLiteral("成功")
                                                        : QStringLiteral("失败"))
                                .arg(!runtime_rolled_back && rollback_runtime_error != nullptr
                                             ? QStringLiteral("（%1）").arg(to_q(rollback_runtime_error))
                                             : QString());
            }
            return false;
        }
        // 分类级别也一并应用（仅级别，可热切换）。
        for (const auto &kv : next.log.category_levels) {
            dva::log::set_category_level(kv.first.c_str(), level_from_setting(kv.second));
        }
    }
    apply_engine_environment(next);
    router_.update(next);
    // 切到 m2c 时也重探一次：用户可能刚从 MCR 切回来，界面上的能力要跟着变。
    probe_engine(kEngineIdM2c, {});
    if (!next.mcr_root.empty()) {
        probe_engine(kEngineIdMatlab, next.mcr_root);
    }
    if (restart_changed != nullptr) {
        *restart_changed = to_qstring_list(restart_required_changes(previous, next));
    }
    return true;
}

QString SettingsPanelAdapter::probe(const QString &mcr_root, bool *ok)
{
    const std::string root = mcr_root.toStdString();
    if (root.empty()) {
        if (ok != nullptr) {
            *ok = false;
        }
        return QStringLiteral("没有指定 MCR 目录");
    }
    const QString text = probe_engine(kEngineIdMatlab, root);
    const EngineCapabilities::Info *info = caps_.info(kEngineIdMatlab);
    if (ok != nullptr) {
        *ok = (info != nullptr && info->ok);
    }
    // 探针**不改配置**：把环境变量还原成已保存的值，避免"点一下检测就把配置改了"。
    apply_engine_environment(store_.current());
    return text;
}

} // namespace app
} // namespace dva
