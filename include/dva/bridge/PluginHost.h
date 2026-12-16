// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
#pragma once

// dva::bridge —— 宿主侧插件加载、生命周期与调用（P2-S2）。
// REQ-BRG-001 / REQ-BRG-003（覆盖链见 dva/docs/specs/）。
//
// 边界（DVA-OWN-001 §3）：
//   - bridge 是**唯一**允许 dlopen / LoadLibrary 的层；
//   - 不做领域决策：加载成败按 ABI 契约判定，策略（要不要自动降级、
//     要不要重试）留给上层。
//
// P2 相对 P1 的结构性变化（P2-DETAILED-DESIGN §19.6）：
//   1. 插件对象地址**稳定**：`plugin` 不再直接躺在 vector 里，改为 shared_ptr
//      持有的控制块；`plugin_ref` 是值语义句柄，vector 扩容不会让它悬垂。
//      旧实现里 `load(A) → 取 plugins()[0] 引用 → load(B)` 是真实的 UAF。
//   2. **没有租约就取不到函数表**：`api()` 只在 `lease` 上暴露。编译期堵住
//      "检查完 READY 之后被另一个线程卸载"的竞态。
//   3. 卸载走固定顺序：DRAINING → 等活跃调用归零 → 销毁实例 → 清函数表 →
//      dlclose → UNLOADED。**等待超时不得继续 dlclose**（超时不等于终止）。
//
// 生命周期是状态机而不是一堆布尔值（设计 §5）：6 个状态可 switch，6 个加载阶段
// 只用于诊断。非法转换由集中入口拒绝并产生诊断，任何调用点都不得直接写状态。

#include "dva/abi/dva_abi.h"
#include "dva/bridge/Manifest.h"
#include "dva/bridge/Value.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace dva {
namespace bridge {

// ---------------------------------------------------------------- 状态与阶段

// 6 个状态：调用方要**分支**的东西。DISCOVERED 是唯一入口态。
enum class lifecycle_state : std::uint32_t {
    discovered = 0, // 候选已登记，动态库尚未加载
    ready = 1, // 已加载、协商、自检通过，可获取租约
    draining = 2, // 已拒绝新调用，等待活跃调用退出
    unloaded = 3, // 动态库已卸载，曾经可用过
    rejected = 4, // 因契约不满足被拒，从未可用
    failed = 5, // 加载/初始化/自检/运行期故障
};

// 6 个加载阶段：只用于诊断，**不参与调用门禁**。
// SELF_TESTED 是阶段，不是验证结论——它只表示"宿主对 ABI 契约的基础自检通过"，
// 不表示输出数值可信（数值结论只能由 QUALITY-STATUS 的 Validation Verdict 表达）。
enum class load_stage : std::uint32_t {
    none = 0,
    validated = 1,
    lib_loaded = 2,
    abi_negotiated = 3,
    initialized = 4,
    self_tested = 5,
};

const char *lifecycle_state_name(lifecycle_state state) noexcept;
const char *load_stage_name(load_stage stage) noexcept;

// 合法转换表（设计 §5.3/§5.4）。任何不在表内的转换都会被拒绝并产生诊断。
bool is_legal_transition(lifecycle_state from, lifecycle_state to) noexcept;

// ---------------------------------------------------------------- 错误模型

// 稳定错误码（设计 §7.2）。程序逻辑按码分支，**不得**解析 message 文本。
enum class error_code : std::uint32_t {
    none = 0,
    manifest_invalid, // Manifest 语法/值域/环境不匹配
    duplicate_id, // 同一 ID 多条候选
    path_rejected, // 路径越界
    library_load_failed, // dlopen/LoadLibrary 失败
    entry_missing, // 入口符号缺失
    abi_mismatch, // 版本协商失败
    invalid_declaration, // 插件回填的元数据非法（空 ID、struct_size 过小、槽位不成对）
    init_failed, // 初始化阶段失败
    not_ready, // 当前状态不允许调用
    draining, // 正在排空，拒绝新调用
    drain_timeout, // 等待活跃调用归零超时（**未**卸载）
    already_unloaded, // 重复卸载（幂等，不算错误）
    illegal_transition, // 非法状态转换
    instance_unsupported, // 插件没有实例生命周期
    instance_create_failed,
    instance_invalid, // 实例已关闭或从未存在
    instance_destroy_failed,
    call_failed, // 插件返回失败状态（参数错误/内部错误等）
};

const char *error_code_name(error_code code) noexcept;

// 当前宿主环境标识："<platform>/<arch>"，如 "windows/x86_64"。
// 诊断里带它，是为了让"同一条错误在两个平台上表现不同"这类问题能一眼分开。
std::string host_environment();

// 结构化诊断。`diagnostic_id` 用于关联日志；`retryable` 是恢复建议而不是承诺。
struct diagnostic
{
    error_code code = error_code::none;
    load_stage stage = load_stage::none;
    std::string plugin_id;
    std::string operation_id;
    std::string message;
    // 环境标识（如 "windows/x86_64"）：现场贴一条诊断时，不必再问"你那是哪个平台"。
    // 取值来自 host_environment()，与 Manifest 的平台/架构判定同一口径。
    std::string environment;
    bool retryable = false;
    std::uint64_t diagnostic_id = 0;

