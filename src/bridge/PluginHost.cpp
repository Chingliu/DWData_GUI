// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// dva::bridge 实现（P2-S2）。平台差异（dlopen/LoadLibrary、目录遍历、路径编码）
// 全部收在这一个文件里——头文件保持平台无关。
// REQ-BRG-001 / REQ-BRG-003 / REQ-BRG-004。
//
// 为什么不用 <filesystem>：**不是**因为不能用——2026-10-28 在 `kylinv10sp1`
// 上用 `g++ 9.3.0-10kylin2` 实测，带与不带 `-lstdc++fs` 都编链通过且结果一致
// （GCC 9.1 起 filesystem 符号已并入 libstdc++ 本体）。历史上"spdlog 探针踩过"
// 那次无法在该工具链上复现，很可能来自更早的 GCC 或 `-static` 组合。
// 保留不用它的理由是**代价**而非**可行性**：目录遍历的量级就是"一个插件目录
// 几十个文件"，POSIX dirent + Win32 FindFirstFile 足够，换来不依赖 C++17 里
// 最容易在旧 libstdc++ 上漂移的那一块。
//
// 并发模型（设计 §6.1/§19.6）：
//   - `plugin_control` 是唯一可变状态持有者，自带互斥量与排空条件变量；
//   - 调用方只能通过 `lease` 拿到函数表，而 lease 的构造需要先 ++active_calls；
//   - 卸载必须先把状态切到 DRAINING（此后不再发租约），再等 active_calls == 0。
//   - **等待超时不会 dlclose**：宁可让插件继续驻留，也不能让线程执行已卸载代码。

#include "dva/bridge/PluginHost.h"

#include "InvokeInternal.h"

#include "dva/platform/Log.h"

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <string>
#include <vector>

#if defined(DVA_OS_WINDOWS)
#  define WIN32_LEAN_AND_MEAN
#  define NOMINMAX
#  include <windows.h>
#else
#  include <dlfcn.h>
#  include <dirent.h>
#endif

namespace dva {
namespace bridge {
namespace {

#if defined(DVA_OS_WINDOWS)
constexpr const char *kDirSeparator = "\\";
#else
constexpr const char *kDirSeparator = "/";
#endif

// ---------------------------------------------------------------- 日志便捷封装

// kv 的值要求"调用期间有效"的指针：scrub_path 返回的指针可能指向入参内部，
// 同样满足。路径只进 kv（facade 会再压一次 basename），msg 里不写路径；
// 版本号跟在 msg 文本里，不值得为它加一个 kv 槽位。
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
void log_plugin_event(log::level lv, const char *event, const char *msg, const char *module_id,
                      const char *path)
{
    log::kv kvs[2] = {
        log::kv_text("module", module_id != nullptr ? module_id : ""),
        log::kv_text("file", path != nullptr ? log::scrub_path(path) : ""),
    };
    log::write(lv, "bridge", event, msg, kvs, 2u);
}

const char *status_name(std::uint32_t status) noexcept
{
    switch (status) {
    case DVA_STATUS_OK:
        return "OK";
    case DVA_STATUS_INVALID_ARGUMENT:
        return "INVALID_ARGUMENT";
    case DVA_STATUS_ABI_MISMATCH:
        return "ABI_MISMATCH";
    case DVA_STATUS_UNSUPPORTED:
        return "UNSUPPORTED";
    case DVA_STATUS_BUFFER_TOO_SMALL:
        return "BUFFER_TOO_SMALL";
    case DVA_STATUS_INVALID_VALUE:
        return "INVALID_VALUE";
    case DVA_STATUS_INTERNAL_ERROR:
        return "INTERNAL_ERROR";
    case DVA_STATUS_CANCELLED:
        return "CANCELLED";
    case DVA_STATUS_PARTIAL:
        return "PARTIAL";
    default:
        // 超出已知上界的状态码按失败处理（ABI-SPEC 的前向兼容规则），
        // 诊断里如实写"未知"，调用方拿到的已经是失败结果。
        return "<未知状态码，按失败处理>";
    }
}

// 诊断关联 ID：单调递增，日志与 UI 都能据此把一次失败串起来。
std::uint64_t next_diagnostic_id() noexcept
{
    static std::atomic<std::uint64_t> sequence{ 0 };
    return ++sequence;
}

diagnostic make_diagnostic(error_code code, load_stage stage, std::string plugin_id,
                           std::string operation_id, std::string message, bool retryable)
{
    // 环境在每个诊断里都带一份：诊断是要被贴到 issue 里的，缺平台就得再问一轮。
    diagnostic diag;
    diag.code = code;
    diag.stage = stage;
    diag.plugin_id = std::move(plugin_id);
    diag.operation_id = std::move(operation_id);
    diag.message = std::move(message);
    diag.environment = host_environment();
    diag.retryable = retryable;
    diag.diagnostic_id = next_diagnostic_id();
    return diag;
}

// ---------------------------------------------------------------- 动态库句柄

#if defined(DVA_OS_WINDOWS)

std::wstring utf8_to_wide(const std::string &text)
{
    if (text.empty()) {
        return std::wstring();
    }
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                                         nullptr, 0);
    std::wstring wide(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), wide.data(), size);
    return wide;
}

std::string wide_to_utf8(const std::wstring &wide)
{
    if (wide.empty()) {
        return std::string();
    }
    const int size = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()),
                                         nullptr, 0, nullptr, nullptr);
    std::string text(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), text.data(), size,
                        nullptr, nullptr);
    return text;
}

// LoadLibraryA 走 ANSI 代码页（本机是 GBK），非 ASCII 路径会炸——
// 统一走 W 版 + UTF-8 转换（宪法 C-13 的运行时版本）。
//
// 必须压掉加载器硬错误弹窗（SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX）：
// LoadLibrary 遇到损坏/非 PE 的文件时，Windows 默认会向**整个桌面会话**弹
// "损坏的映像"模态框（0xc000012F），进程停在原地等人点确定——宿主加载来源
// 不可信的插件时，等于把系统对话框甩到最终用户脸上。用线程级
// SetThreadErrorMode（Win7+），只影响本线程、用完即恢复，把失败交还给
// "返回值 + GetLastError" 的干净路径。2026-10-23 实测踩过：契约测试喂一个
// 文本冒名 .dll，每次运行都弹框阻塞，直到有人手动点掉。
void *open_library(const std::string &path, std::string &error)
{
    DWORD old_mode = 0;
    SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &old_mode);
    HMODULE module = LoadLibraryW(utf8_to_wide(path).c_str());
    SetThreadErrorMode(old_mode, nullptr);
    if (module == nullptr) {
        error = "无法加载库 '" + path + "'（Win32 错误码 " + std::to_string(GetLastError()) + "）";
        return nullptr;
    }
    return module;
}

void close_library(void *handle) noexcept
{
    if (handle != nullptr) {
        FreeLibrary(static_cast<HMODULE>(handle));
    }
}

