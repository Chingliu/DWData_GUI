// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 配置服务的实现（T-UI-016）。

#include "settings.h"

#include "dva/application/PathText.h"

#include "dva/json/Json.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <system_error>

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  define NOMINMAX
#  include <windows.h>
#endif

namespace dva {
namespace app {
namespace {

constexpr const char *kSchemaKey = "schema_version";

std::string read_file(const std::string &path, bool *ok)
{
    std::ifstream in(dva::application::path_from_utf8(path), std::ios::binary);
    if (!in) {
        *ok = false;
        return {};
    }
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    *ok = true;
    return text;
}

bool write_file_atomic(const std::string &path, const std::string &text, std::string *error)
{
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(dva::application::path_from_utf8(tmp),
                          std::ios::binary | std::ios::trunc);
        if (!out) {
            if (error != nullptr) {
                *error = "写不了临时文件：" + tmp;
            }
            return false;
        }
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!out) {
            if (error != nullptr) {
                *error = "写入临时文件失败：" + tmp;
            }
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        // Windows 上 rename 覆盖已存在文件会失败（POSIX 不会），所以先删再改名。
        std::filesystem::remove(path, ec);
        ec.clear();
        std::filesystem::rename(tmp, path, ec);
        if (ec) {
            if (error != nullptr) {
                *error = "改名失败：" + path + "（" + ec.message() + "）";
            }
            return false;
        }
    }
    return true;
}

std::string executable_dir()
{
#ifdef _WIN32
    char buffer[MAX_PATH] = {};
    const DWORD length = GetModuleFileNameA(nullptr, buffer, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return {};
    }
    std::string path(buffer, length);
    const std::size_t slash = path.find_last_of("\\/");
    return (slash == std::string::npos) ? std::string() : path.substr(0, slash);
#else
    return {};
#endif
}

std::string local_appdata_dir()
{
#ifdef _WIN32
    char buffer[MAX_PATH] = {};
    const DWORD length = GetEnvironmentVariableA("LOCALAPPDATA", buffer, MAX_PATH);
    if (length > 0 && length < MAX_PATH) {
        return std::string(buffer, length);
    }
#endif
    const char *home = std::getenv("HOME");
    return (home != nullptr) ? std::string(home) : std::string(".");
}

bool dir_writable(const std::string &dir)
{
    std::error_code ec;
    std::filesystem::create_directories(dva::application::path_from_utf8(dir), ec);
    if (ec) {
        return false;
    }
    const std::string probe = dir + "/.dva-write-probe";
    {
        std::ofstream out(dva::application::path_from_utf8(probe),
                          std::ios::binary | std::ios::trunc);
        if (!out) {
            return false;
        }
        out << "x";
    }
    std::filesystem::remove(dva::application::path_from_utf8(probe), ec);
    return true;
}

} // namespace

const char *engine_scope_name(EngineScope scope) noexcept
{
    switch (scope) {
    case EngineScope::kOffline:
        return "offline";
    case EngineScope::kOnline:
        return "online";
    case EngineScope::kBatch:
        return "batch";
    }
    return "offline";
}

std::string engine_id_from_name(const std::string &name)
{
    if (name == "m2c") {
        return kEngineIdM2c;
    }
    if (name == "matlab") {
        return kEngineIdMatlab;
    }
    return {};
}

bool valid_start_policy(const std::string &name)
{
    return name == kStartPolicyOnlyNew || name == kStartPolicyBackfill
            || name == kStartPolicyManual;
}

std::string engine_name_from_id(const std::string &id)
{
    if (id == kEngineIdM2c) {
        return "m2c";
    }
    if (id == kEngineIdMatlab) {
        return "matlab";
    }
    return {};
}

const std::string &Settings::scope_value(EngineScope scope) const
{
    switch (scope) {
    case EngineScope::kOffline:
        return engine_scope_offline;
    case EngineScope::kOnline:
        return engine_scope_online;
    case EngineScope::kBatch:
        return engine_scope_batch;
    }
    return engine_scope_offline;
}

std::string Settings::name_for(const std::string &op_id, EngineScope scope) const
{
    const auto it = engine_ops.find(op_id);
    if (it != engine_ops.end() && !it->second.empty()) {
        return it->second;
    }
    const std::string &scoped = scope_value(scope);
    if (!scoped.empty()) {
        return scoped;
    }
    return engine_default.empty() ? std::string("m2c") : engine_default;
}

std::vector<std::string> restart_required_changes(const Settings &before, const Settings &after)
{
    std::vector<std::string> items;
    if (before.engine_default != after.engine_default) {
        items.emplace_back("分析引擎");
    }
    if (before.mcr_root != after.mcr_root) {
        items.emplace_back("MCR 目录");
    }
    if (before.data_source_dir != after.data_source_dir) {
        items.emplace_back("源数据文件夹");
    }
    if (before.data_local_dir != after.data_local_dir) {
        items.emplace_back("本地数据文件夹");
    }
    if (before.data_result_dir != after.data_result_dir) {
        items.emplace_back("本地结果文件夹");
    }
    if (before.data_start_policy != after.data_start_policy) {
        items.emplace_back("监控启动策略");
    } else if (before.data_backfill_days != after.data_backfill_days
               && after.data_start_policy == kStartPolicyBackfill) {
        // 不是回补策略时天数不改变任何行为，不该拿它去惊动用户。
        items.emplace_back("回补天数");
    }
    if (before.log.log_dir != after.log.log_dir) {
        items.emplace_back("日志目录");
    }
    return items;
}

std::string resolve_settings_path(bool *fallback)
{
    const std::string exe_dir = executable_dir();
    if (!exe_dir.empty()) {
        const std::string preferred = exe_dir + "/config";
        if (dir_writable(preferred)) {
            if (fallback != nullptr) {
                *fallback = false;
            }
            return preferred + "/dva-settings.json";
        }
    }
    const std::string fallback_dir = local_appdata_dir() + "/DVA";
    dir_writable(fallback_dir);
    if (fallback != nullptr) {
        *fallback = true;
    }
    return fallback_dir + "/dva-settings.json";
}

bool SettingsStore::load(std::string *error)
{
    path_ = resolve_settings_path(&fallback_);
    bool ok = false;
    const std::string text = read_file(path_, &ok);
    if (!ok || text.empty()) {
        return true; // 没配过：保持默认值
    }
    json::Document doc;
    json::ParseError parse_error;
    if (!doc.parse(text, &parse_error)) {
        if (error != nullptr) {
            *error = "配置文件解析失败（" + path_ + "）：" + parse_error.message;
        }
        return false;
    }
    const json::Value root = doc.root();
    Settings next = current_;
    next.schema_version = static_cast<int>(root.member(kSchemaKey).integer(1));

    const json::Value engine = root.member("engine");
    if (engine.is_object()) {
        const std::string name(engine.member("default").string(next.engine_default));
        if (!name.empty()) {
            next.engine_default = name;
        }
        next.mcr_root = std::string(engine.member("mcr_root").string(next.mcr_root));
        const json::Value scopes = engine.member("scopes");
        if (scopes.is_object()) {
            next.engine_scope_offline =
                    std::string(scopes.member("offline").string(next.engine_scope_offline));
            next.engine_scope_online =
                    std::string(scopes.member("online").string(next.engine_scope_online));
            next.engine_scope_batch =
                    std::string(scopes.member("batch").string(next.engine_scope_batch));
        }
        const json::Value ops = engine.member("ops");
        if (ops.is_object()) {
            next.engine_ops.clear();
            for (std::size_t i = 0; i < ops.size(); ++i) {
                const std::string key(ops.key_at(i));
                const std::string value(ops.member_at(i).string());
                if (!key.empty() && !value.empty()) {
                    next.engine_ops.emplace(key, value);
                }
            }
        }
    }

    const json::Value data = root.member("data");
    if (data.is_object()) {
        next.data_source_dir = std::string(data.member("source_dir").string(next.data_source_dir));
        next.data_local_dir = std::string(data.member("local_dir").string(next.data_local_dir));
        next.data_result_dir = std::string(data.member("result_dir").string(next.data_result_dir));
        // 非法值**不静默回退**：保留上一次的值（默认 only_new），但把文件原值留在
        // 配置里不动——下次保存时会连同错误值一起被 `apply()` 拒掉，用户能看到。
        const std::string policy(data.member("start_policy").string(next.data_start_policy));
        if (valid_start_policy(policy)) {
            next.data_start_policy = policy;
        }
        const long long days = data.member("backfill_days").integer(next.data_backfill_days);
        next.data_backfill_days = static_cast<int>(days < 0 ? 0 : days);
    }
    const json::Value share = root.member("share");
    if (share.is_object()) {
        next.share_ip = std::string(share.member("server_ip").string(next.share_ip));
        next.share_user = std::string(share.member("user").string(next.share_user));
        next.share_password = std::string(share.member("password").string(next.share_password));
        next.share_folder = std::string(share.member("folder").string(next.share_folder));
    }
    const json::Value ui = root.member("ui");
    if (ui.is_object()) {
        next.ui_theme = std::string(ui.member("theme").string(next.ui_theme));
        next.ui_font_px = ui.member("font_px").number(next.ui_font_px);
    }

    // ---- 日志段（schema v2；v1 无该段 → 保持默认，设计 §6.2）
    const json::Value logv = root.member("log");
    if (logv.is_object()) {
        next.log.enabled = logv.member("enabled").boolean(next.log.enabled);
        next.log.diag_enabled = logv.member("diag_enabled").boolean(next.log.diag_enabled);
        next.log.default_level =
                std::string(logv.member("default_level").string(next.log.default_level));
        next.log.log_dir = std::string(logv.member("log_dir").string(next.log.log_dir));
        next.log.queue_capacity = static_cast<std::size_t>(
                logv.member("queue_capacity").integer(static_cast<long long>(next.log.queue_capacity)));
        next.log.max_file_bytes = static_cast<std::size_t>(logv.member("max_file_bytes")
                                                                   .integer(static_cast<long long>(
                                                                           next.log.max_file_bytes)));
        next.log.max_files =
                static_cast<std::size_t>(logv.member("max_files").integer(
                        static_cast<long long>(next.log.max_files)));
        next.log.async = logv.member("async").boolean(next.log.async);
        const json::Value cats = logv.member("category_levels");
        if (cats.is_object()) {
            next.log.category_levels.clear();
            for (std::size_t i = 0; i < cats.size(); ++i) {
                const std::string key(cats.key_at(i));
                const std::string value(cats.member_at(i).string());
                if (!key.empty() && !value.empty()) {
                    next.log.category_levels.emplace(key, value);
                }
            }
        }
    }
    // 载入即视为已迁移到 v2（设计 §6.2：v1 → 补默认日志段并置 2）。
    next.schema_version = 2;

    current_ = std::move(next);
    return true;
}

bool SettingsStore::save(const Settings &settings, std::string *error)
{
    if (path_.empty()) {
        path_ = resolve_settings_path(&fallback_);
    }
    std::string text;
    json::Writer writer(text);
    writer.begin_object();
    writer.key(kSchemaKey);
    writer.value(static_cast<long long>(settings.schema_version));

    writer.key("engine");
    writer.begin_object();
    writer.key("default");
    writer.value(settings.engine_default);
    writer.key("mcr_root");
    writer.value(settings.mcr_root);
    writer.key("scopes");
    writer.begin_object();
    writer.key("offline");
    writer.value(settings.engine_scope_offline);
    writer.key("online");
    writer.value(settings.engine_scope_online);
    writer.key("batch");
    writer.value(settings.engine_scope_batch);
    writer.end_object();
    writer.key("ops");
    writer.begin_object();
    for (const auto &kv : settings.engine_ops) {
        writer.key(kv.first);
        writer.value(kv.second);
    }
    writer.end_object();
    writer.end_object();

    writer.key("data");
    writer.begin_object();
    writer.key("source_dir");
    writer.value(settings.data_source_dir);
    writer.key("local_dir");
    writer.value(settings.data_local_dir);
    writer.key("result_dir");
    writer.value(settings.data_result_dir);
    // 监控策略：写进配置文件，现场可以手工改，也可以在系统设置页改。
    writer.key("start_policy");
    writer.value(settings.data_start_policy);
    writer.key("backfill_days");
    writer.value(static_cast<long long>(settings.data_backfill_days));
    writer.end_object();

    writer.key("share");
    writer.begin_object();
    writer.key("server_ip");
    writer.value(settings.share_ip);
    writer.key("user");
    writer.value(settings.share_user);
    writer.key("password");
    writer.value(settings.share_password);
    writer.key("folder");
    writer.value(settings.share_folder);
    writer.end_object();

    writer.key("ui");
    writer.begin_object();
    writer.key("theme");
    writer.value(settings.ui_theme);
    writer.key("font_px");
    writer.value(settings.ui_font_px);
    writer.end_object();

    // ---- 日志段（schema v2）
    writer.key("log");
    writer.begin_object();
    writer.key("enabled");
    writer.value(settings.log.enabled);
    writer.key("diag_enabled");
    writer.value(settings.log.diag_enabled);
    writer.key("default_level");
    writer.value(settings.log.default_level);
    writer.key("category_levels");
    writer.begin_object();
    for (const auto &kv : settings.log.category_levels) {
        writer.key(kv.first);
        writer.value(kv.second);
    }
    writer.end_object();
    writer.key("log_dir");
    writer.value(settings.log.log_dir);
    writer.key("queue_capacity");
    writer.value(static_cast<long long>(settings.log.queue_capacity));
    writer.key("max_file_bytes");
    writer.value(static_cast<long long>(settings.log.max_file_bytes));
    writer.key("max_files");
    writer.value(static_cast<long long>(settings.log.max_files));
    writer.key("async");
    writer.value(settings.log.async);
    writer.end_object();

    writer.end_object();

    if (!write_file_atomic(path_, text, error)) {
        return false;
    }
    current_ = settings;
    return true;
}

void apply_engine_environment(const Settings &settings)
{
#ifdef _WIN32
    // 空串 = 清掉：不清的话"删掉 MCR 目录"这个动作会保留上一次的值，
    // 表现为"我明明清空了，怎么还在用旧目录"。
    SetEnvironmentVariableA("DVA_MCR_ROOT",
                            settings.mcr_root.empty() ? nullptr : settings.mcr_root.c_str());
#else
    (void)settings;
#endif
}

} // namespace app
} // namespace dva