    bool ok() const noexcept { return code == error_code::none; }
};

// ---------------------------------------------------------------- 元数据

// 加载成功后的插件元数据（从 dva_module_api 摘出的稳定视图；
// api 里的指针只在插件驻留期间有效，所以这里拷贝成值）。
struct plugin_info
{
    std::string module_id;
    std::string module_version;
    std::uint32_t abi_major = 0;
    std::uint32_t abi_minor = 0;
    // invoke_ex 是否有效：插件回填的 struct_size 覆盖该槽位且指针非空。
    // 只表示"具备取消通道"，不表示每个算子都响应取消（ABI-SPEC §6.4）。
    bool has_cancel_channel = false;
    // v1.2：插件是否提供实例生命周期（create/destroy 成对存在）。
    // false 表示"无实例状态"，且资源释放**不受 ABI 保证**（诊断里必须写明）。
    bool has_instance_lifecycle = false;
    // 由 manifest 加载时填 manifest.id；直接按路径加载时为空。
    std::string manifest_id;
    // 实际加载的规范化路径（诊断与事后追责的唯一依据）。
    std::string library_path;
};

// 一次加载的结果。失败时 error 是面向现场的 UTF-8 诊断。
struct load_result
{
    bool ok = false;
    std::string error;
    plugin_info info;
    diagnostic diag;
};

// 一次卸载的结果。
struct unload_result
{
    bool ok = false;
    bool already_unloaded = false;
    bool timed_out = false;
    std::string error;
    diagnostic diag;
};

// 一次 invoke 的任务上下文（对应 ABI 的 dva_task_ctx，每次调用一份）。
// cancel_requested 由宿主（UI 线程等）置位，插件在自己的工作线程上轮询——
// 所以必须是 atomic。last_progress 由进度回调写入，是近似值，仅供展示。
struct task_control
{
    std::atomic<std::int32_t> cancel_requested{ 0 };
    std::atomic<double> last_progress{ 0.0 };
};

// 一次 invoke 的结果。翻译规则（bridge 边界：dva_value 不出本层）：
//   - 输入/输出在本层按"连续 F64 数组"翻译——P2 只做最小闭环；
//     UTF8/BYTES/多输出/通道描述符的翻译属 P3 数据面（R-002）。
//   - status 是原始 ABI 状态码；大于 DVA_STATUS_MAX_KNOWN 一律当失败。
struct invoke_reply
{
    std::uint32_t status = DVA_STATUS_INTERNAL_ERROR;
    bool ok() const noexcept { return status == DVA_STATUS_OK; }
    bool cancelled() const noexcept { return status == DVA_STATUS_CANCELLED; }
    // v1.2：本次调用成功但只返回了一部分（例如只读到一个分块）。
    bool partial() const noexcept { return status == DVA_STATUS_PARTIAL; }
    // task != nullptr 且插件具备 invoke_ex 时为 true。false 意味着"请求了
    // 取消通道但插件没有"——上层据此不得对用户声称"可取消"。
    bool task_channel_used = false;
    bool error_truncated = false;
    std::string error;
    // 旧字段：单路 F64 的便利视图。P2 的 186 条断言用它，保留不动。
    std::vector<double> values;
    // 新字段（P3）：按请求顺序回填每路输出的实际写入量。
    // 两者不一致时**以 outputs 为准**——values 只是便利视图。
    std::vector<value> outputs;
    diagnostic diag;
};

// ---------------------------------------------------------------- 控制块句柄

class plugin_control; // 定义在 .cpp：地址稳定、由 shared_ptr 持有

struct instance_result; // 定义见"实例"一节

// 调用租约（RAII）。持有期间插件的动态库**不会**被卸载：
// 卸载路径必须先进入 DRAINING 并等到 active_calls == 0。
class lease
{
public:
    lease() = default;
    ~lease();
    lease(const lease &) = delete;
    lease &operator=(const lease &) = delete;
    lease(lease &&other) noexcept;
    lease &operator=(lease &&other) noexcept;