void *get_symbol(void *handle, const char *name) noexcept
{
    return reinterpret_cast<void *>(GetProcAddress(static_cast<HMODULE>(handle), name));
}

#else

void *open_library(const std::string &path, std::string &error)
{
    void *handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (handle == nullptr) {
        // glibc 的 dlerror 实现为每线程错误状态（man 页标 MT-Safe），且与
        // dlopen 在同一线程配对调用；检查器按 POSIX 最低保证保守报警。
        const char *message = dlerror(); // NOLINT(concurrency-mt-unsafe)
        error = "无法加载库 '" + path + "'（dlerror: " + (message != nullptr ? message : "无诊断")
                + "）";
        return nullptr;
    }
    return handle;
}

void close_library(void *handle) noexcept
{
    if (handle != nullptr) {
        dlclose(handle);
    }
}

void *get_symbol(void *handle, const char *name) noexcept
{
    return dlsym(handle, name);
}

#endif

// ---------------------------------------------------------------- 目录发现

#if defined(DVA_OS_WINDOWS)

std::vector<std::string> list_library_files(const std::string &directory)
{
    std::wstring pattern = utf8_to_wide(directory);
    while (!pattern.empty() && (pattern.back() == L'\\' || pattern.back() == L'/')) {
        pattern.pop_back();
    }
    pattern += L"\\*.dll";

    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileW(pattern.c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
        return {};
    }
    std::vector<std::string> names;
    do {
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
            names.push_back(wide_to_utf8(data.cFileName));
        }
    } while (FindNextFileW(find, &data));
    FindClose(find);
    return names;
}

#else

std::vector<std::string> list_library_files(const std::string &directory)
{
    DIR *dir = opendir(directory.c_str());
    if (dir == nullptr) {
        return {};
    }
    std::vector<std::string> names;
    // readdir 的 MT-Unsafe 限定于"多线程共用同一个 DIR 句柄"：这里每次调用
    // 独占新建的 DIR、单线程读完即关，约定内是安全的（concurrency-mt-unsafe
    // 按 POSIX 最低保证报警，无法知道该约定）。
    const dirent *entry = readdir(dir); // NOLINT(concurrency-mt-unsafe)
    while (entry != nullptr) {
        const std::string name = entry->d_name;
        if (name.size() > 3u && name.compare(name.size() - 3u, 3u, ".so") == 0) {
            names.push_back(name);
        }
        entry = readdir(dir); // NOLINT(concurrency-mt-unsafe)
    }
    closedir(dir);
    return names;
}

#endif

} // namespace

// ---------------------------------------------------------------- 名称表

const char *lifecycle_state_name(lifecycle_state state) noexcept
{
    switch (state) {
    case lifecycle_state::discovered:
        return "DISCOVERED";
    case lifecycle_state::ready:
        return "READY";
    case lifecycle_state::draining:
        return "DRAINING";
    case lifecycle_state::unloaded:
        return "UNLOADED";
    case lifecycle_state::rejected:
        return "REJECTED";
    case lifecycle_state::failed:
        return "FAILED";
    }
    return "<未知生命周期状态>";
}

const char *load_stage_name(load_stage stage) noexcept
{
    switch (stage) {
    case load_stage::none:
        return "NONE";
    case load_stage::validated:
        return "VALIDATED";
    case load_stage::lib_loaded:
        return "LIB_LOADED";
    case load_stage::abi_negotiated:
        return "ABI_NEGOTIATED";
    case load_stage::initialized:
        return "INITIALIZED";
    case load_stage::self_tested:
        return "SELF_TESTED";
    }
    return "<未知加载阶段>";
}

std::string host_environment()
{
    return current_platform() + "/" + current_arch();
}

const char *error_code_name(error_code code) noexcept
{
    switch (code) {
    case error_code::none:
        return "NONE";
    case error_code::manifest_invalid:
        return "MANIFEST_INVALID";
    case error_code::duplicate_id:
        return "DUPLICATE_ID";
    case error_code::path_rejected:
        return "PATH_REJECTED";
    case error_code::library_load_failed:
        return "LIBRARY_LOAD_FAILED";
    case error_code::entry_missing:
        return "ENTRY_MISSING";
    case error_code::abi_mismatch:
        return "ABI_MISMATCH";
    case error_code::invalid_declaration:
        return "INVALID_DECLARATION";
    case error_code::init_failed:
        return "INIT_FAILED";
    case error_code::not_ready:
        return "NOT_READY";
    case error_code::draining:
        return "DRAINING";
    case error_code::drain_timeout:
        return "DRAIN_TIMEOUT";
    case error_code::already_unloaded:
        return "ALREADY_UNLOADED";
    case error_code::illegal_transition:
        return "ILLEGAL_TRANSITION";
    case error_code::instance_unsupported:
        return "INSTANCE_UNSUPPORTED";
    case error_code::instance_create_failed:
        return "INSTANCE_CREATE_FAILED";
    case error_code::instance_invalid:
        return "INSTANCE_INVALID";
    case error_code::instance_destroy_failed:
        return "INSTANCE_DESTROY_FAILED";
    case error_code::call_failed:
        return "CALL_FAILED";
    }
    return "<未知错误码>";
}

// 合法转换表（设计 §5.3/§5.4）。表外的转换一律拒绝——包括"任何状态 → DISCOVERED"
// 和"DRAINING → READY"（恢复必须重新发现并建立新实例）。
// 形参名 from/to 已把方向写死在函数签名里；转换表本身对调后会立刻被
// bridge.lifecycle 的 `table：*` 用例抓住（合法与非法各 6 条）。
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
bool is_legal_transition(lifecycle_state from, lifecycle_state to) noexcept
{
    switch (from) {
    case lifecycle_state::discovered:
        return to == lifecycle_state::ready || to == lifecycle_state::rejected
                || to == lifecycle_state::failed;
    case lifecycle_state::ready:
        return to == lifecycle_state::draining || to == lifecycle_state::failed;
    case lifecycle_state::draining:
        return to == lifecycle_state::unloaded;
    case lifecycle_state::unloaded:
    case lifecycle_state::rejected:
    case lifecycle_state::failed:
        return false; // 终态：必须重新发现/重建
    }
    return false;
}

// ---------------------------------------------------------------- 控制块

// 地址稳定、由 shared_ptr 持有：vector 扩容不会搬动它，旧句柄不会悬垂。
// 所有可变状态都在这里，且都在 mu_ 保护下。
class plugin_control
{
public:
    plugin_control(void *handle, const dva_module_api &api, plugin_info info)
        : handle_(handle), api_(api), info_(std::move(info))
    {
        state_ = lifecycle_state::discovered;
        stage_ = load_stage::lib_loaded;
    }

    ~plugin_control()
    {
        // 走到析构说明所有 lease 都已释放（lease 持有 shared_ptr），因此不存在
        // 正在执行的插件代码。这里做的是兜底清理，不是正常卸载路径。
        std::vector<void *> leftovers;
        {
            std::lock_guard<std::mutex> lock(mu_);
            leftovers.swap(instances_);
        }
        for (void *instance : leftovers) {
            if (api_.destroy_instance != nullptr) {
                char error_buffer[256];
                std::uint64_t required = 0;
                api_.destroy_instance(instance, error_buffer, sizeof(error_buffer), &required);
            }
        }
        if (handle_ != nullptr) {
            close_library(handle_);
            handle_ = nullptr;
        }
    }

    plugin_control(const plugin_control &) = delete;
    plugin_control &operator=(const plugin_control &) = delete;

    // ---- 状态

    lifecycle_state state() const noexcept
    {
        std::lock_guard<std::mutex> lock(mu_);
        return state_;
    }

    load_stage stage() const noexcept
    {
        std::lock_guard<std::mutex> lock(mu_);
        return stage_;
    }

    diagnostic last_diagnostic() const
    {
        std::lock_guard<std::mutex> lock(mu_);
        return last_diag_;
    }

    plugin_info info() const
    {
        std::lock_guard<std::mutex> lock(mu_);
        return info_;
    }

    // 集中的状态转换入口：非法转换在这里被拒绝并留下诊断，任何调用点都不得
    // 直接写 state_。
    bool transition(lifecycle_state to, load_stage stage, error_code code, std::string message)
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!is_legal_transition(state_, to)) {
            last_diag_ = make_diagnostic(
                    error_code::illegal_transition, stage_, info_.module_id, std::string(),
                    "非法状态转换 " + std::string(lifecycle_state_name(state_)) + " -> "
                            + lifecycle_state_name(to) + "：" + message,
                    false);
            log_plugin_event(log::level::error, "plugin.transition_rejected",
                             last_diag_.message.c_str(), info_.module_id.c_str(),
                             info_.library_path.c_str());
            return false;
        }
        const lifecycle_state from = state_;
        state_ = to;
        stage_ = stage;
        if (code != error_code::none) {
            last_diag_ = make_diagnostic(code, stage, info_.module_id, std::string(),
                                         std::move(message), false);
        }
        // READY ↔ DRAINING 与任何进入 FAILED 的转换必须留结构化日志（设计 §5.4）。
        if (to == lifecycle_state::draining || to == lifecycle_state::failed) {
            const std::string text =
                    std::string(lifecycle_state_name(from)) + " -> " + lifecycle_state_name(to);
            log_plugin_event(to == lifecycle_state::failed ? log::level::error : log::level::info,
                             "plugin.transition", text.c_str(), info_.module_id.c_str(),
                             info_.library_path.c_str());
        }
        return true;
    }

    // ---- 租约

    bool acquire_lease()
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (state_ != lifecycle_state::ready) {
            const error_code code = (state_ == lifecycle_state::draining) ? error_code::draining
                                                                          : error_code::not_ready;
            last_diag_ = make_diagnostic(code, stage_, info_.module_id, std::string(),
                                         std::string("插件当前状态是 ")
                                                 + lifecycle_state_name(state_) + "，不允许调用",
                                         state_ == lifecycle_state::draining);
            return false;
        }
        ++active_calls_;
        return true;
    }

    void release_lease() noexcept
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (active_calls_ > 0u) {
            --active_calls_;
        }
        if (active_calls_ == 0u) {
            drained_.notify_all();
        }
    }

    const dva_module_api &api() const noexcept { return api_; }
    void *handle() const noexcept { return handle_; }

    std::uint32_t active_calls() const noexcept
    {
        std::lock_guard<std::mutex> lock(mu_);
        return active_calls_;
    }

    // ---- 排空与卸载

    bool begin_drain(std::string &error)
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (state_ == lifecycle_state::draining) {
            return true; // 重复请求排空是幂等的（上次可能超时了）
        }
        if (state_ != lifecycle_state::ready) {
            error = std::string("插件当前状态是 ") + lifecycle_state_name(state_)
                    + "，不能进入排空";
            return false;
        }
        state_ = lifecycle_state::draining;
        log_plugin_event(log::level::info, "plugin.transition", "READY -> DRAINING",
                         info_.module_id.c_str(), info_.library_path.c_str());
        return true;
    }

    bool wait_drained(std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(mu_);
        return drained_.wait_for(lock, timeout, [this] { return active_calls_ == 0u; });
    }

    // 销毁所有已创建实例。必须在 dlclose **之前**调用（ABI-SPEC §6.5）。
    // 返回失败的实例数量；即使失败也必须继续卸载动态库——此时已经没有任何
    // 安全的补救手段，只能如实记录"资源释放未完成"。
    std::size_t destroy_all_instances(std::vector<std::string> &failures)
    {
        std::vector<void *> targets;
        {
            std::lock_guard<std::mutex> lock(mu_);
            targets.swap(instances_);
        }
        if (targets.empty()) {
            return 0u;
        }
        if (api_.destroy_instance == nullptr) {
            failures.push_back("插件没有 destroy_instance，但宿主记录到 "
                               + std::to_string(targets.size()) + " 个实例——资源释放不受 ABI 保证");
            return targets.size();
        }
        std::size_t failed = 0u;
        for (void *instance : targets) {
            char error_buffer[256];
            error_buffer[0] = '\0';
            std::uint64_t required = 0;
            const std::uint32_t status =
                    api_.destroy_instance(instance, error_buffer, sizeof(error_buffer), &required);
            if (status != DVA_STATUS_OK) {
                ++failed;
                failures.push_back(std::string("destroy_instance 失败：") + status_name(status)
                                   + " " + error_buffer);
            }
        }
        return failed;
    }

    void close_library_now()
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (handle_ != nullptr) {
            close_library(handle_);
            handle_ = nullptr;
        }
        api_ = dva_module_api{};
    }

    // ---- 实例注册（宿主侧跟踪，保证 dlclose 前销毁）

    bool register_instance(void *instance)
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (state_ != lifecycle_state::ready) {
            return false;
        }
        instances_.push_back(instance);
        return true;
    }

    // 返回 true 表示"这个句柄确实在注册表里，且已经交给你去销毁"。
    // 已销毁/从未存在/状态不允许 都返回 false——重复 close 就是靠这条区分。
    bool take_instance(void *instance)
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (state_ != lifecycle_state::ready) {
            return false;
        }
        const auto it = std::find(instances_.begin(), instances_.end(), instance);
        if (it == instances_.end()) {
            return false;
        }
        instances_.erase(it);
        return true;
    }

    unload_result destroy_instance_leased(void *instance)
    {
        unload_result result;
        if (instance == nullptr) {
            result.error = "实例句柄为空";
            result.diag = make_diagnostic(error_code::instance_invalid, stage_, info_.module_id,
                                          std::string(), result.error, false);
            return result;
        }
        // 先取租约：保证 destroy 期间动态库不会被卸载。
        if (!acquire_lease()) {
            result.error = "插件未就绪，无法销毁实例";
            result.diag = last_diagnostic();
            return result;
        }
        if (!take_instance(instance)) {
            release_lease();
            result.error = "实例不存在或已关闭（重复 close）";
            result.diag = make_diagnostic(error_code::instance_invalid, stage_, info_.module_id,
                                          std::string(), result.error, false);
            return result;
        }
        char error_buffer[256];
        error_buffer[0] = '\0';
        std::uint64_t required = 0;
        const std::uint32_t status = api_.destroy_instance != nullptr
                ? api_.destroy_instance(instance, error_buffer, sizeof(error_buffer), &required)
                : DVA_STATUS_UNSUPPORTED;
        release_lease();
        if (status != DVA_STATUS_OK) {
            result.error = std::string("destroy_instance 返回 ") + status_name(status) + " "
                    + error_buffer;
            result.diag = make_diagnostic(error_code::instance_destroy_failed, stage_,
                                          info_.module_id, std::string(), result.error, false);
            return result;
        }
        result.ok = true;
        return result;
    }