    bool valid() const noexcept { return control_ != nullptr; }
    // 只有拿到租约才能取函数表——这是编译期的竞态防线。
    const dva_module_api &api() const noexcept;
    explicit operator bool() const noexcept { return valid(); }

private:
    friend class plugin_control;
    friend class plugin_ref;
    explicit lease(std::shared_ptr<plugin_control> control);
    std::shared_ptr<plugin_control> control_;
};

// 插件句柄：值语义，可拷贝，与容器地址无关。
class plugin_ref
{
public:
    plugin_ref() = default;

    // 取租约。失败返回 nullptr，原因见 last_diagnostic()。
    // 状态不是 READY（未加载 / 排空中 / 已卸载）时一律失败，不抛异常。
    std::unique_ptr<lease> try_acquire() const;

    // 按值返回：内部元数据在控制块的锁保护下读取，返回引用会让调用方拿到
    // 一把随时可能被卸载改写的指针（P1 的 vector 引用悬垂就是这么来的）。
    plugin_info info() const;
    // 用于诊断与冲突检测的稳定 ID：优先 manifest id，其次 module_id。
    std::string id() const;
    lifecycle_state state() const noexcept;
    load_stage stage() const noexcept;
    diagnostic last_diagnostic() const;
    bool valid() const noexcept { return control_ != nullptr; }

private:
    friend class plugin_host;
    friend instance_result create_instance(const plugin_ref &p);
    explicit plugin_ref(std::shared_ptr<plugin_control> control);
    std::shared_ptr<plugin_control> control_;
};

// ---------------------------------------------------------------- 实例

// 插件实例（v1.2 create_instance/destroy_instance）。RAII：
// 析构时若尚未关闭，会调用 destroy_instance——因为宿主**必须**在 dlclose 之前
// 销毁所有实例，否则插件卸载后没有任何人还能释放这些资源。
class plugin_instance
{
public:
    plugin_instance() = default;
    ~plugin_instance();
    plugin_instance(const plugin_instance &) = delete;
    plugin_instance &operator=(const plugin_instance &) = delete;
    plugin_instance(plugin_instance &&other) noexcept;
    plugin_instance &operator=(plugin_instance &&other) noexcept;