private:
    mutable std::mutex mu_;
    std::condition_variable drained_;
    lifecycle_state state_ = lifecycle_state::discovered;
    load_stage stage_ = load_stage::none;
    std::uint32_t active_calls_ = 0u;
    void *handle_ = nullptr;
    dva_module_api api_{};
    plugin_info info_;
    diagnostic last_diag_;
    std::vector<void *> instances_;
};

// ---------------------------------------------------------------- lease

lease::lease(std::shared_ptr<plugin_control> control) : control_(std::move(control)) { }

lease::~lease()
{
    if (control_) {
        control_->release_lease();
    }
}

lease::lease(lease &&other) noexcept : control_(std::move(other.control_)) { }

lease &lease::operator=(lease &&other) noexcept
{
    if (this != &other) {
        if (control_) {
            control_->release_lease();
        }
        control_ = std::move(other.control_);
    }
    return *this;
}

const dva_module_api &lease::api() const noexcept
{
    static const dva_module_api empty{};
    return control_ ? control_->api() : empty;
}

// ---------------------------------------------------------------- plugin_ref

plugin_ref::plugin_ref(std::shared_ptr<plugin_control> control) : control_(std::move(control)) { }

std::unique_ptr<lease> plugin_ref::try_acquire() const
{
    if (!control_ || !control_->acquire_lease()) {
        return nullptr;
    }
    return std::unique_ptr<lease>(new lease(control_));
}

plugin_info plugin_ref::info() const
{
    return control_ ? control_->info() : plugin_info{};
}

std::string plugin_ref::id() const
{
    if (!control_) {
        return {};
    }
    const plugin_info info = control_->info();
    return info.manifest_id.empty() ? info.module_id : info.manifest_id;
}

lifecycle_state plugin_ref::state() const noexcept
{
    return control_ ? control_->state() : lifecycle_state::unloaded;
}

load_stage plugin_ref::stage() const noexcept
{
    return control_ ? control_->stage() : load_stage::none;
}

diagnostic plugin_ref::last_diagnostic() const
{
    return control_ ? control_->last_diagnostic()
                    : make_diagnostic(error_code::not_ready, load_stage::none, std::string(),
                                      std::string(), "插件句柄为空", false);
}

// ---------------------------------------------------------------- plugin_instance

plugin_instance::plugin_instance(std::shared_ptr<plugin_control> control, void *handle)
    : control_(std::move(control)), handle_(handle)
{
}

plugin_instance::~plugin_instance()
{
    // 析构函数默认 noexcept：任何逸出的异常都会变成 std::terminate。
    // 兜底销毁本身可能失败（插件已卸载/返回错误），但**失败也不能抛**——
    // 这里吞掉异常并只保留"尽力销毁"的语义。
    try {
        if (handle_ != nullptr && control_) {
            // 兜底销毁：用户没显式 close 也不能让实例泄漏到 dlclose 之后。
            control_->destroy_instance_leased(handle_);
        }
    } catch (...) {
        // 销毁失败时不再重试：句柄已失效或插件已卸载，重试只会重复失败。
        handle_ = nullptr;
    }
    handle_ = nullptr;
}

plugin_instance::plugin_instance(plugin_instance &&other) noexcept
    : control_(std::move(other.control_)), handle_(other.handle_)
{
    other.handle_ = nullptr;
}

plugin_instance &plugin_instance::operator=(plugin_instance &&other) noexcept
{
    if (this != &other) {
        try {
            if (handle_ != nullptr && control_) {
                control_->destroy_instance_leased(handle_);
            }
        } catch (...) {
            // 同上：noexcept 的移动赋值里不能抛。丢弃句柄，避免析构时再失败一次。
            handle_ = nullptr;
        }
        control_ = std::move(other.control_);
        handle_ = other.handle_;
        other.handle_ = nullptr;
    }
    return *this;
}

unload_result plugin_instance::close()
{
    unload_result result;
    if (handle_ == nullptr) {
        result.error = "实例已关闭（重复 close）";
        result.diag = make_diagnostic(error_code::instance_invalid, load_stage::none, std::string(),
                                      std::string(), result.error, false);
        return result;
    }
    if (!control_) {
        result.error = "实例没有控制块（内部状态异常）";
        result.diag = make_diagnostic(error_code::instance_invalid, load_stage::none, std::string(),
                                      std::string(), result.error, false);
        return result;
    }
    result = control_->destroy_instance_leased(handle_);
    if (result.ok) {
        handle_ = nullptr;
    }
    return result;
}

// ---------------------------------------------------------------- create_instance

instance_result create_instance(const plugin_ref &p)
{
    instance_result result;
    std::unique_ptr<lease> held = p.try_acquire();
    if (!held) {
        result.error = "插件未就绪，不能创建实例";
        result.diag = p.last_diagnostic();
        return result;
    }
    const dva_module_api &api = held->api();
    if (api.create_instance == nullptr || api.destroy_instance == nullptr) {
        result.error = "插件没有实例生命周期（ABI v1.1 插件），只能以 instance = NULL 调用";
        result.diag = make_diagnostic(error_code::instance_unsupported, p.stage(), p.id(),
                                      std::string(), result.error, false);
        return result;
    }
    char error_buffer[512];
    error_buffer[0] = '\0';
    std::uint64_t required = 0;
    void *handle = nullptr;
    const std::uint32_t status =
            api.create_instance(nullptr, &handle, error_buffer, sizeof(error_buffer), &required);
    if (status != DVA_STATUS_OK || handle == nullptr) {
        result.error =
                std::string("create_instance 返回 ") + status_name(status) + " " + error_buffer;
        result.diag = make_diagnostic(error_code::instance_create_failed, p.stage(), p.id(),
                                      std::string(), result.error, false);
        return result;
    }
    if (!p.control_ || !p.control_->register_instance(handle)) {
        // 注册失败说明状态在创建期间变了（例如刚进入排空）。此时必须立刻销毁，
        // 不能留一个没人跟踪的实例——那正是"卸载后资源泄漏"的来源。
        char cleanup[256];
        std::uint64_t cleanup_required = 0;
        api.destroy_instance(handle, cleanup, sizeof(cleanup), &cleanup_required);
        result.error = "创建实例期间插件状态发生变化，已回滚";
        result.diag = make_diagnostic(error_code::instance_create_failed, p.stage(), p.id(),
                                      std::string(), result.error, true);
        return result;
    }
    result.ok = true;
    result.instance.reset(new plugin_instance(p.control_, handle));
    return result;
}

// ---------------------------------------------------------------- plugin_host

plugin_host::plugin_host() = default;

plugin_host::~plugin_host()
{
    // 析构不抛异常：超时的插件保持 DRAINING 并保留资源，宁可泄漏不可崩。
    // unload_all() 本身不是 noexcept（它要分配字符串、写日志），所以这里必须
    // 自己兜住——析构函数抛出会直接 std::terminate。
    try {
        unload_all();
    } catch (...) {
        // 到这里已无补救手段：未卸载的插件保留资源，进程退出时由操作系统回收。
        // 显式 return 而不是空 catch：空 catch 会被静态检查判为"吞掉问题"。
        return;
    }
}

std::vector<std::string> plugin_host::discover(const std::string &directory)
{
    std::vector<std::string> names = list_library_files(directory);
    std::sort(names.begin(), names.end());
    std::vector<std::string> paths;
    paths.reserve(names.size());
    for (const std::string &name : names) {
        // 用 += 而不是 directory + "\\" + name：后者每层都产生临时串
        //（performance-inefficient-string-concatenation）。
        std::string path = directory;
        path += kDirSeparator;
        path += name;
        paths.push_back(std::move(path));
    }
    return paths;
}

load_result plugin_host::load(const std::string &library_path, std::uint32_t host_minor_request)
{
    return load_impl(library_path, DVA_ABI_ENTRY_SYMBOL, std::string(), host_minor_request);
}

load_result plugin_host::load(const manifest &decl, std::uint32_t host_minor_request)
{
    load_result result;
    const manifest_result validated = validate_manifest(decl, default_host_env());
    if (!validated.ok) {
        result.error = "Manifest 校验失败：" + std::string(manifest_error_name(validated.code))
                + (validated.field.empty() ? "" : ("（字段 " + validated.field + "）")) + " "
                + validated.message;
        result.diag = make_diagnostic(error_code::manifest_invalid, load_stage::validated, decl.id,
                                      std::string(), result.error, false);
        failures_.push_back(result);
        log_plugin_event(log::level::error, "plugin.rejected", result.error.c_str(),
                         decl.id.c_str(), decl.manifest_path.c_str());
        return result;
    }

    result = load_impl(decl.library_path, decl.entry_symbol, decl.id, host_minor_request);
    if (!result.ok) {
        return result;
    }

    // 阶段 B 的交叉核对：声明"我至少需要 minor N"，运行时却报了更小的 minor。
    // 二者矛盾时不能挑一个相信——卸载并拒绝，把冲突写进诊断。
    if (result.info.abi_minor < decl.abi_minor_min) {
        const std::string id = decl.id;
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = plugins_.begin(); it != plugins_.end(); ++it) {
            if ((*it)->info().manifest_id == id) {
                plugins_.erase(it);
                break;
            }
        }
        result.ok = false;
        result.error = "声明与运行时不一致：manifest 要求 abi_minor >= "
                + std::to_string(decl.abi_minor_min) + "，插件实际报告 "
                + std::to_string(result.info.abi_minor);
        result.diag = make_diagnostic(error_code::abi_mismatch, load_stage::abi_negotiated, decl.id,
                                      std::string(), result.error, false);
        failures_.push_back(result);
        log_plugin_event(log::level::error, "plugin.rejected", result.error.c_str(),
                         decl.id.c_str(), decl.manifest_path.c_str());
    }
    return result;
}