    bool valid() const noexcept { return handle_ != nullptr; }
    void *handle() const noexcept { return handle_; }
    // 显式关闭。**重复关闭不是幂等操作**：第二次返回失败并说明实例已关闭
    // （T-PLG-023 要求的"重复 close"语义）。
    unload_result close();
    // 关闭后为 true；用于区分"用户显式关了"和"RAII 兜底关了"。
    bool closed() const noexcept { return handle_ == nullptr; }

private:
    friend class plugin_ref;
    friend instance_result create_instance(const plugin_ref &p);
    plugin_instance(std::shared_ptr<plugin_control> control, void *handle);
    std::shared_ptr<plugin_control> control_;
    void *handle_ = nullptr;
};

struct instance_result
{
    bool ok = false;
    std::string error;
    diagnostic diag;
    std::unique_ptr<plugin_instance> instance;
};

// ---------------------------------------------------------------- 调用

// 调用插件算子。内部完成"取租约 → 调 → 放租约"。
// 插件未就绪（未加载/排空中/已卸载）时返回带诊断的失败，不会崩。
invoke_reply invoke(const plugin_ref &p, const std::string &op_id,
                    const std::vector<double> &inputs, task_control *task = nullptr);

// 带实例的调用（v1.2）。instance 由 plugin_ref::create_instance() 产生；
// 传 nullptr 表示"无实例状态"，与 v1.1 行为一致。
invoke_reply invoke(const plugin_ref &p, void *instance, const std::string &op_id,
                    const std::vector<double> &inputs, task_control *task = nullptr);

// 多入多出 + 类型化调用（P3，设计 §6.3）。
//
// 与上面两个重载的关系：**独立实现，不委托**。理由：
//   旧重载的输出容量按"输入大小"推断、并在 BUFFER_TOO_SMALL 时扩容重试一次；
//   新重载的容量完全由调用方通过 writable_* 显式给出，不做推断也不重试
//   （重试策略在 DataPlane 的高层原语里，因为只有它知道"该不该扩"）。
// 强行合并会让 P2 的 186 条断言的行为基线改变，而 P3 的目标不是重构 P2。
//
// 参数名（value::name）由插件负责校验：io.* 要求所有输入带 name（契约 §4.2），
// 但 bridge 不强制——它是通用翻译层，不知道具体 op 的规则。
invoke_reply invoke(const plugin_ref &p, void *instance, const std::string &op_id,
                    const std::vector<value> &inputs, const std::vector<value> &outputs,
                    task_control *task = nullptr);

// ---------------------------------------------------------------- 宿主

class plugin_host
{
public:
    plugin_host();
    ~plugin_host();
    plugin_host(const plugin_host &) = delete;
    plugin_host &operator=(const plugin_host &) = delete;

    // 目录下所有候选插件文件（按平台后缀 .dll / .so 过滤，排序稳定）。
    // 目录不存在或不可读返回空——"一个都没找到"本身是诊断信息，由调用方呈现。
    static std::vector<std::string> discover(const std::string &directory);

    // 加载 + 协商 + 摘元数据。host_minor_request 是宿主最低要求的 minor
    // （0 = 兼容 v1.0 插件）。成功追加到 plugins()，失败追加到 failures()。
    load_result load(const std::string &library_path, std::uint32_t host_minor_request = 0);

    // 带 Manifest 的加载（阶段 B：把静态声明与运行时事实对上）。
    load_result load(const manifest &decl, std::uint32_t host_minor_request = 0);

    // 卸载指定插件：DRAINING → 等待活跃调用归零 → 销毁实例 → 清函数表 → dlclose。
    // 等待超时**不卸载**，返回 timed_out=true 并保留资源（下次可重试）。
    // 已卸载时幂等返回 already_unloaded=true。
    unload_result unload(const std::string &id,
                         std::chrono::milliseconds timeout = std::chrono::milliseconds(5000));

    // 卸载全部。默认超时 5 s；超时的插件保持 DRAINING 并保留资源（宁可泄漏不可崩）。
    // **不是 noexcept**：内部要分配字符串、加锁、写日志，这些都可能抛。
    // 析构函数负责把异常吞掉（析构不得抛），调用方在正常路径上可以自己处理。
    void unload_all(std::chrono::milliseconds timeout = std::chrono::milliseconds(5000));

    // 当前插件快照（值语义，与内部容器地址无关；扩容不影响已取出的句柄）。
    std::vector<plugin_ref> plugins() const;
    std::optional<plugin_ref> find(const std::string &id) const;
    const std::vector<load_result> &failures() const noexcept { return failures_; }

private:
    load_result load_impl(const std::string &library_path, const std::string &entry_symbol,
                          const std::string &manifest_id, std::uint32_t host_minor_request);

    std::vector<std::shared_ptr<plugin_control>> plugins_;
    std::vector<load_result> failures_;
    mutable std::mutex mutex_;
};

// 创建实例：要求插件处于 READY 且具备 v1.2 的实例生命周期。
instance_result create_instance(const plugin_ref &p);

} // namespace bridge
} // namespace dva