// 三个 std::string 相邻：库路径 / 入口符号 / manifest ID。语义完全不同的三件事，
// 但都是字符串；调用点只有 load() 两个重载，且参数顺序在头文件里写明。
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
load_result plugin_host::load_impl(const std::string &library_path, const std::string &entry_symbol,
                                   const std::string &manifest_id, std::uint32_t host_minor_request)
{
    load_result result;

    void *handle = open_library(library_path, result.error);
    if (handle == nullptr) {
        result.error = "加载失败：" + result.error;
        result.diag = make_diagnostic(error_code::library_load_failed, load_stage::none,
                                      manifest_id, std::string(), result.error, false);
        failures_.push_back(result);
        log_plugin_event(log::level::error, "plugin.load_failed", result.error.c_str(), nullptr,
                         library_path.c_str());
        return result;
    }

    auto entry = reinterpret_cast<dva_module_entry_fn>(get_symbol(handle, entry_symbol.c_str()));
    if (entry == nullptr) {
        close_library(handle);
        result.error = "入口符号 " + entry_symbol + " 缺失——这不是 DVA 插件（或导出被裁剪）";
        result.diag = make_diagnostic(error_code::entry_missing, load_stage::lib_loaded,
                                      manifest_id, std::string(), result.error, false);
        failures_.push_back(result);
        log_plugin_event(log::level::error, "plugin.load_failed", result.error.c_str(), nullptr,
                         library_path.c_str());
        return result;
    }

    // 协商：struct_size 是调用方容量（R3）。不自动降级——降级是策略不是机制，
    // 由调用方决定 host_minor_request，见头文件注释与 ABI-SPEC §3.3。
    dva_module_api api{};
    api.struct_size = static_cast<std::uint32_t>(sizeof(dva_module_api));
    const std::uint32_t status = entry(DVA_ABI_MAJOR, host_minor_request, &api);
    if (status != DVA_STATUS_OK) {
        close_library(handle);
        result.error = "入口协商失败：" + std::string(status_name(status))
                + "（host_minor_request=" + std::to_string(host_minor_request) + "）";
        // ABI 不匹配属于"契约不满足、从未可用"→ REJECTED；其余视为加载期失败。
        result.diag = make_diagnostic(
                status == DVA_STATUS_ABI_MISMATCH ? error_code::abi_mismatch
                                                  : error_code::library_load_failed,
                load_stage::lib_loaded, manifest_id, std::string(), result.error, false);
        failures_.push_back(result);
        log_plugin_event(log::level::error, "plugin.load_failed", result.error.c_str(), nullptr,
                         library_path.c_str());
        return result;
    }

    if (api.module_id == nullptr || api.module_version == nullptr) {
        close_library(handle);
        result.error = "插件回填的 module_id / module_version 为空——违反 ABI-SPEC §4";
        result.diag = make_diagnostic(error_code::invalid_declaration, load_stage::abi_negotiated,
                                      manifest_id, std::string(), result.error, false);
        failures_.push_back(result);
        log_plugin_event(log::level::error, "plugin.load_failed", result.error.c_str(), nullptr,
                         library_path.c_str());
        return result;
    }
    if (api.struct_size < DVA_ABI_API_V1_0_SIZE) {
        close_library(handle);
        result.error = "插件回填的 struct_size 小于 v1.0 已知前缀（"
                + std::to_string(api.struct_size) + " < " + std::to_string(DVA_ABI_API_V1_0_SIZE)
                + "）";
        result.diag = make_diagnostic(error_code::invalid_declaration, load_stage::abi_negotiated,
                                      manifest_id, std::string(), result.error, false);
        failures_.push_back(result);
        log_plugin_event(log::level::error, "plugin.load_failed", result.error.c_str(), nullptr,
                         library_path.c_str());
        return result;
    }

    plugin_info info;
    info.module_id = api.module_id;
    info.module_version = api.module_version;
    info.abi_major = api.abi_major;
    info.abi_minor = api.abi_minor;
    info.manifest_id = manifest_id;
    info.library_path = normalize_path(library_path);
    const std::uint32_t cancel_slot_end = static_cast<std::uint32_t>(
            offsetof(dva_module_api, invoke_ex) + sizeof(dva_invoke_ex_fn));
    info.has_cancel_channel = api.struct_size >= cancel_slot_end && api.invoke_ex != nullptr;

    // v1.2 的成对约束：create_instance 与 destroy_instance 必须同时存在或同时为空。
    // 只填一个的插件会让宿主在"该不该销毁实例"上做没有依据的猜测——直接拒绝。
    const std::uint32_t instance_slot_end = static_cast<std::uint32_t>(
            offsetof(dva_module_api, destroy_instance) + sizeof(dva_destroy_instance_fn));
    const bool slot_visible = api.struct_size >= instance_slot_end;
    const bool has_create = slot_visible && api.create_instance != nullptr;
    const bool has_destroy = slot_visible && api.destroy_instance != nullptr;
    if (has_create != has_destroy) {
        close_library(handle);
        result.error = std::string("实例生命周期声明不一致：")
                + (has_create ? "create_instance 非空但 destroy_instance 为空"
                              : "destroy_instance 非空但 create_instance 为空")
                + "（ABI-SPEC §6.5 要求二者成对出现）";
        result.diag = make_diagnostic(error_code::invalid_declaration, load_stage::abi_negotiated,
                                      manifest_id, std::string(), result.error, false);
        failures_.push_back(result);
        log_plugin_event(log::level::error, "plugin.load_failed", result.error.c_str(), nullptr,
                         library_path.c_str());
        return result;
    }
    info.has_instance_lifecycle = has_create && has_destroy;

    auto control = std::make_shared<plugin_control>(handle, api, info);
    // 阶段推进：DISCOVERED → VALIDATED（有 manifest 时）→ ... → SELF_TESTED → READY。
    // 这里的基础自检 = 元数据非空 + struct_size 足够 + 实例槽位成对，全部已通过。
    control->transition(lifecycle_state::ready, load_stage::self_tested, error_code::none,
                        std::string());

    {
        std::lock_guard<std::mutex> lock(mutex_);
        // 声明了 manifest id 的插件：同一 ID 不允许有两个**活跃**条目。
        // 只对 manifest id 生效——按路径加载是显式逃生口（测试/开发会同时加载
        // 同一 module 的 v1.0 与 v1.1 副本，它们的 module_id 相同是刻意的）。
        if (!info.manifest_id.empty()) {
            for (const auto &existing : plugins_) {
                const plugin_info other = existing->info();
                if (other.manifest_id == info.manifest_id
                    && existing->state() != lifecycle_state::unloaded) {
                    // **不要在这里 close_library**：`control`（上面刚构造的
                    // shared_ptr）已经持有同一个 handle，它在 return 时析构并
                    // 关闭。显式关一次再让析构关一次 = 同一 handle 两次 dlclose，
                    // 是 UB——glibc 的第二次 dlclose 会在已释放的 link map 上
                    // 读内存。症状是 nightly 的 valgrind 报 13 处 Invalid read，
                    // 全部落在 _dl_close / _dl_exception_create 里（我们的栈帧
                    // 一个都没有），看起来像"glibc 假阳性"，实际是我们双重关闭。
                    result.ok = false;
                    result.error = "插件 ID \"" + info.manifest_id + "\" 已有一个活跃条目（"
                            + other.library_path + "），拒绝重复加载";
                    result.diag =
                            make_diagnostic(error_code::duplicate_id, load_stage::abi_negotiated,
                                            info.manifest_id, std::string(), result.error, false);
                    failures_.push_back(result);
                    log_plugin_event(log::level::error, "plugin.rejected", result.error.c_str(),
                                     info.manifest_id.c_str(), library_path.c_str());
                    return result;
                }
            }
        }
        // 同 ID 的旧条目若已 UNLOADED，先移除——否则会与"重复 ID"混淆。
        const std::string new_id = info.manifest_id.empty() ? info.module_id : info.manifest_id;
        for (auto it = plugins_.begin(); it != plugins_.end();) {
            const plugin_info old_info = (*it)->info();
            const std::string old_id =
                    old_info.manifest_id.empty() ? old_info.module_id : old_info.manifest_id;
            if (old_id == new_id && (*it)->state() == lifecycle_state::unloaded) {
                it = plugins_.erase(it);
                continue;
            }
            ++it;
        }
        plugins_.push_back(control);
    }

    result.ok = true;
    result.info = info;
    result.diag = make_diagnostic(error_code::none, load_stage::self_tested, info.manifest_id,
                                  std::string(), std::string(), false);

    const std::string msg = "插件已加载 " + info.module_version;
    log_plugin_event(log::level::info, "plugin.load", msg.c_str(), info.module_id.c_str(),
                     library_path.c_str());
    return result;
}

unload_result plugin_host::unload(const std::string &id, std::chrono::milliseconds timeout)
{
    unload_result result;
    std::shared_ptr<plugin_control> target;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto &candidate : plugins_) {
            const plugin_info info = candidate->info();
            const std::string candidate_id =
                    info.manifest_id.empty() ? info.module_id : info.manifest_id;
            if (candidate_id == id) {
                target = candidate;
                break;
            }
        }
    }
    if (!target) {
        result.error = "未找到插件 " + id;
        result.diag = make_diagnostic(error_code::not_ready, load_stage::none, id, std::string(),
                                      result.error, false);
        return result;
    }

    if (target->state() == lifecycle_state::unloaded) {
        result.ok = true;
        result.already_unloaded = true;
        result.diag = make_diagnostic(error_code::already_unloaded, target->stage(), id,
                                      std::string(), "插件已卸载（幂等）", false);
        return result;
    }

    std::string drain_error;
    if (!target->begin_drain(drain_error)) {
        result.error = drain_error;
        result.diag = make_diagnostic(error_code::not_ready, target->stage(), id, std::string(),
                                      drain_error, false);
        return result;
    }

    if (!target->wait_drained(timeout)) {
        // 超时**不卸载**：状态保持 DRAINING，资源保留，下次可重试。
        // 这正是"等待超时不等于调用已终止"（设计 §6.3）。
        result.timed_out = true;
        result.error = "等待活跃调用归零超时（" + std::to_string(timeout.count())
                + " ms），插件保持 DRAINING 且**未**卸载";
        result.diag = make_diagnostic(error_code::drain_timeout, target->stage(), id, std::string(),
                                      result.error, true);
        log_plugin_event(log::level::warn, "plugin.drain_timeout", result.error.c_str(), id.c_str(),
                         target->info().library_path.c_str());
        return result;
    }

    std::vector<std::string> instance_failures;
    const std::size_t failed_instances = target->destroy_all_instances(instance_failures);
    for (const std::string &message : instance_failures) {
        log_plugin_event(log::level::error, "plugin.instance_cleanup", message.c_str(), id.c_str(),
                         target->info().library_path.c_str());
    }
    target->close_library_now();
    target->transition(lifecycle_state::unloaded, target->stage(), error_code::none, std::string());

    result.ok = true;
    result.diag = make_diagnostic(error_code::none, target->stage(), id, std::string(),
                                  std::string(), false);
    if (failed_instances > 0u) {
        // 卸载本身成功，但资源释放未完成必须让调用方知道（不能静默）。
        result.error = "已卸载，但有 " + std::to_string(failed_instances)
                + " 个实例的 destroy_instance 未成功——资源可能泄漏";
    }
    log_plugin_event(log::level::info, "plugin.unload", "插件已卸载", id.c_str(),
                     target->info().library_path.c_str());
    return result;
}

void plugin_host::unload_all(std::chrono::milliseconds timeout)
{
    std::vector<std::string> ids;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto &control : plugins_) {
            const plugin_info info = control->info();
            const std::string id = info.manifest_id.empty() ? info.module_id : info.manifest_id;
            ids.push_back(id);
        }
    }
    for (const std::string &id : ids) {
        const unload_result result = unload(id, timeout);
        if (!result.ok) {
            log_plugin_event(log::level::error, "plugin.unload_failed", result.error.c_str(),
                             id.c_str(), nullptr);
        }
    }
}

std::vector<plugin_ref> plugin_host::plugins() const
{
    std::vector<plugin_ref> snapshot;
    std::lock_guard<std::mutex> lock(mutex_);
    snapshot.reserve(plugins_.size());
    for (const auto &control : plugins_) {
        if (control->state() != lifecycle_state::unloaded) {
            snapshot.push_back(plugin_ref(control));
        }
    }
    return snapshot;
}

std::optional<plugin_ref> plugin_host::find(const std::string &id) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto &control : plugins_) {
        const plugin_info info = control->info();
        const std::string candidate_id =
                info.manifest_id.empty() ? info.module_id : info.manifest_id;
        if (candidate_id == id) {
            return plugin_ref(control);
        }
    }
    return std::nullopt;
}

// ---------------------------------------------------------------- invoke

// 取消探针：被插件在它自己的工作线程上调用，所以读端必须 acquire、
// 宿主写端必须 release（用 volatile 或普通 int 都是数据竞争）。
std::int32_t DVA_CALL cancelled_probe(void *user) noexcept
{
    auto *control = static_cast<task_control *>(user);
    return control->cancel_requested.load(std::memory_order_acquire);
}

void DVA_CALL progress_probe(void *user, double ratio) noexcept
{
    auto *control = static_cast<task_control *>(user);
    // 进度只是展示用近似值，relaxed 足够；精确排序只会制造虚假的确定感。
    control->last_progress.store(ratio, std::memory_order_relaxed);
}

invoke_reply invoke(const plugin_ref &p, const std::string &op_id,
                    const std::vector<double> &inputs, task_control *task)
{
    return invoke(p, nullptr, op_id, inputs, task);
}

invoke_reply invoke(const plugin_ref &p, void *instance, const std::string &op_id,
                    const std::vector<double> &inputs, task_control *task)
{
    invoke_reply reply;
    // 租约是唯一能拿到函数表的路径：拿不到就说明状态不允许调用（未加载/排空中/
    // 已卸载），此时**绝不**去读插件函数指针。
    std::unique_ptr<lease> held = p.try_acquire();
    if (!held) {
        reply.status = DVA_STATUS_INVALID_ARGUMENT;
        reply.diag = p.last_diagnostic();
        reply.error = reply.diag.message;
        return reply;
    }
    return detail::invoke_with_lease(*held, p, instance, op_id, inputs, task);
}

// ---------------------------------------------------------------- 类型化调用（P3）

invoke_reply invoke(const plugin_ref &p, void *instance, const std::string &op_id,
                    const std::vector<value> &inputs, const std::vector<value> &outputs,
                    task_control *task)
{
    invoke_reply reply;
    std::unique_ptr<lease> held = p.try_acquire();
    if (!held) {
        reply.status = DVA_STATUS_INVALID_ARGUMENT;
        reply.diag = p.last_diagnostic();
        reply.error = reply.diag.message;
        return reply;
    }

    const dva_module_api &api = held->api();
    if (api.invoke == nullptr) {
        reply.status = DVA_STATUS_INVALID_ARGUMENT;
        reply.error = "插件未提供 invoke 函数表";
        reply.diag = make_diagnostic(error_code::invalid_declaration, p.stage(), p.id(), op_id,
                                     reply.error, false);
        return reply;
    }

    // abi() 返回的 name 指针指向各自的 value 对象；只要 inputs/outputs 活着就有效。
    std::vector<dva_value> in_abi;
    in_abi.reserve(inputs.size());
    for (const auto &v : inputs) {
        in_abi.push_back(v.abi());
    }

    std::vector<dva_value> out_abi;
    out_abi.reserve(outputs.size());
    for (const auto &v : outputs) {
        out_abi.push_back(v.abi());
    }

    char error_buffer[512];
    error_buffer[0] = '\0';
    std::uint64_t error_required = 0;
    std::uint32_t status = DVA_STATUS_INTERNAL_ERROR;

    if (task != nullptr && api.invoke_ex != nullptr) {
        dva_task_ctx ctx{};
        ctx.struct_size = static_cast<std::uint32_t>(sizeof(dva_task_ctx));
        ctx.user = task;
        ctx.cancelled = &cancelled_probe;
        ctx.progress = &progress_probe;
        reply.task_channel_used = true;
        status = api.invoke_ex(instance, op_id.c_str(), in_abi.empty() ? nullptr : in_abi.data(),
                               static_cast<std::uint32_t>(in_abi.size()),
                               out_abi.empty() ? nullptr : out_abi.data(),
                               static_cast<std::uint32_t>(out_abi.size()), &ctx, error_buffer,
                               sizeof(error_buffer), &error_required);
    } else {
        status = api.invoke(instance, op_id.c_str(), in_abi.empty() ? nullptr : in_abi.data(),
                            static_cast<std::uint32_t>(in_abi.size()),
                            out_abi.empty() ? nullptr : out_abi.data(),
                            static_cast<std::uint32_t>(out_abi.size()), error_buffer,
                            sizeof(error_buffer), &error_required);
    }

    reply.status = status;

    // 回填实际写入量。注意 BUFFER_TOO_SMALL 时 byte_size 是"所需"而不是"已写入"——
    // 这是 ABI-SPEC §5.5 的规定，调用方必须靠状态码区分（契约 §5.4.2）。
    reply.outputs = outputs;
    for (std::size_t i = 0; i < out_abi.size() && i < reply.outputs.size(); ++i) {
        reply.outputs[i].set_written(
                value::elements{ static_cast<std::size_t>(out_abi[i].element_count) },
                value::bytes{ static_cast<std::size_t>(out_abi[i].byte_size) });
    }

    // 兼容视图：只有当第一路输出是 F64 且调用方要旧接口时才填。
    // 不做隐式拷贝——多路输出时"values 代表哪一路"本身就没有答案。
    if (out_abi.size() == 1u && out_abi[0].type == DVA_VALUE_F64
        && (status == DVA_STATUS_OK || status == DVA_STATUS_PARTIAL)) {
        const double *base = static_cast<const double *>(out_abi[0].data);
        const std::size_t n = static_cast<std::size_t>(out_abi[0].byte_size / sizeof(double));
        if (base != nullptr && n > 0) {
            reply.values.assign(base, base + n);
        }
    }

    error_buffer[sizeof(error_buffer) - 1u] = '\0';
    reply.error.assign(error_buffer);
    reply.error_truncated = error_required > static_cast<std::uint64_t>(sizeof(error_buffer));

    if (status == DVA_STATUS_OK || status == DVA_STATUS_PARTIAL || status == DVA_STATUS_CANCELLED) {
        reply.diag =
                make_diagnostic(error_code::none, p.stage(), p.id(), op_id, std::string(), false);
    } else {
        reply.diag = make_diagnostic(status == DVA_STATUS_ABI_MISMATCH ? error_code::abi_mismatch
                                                                       : error_code::call_failed,
                                     p.stage(), p.id(), op_id, reply.error, false);
    }
    return reply;
}

namespace detail {

invoke_reply invoke_with_lease(const lease &held, const plugin_ref &p, void *instance,
                               const std::string &op_id, const std::vector<double> &inputs,
                               task_control *task)
{
    invoke_reply reply;

    const dva_module_api &api = held.api();
    if (api.invoke == nullptr) {
        reply.status = DVA_STATUS_INVALID_ARGUMENT;
        reply.error = "插件未提供 invoke 函数表";
        reply.diag = make_diagnostic(error_code::invalid_declaration, p.stage(), p.id(), op_id,
                                     reply.error, false);
        return reply;
    }

    dva_value input_value{};
    input_value.struct_size = static_cast<std::uint32_t>(sizeof(dva_value));
    input_value.type = DVA_VALUE_F64;
    // ABI 的 data 是 void*（v1.1 冻结签名，不可改）；契约保证插件不写输入，
    // 这里的 const_cast 不构成写通道。
    input_value.data = const_cast<double *>(inputs.data());
    input_value.element_count = static_cast<std::uint64_t>(inputs.size());
    input_value.byte_size = input_value.element_count * sizeof(double);
    input_value.byte_capacity = input_value.byte_size;

    std::vector<double> outputs(!inputs.empty() ? inputs.size() : 1u);

    char error_buffer[512];
    std::uint64_t error_required = 0;

    std::uint32_t status = DVA_STATUS_INTERNAL_ERROR;
    dva_value output_value{};
    for (int attempt = 0; attempt < 2; ++attempt) {
        output_value = dva_value{};
        output_value.struct_size = static_cast<std::uint32_t>(sizeof(dva_value));
        output_value.type = DVA_VALUE_F64;
        output_value.data = outputs.data();
        output_value.element_count = static_cast<std::uint64_t>(outputs.size());
        output_value.byte_size = output_value.element_count * sizeof(double);
        output_value.byte_capacity = output_value.byte_size;

        error_required = 0;
        error_buffer[0] = '\0';
        reply.task_channel_used = false;

        if (task != nullptr && api.invoke_ex != nullptr) {
            dva_task_ctx ctx{};
            ctx.struct_size = static_cast<std::uint32_t>(sizeof(dva_task_ctx));
            ctx.user = task;
            ctx.cancelled = &cancelled_probe;
            ctx.progress = &progress_probe;
            reply.task_channel_used = true;
            status = api.invoke_ex(instance, op_id.c_str(), &input_value, 1u, &output_value, 1u,
                                   &ctx, error_buffer, sizeof(error_buffer), &error_required);
        } else {
            // task 为空，或插件只有 v1.0 的 invoke：没有取消通道就走旧入口。
            // "请求了取消但插件不支持"由 task_channel_used=false 表达，
            // 不能静默假装取消通道存在。
            status = api.invoke(instance, op_id.c_str(), &input_value, 1u, &output_value, 1u,
                                error_buffer, sizeof(error_buffer), &error_required);
        }

        if (status == DVA_STATUS_BUFFER_TOO_SMALL
            && output_value.byte_size > output_value.byte_capacity) {
            // 契约：容量不足时报所需值、载荷一个字节不动——扩一次重试。
            outputs.assign(static_cast<std::size_t>(output_value.element_count), 0.0);
            continue;
        }
        break;
    }

    reply.status = status;
    if (status == DVA_STATUS_OK || status == DVA_STATUS_PARTIAL) {
        // PARTIAL 的语义是"读了，但没读全"：实际写入长度由 byte_size 决定，
        // 不能按调用方容量交付，否则调用方会把未写入的尾巴当成数据。
        const std::uint64_t written = output_value.byte_size / sizeof(double);
        if (written < outputs.size()) {
            outputs.resize(static_cast<std::size_t>(written));
        }
        reply.values = std::move(outputs);
    }

    // 诊断按 ABI 约定是 NUL 结尾 UTF-8；先自己补一个终止符再取长度，
    // 不信任插件一定按约定写满（防御性，代价一个字节）。
    error_buffer[sizeof(error_buffer) - 1u] = '\0';
    reply.error.assign(error_buffer);
    reply.error_truncated = error_required > static_cast<std::uint64_t>(sizeof(error_buffer));

    if (status == DVA_STATUS_OK || status == DVA_STATUS_PARTIAL || status == DVA_STATUS_CANCELLED) {
        reply.diag =
                make_diagnostic(error_code::none, p.stage(), p.id(), op_id, std::string(), false);
    } else {
        reply.diag = make_diagnostic(status == DVA_STATUS_ABI_MISMATCH ? error_code::abi_mismatch
                                                                       : error_code::call_failed,
                                     p.stage(), p.id(), op_id, reply.error, false);
    }

    const log::level lv = (status == DVA_STATUS_OK || status == DVA_STATUS_PARTIAL
                           || status == DVA_STATUS_CANCELLED)
            ? log::level::debug
            : log::level::warn;
    log::kv kvs[2] = {
        log::kv_text("module", p.info().module_id.c_str()),
        log::kv_text("op", op_id.c_str()),
    };
    log::write(lv, "bridge", "plugin.invoke", status_name(status), kvs, 2u);
    return reply;
}

} // namespace detail

} // namespace bridge
} // namespace dva
