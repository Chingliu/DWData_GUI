/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Chingliu
 *
 * test.echo —— ABI 契约验证插件（不是产品算子）。
 *
 * 它只依赖 dva_abi.h 与 dva_output.h，用来把 ABI 的每条规则变成可执行断言：
 *   test.echo           单输入单输出回显（UTF-8 / BYTES / F64）
 *   test.multi          三输出，验证"全量预检 + 原子提交"
 *   test.throw          故意抛异常，验证异常不穿越 C ABI
 *   test.longrun        长任务，验证取消、进度与取消后 instance 可复用
 *   test.uncancellable  长任务但拒绝取消，验证"能力声明必须诚实"
 *   test.instance.ping  v1.2 实例生命周期：有实例回实例号，无实例/已关闭则拒绝
 *
 * 用 -DDVA_ABI_EMULATE_V1_0=1 编译出的同一个源文件会退化成"v1.0 插件"的行为：
 * 只回填 40 字节、abi_minor 报 0、没有 invoke_ex、拒绝要求 minor 1 的宿主。
 * 这样兼容矩阵的两个方向（新宿主×旧插件、旧宿主×新插件）都能被真实测到，
 * 而不需要把旧头文件留在仓库里。
 */
#define DVA_ABI_BUILDING_PLUGIN 1
#include "dva/abi/dva_abi.h"
#include "dva/abi/dva_output.h"

#include <chrono>
#include <cstring>
#include <map>
#include <mutex>
#include <exception>
#include <limits>
#include <stdexcept>
#include <thread>

namespace {

constexpr const char *kModuleId = "test.echo";
#if defined(DVA_ABI_EMULATE_V1_0)
constexpr const char *kModuleVersion = "0.1.0-v1.0-emulated";
#else
constexpr const char *kModuleVersion = "0.3.0";
#endif

void set_error(char *buffer, uint64_t capacity, uint64_t *required, const char *message) noexcept
{
    const char *text = message ? message : "";
    const size_t length = std::strlen(text);
    if (required) {
        *required = static_cast<uint64_t>(length) + 1u;
    }
    if (buffer && capacity > 0u) {
        const size_t copy_length = length < static_cast<size_t>(capacity - 1u)
                ? length
                : static_cast<size_t>(capacity - 1u);
        if (copy_length > 0u) {
            std::memcpy(buffer, text, copy_length);
        }
        buffer[copy_length] = '\0';
    }
}

// ---------------------------------------------------------------- 实例注册表
// 为什么用注册表而不是"释放后读 magic 判断有效性"：读已释放内存是未定义行为，
// ASan 下会直接报 heap-use-after-free。注册表把"这个句柄还活着吗"变成一次
// 容器查找，既安全又能区分"非法句柄"与"重复 close"。
//
// 该实现只在非 v1.0 模拟构建里存在：v1.0 插件没有实例概念，凭空多两个导出槽位
// 会让兼容矩阵测不出"旧插件 × 新宿主"的真实行为。
#if !defined(DVA_ABI_EMULATE_V1_0)
std::mutex &instance_mutex()
{
    static std::mutex guard;
    return guard;
}

std::map<void *, int> &instance_registry()
{
    static std::map<void *, int> registry;
    return registry;
}

int next_instance_id()
{
    static int next = 0;
    return ++next;
}
#endif

bool valid_value_header(const dva_value *value) noexcept
{
    return value != nullptr && value->struct_size >= sizeof(dva_value) && value->reserved == 0u;
}

uint32_t validate_payload(const dva_value *value) noexcept
{
    if (!valid_value_header(value)) {
        return DVA_STATUS_INVALID_VALUE;
    }
    if (value->byte_size > 0u && value->data == nullptr) {
        return DVA_STATUS_INVALID_VALUE;
    }
    if (value->type == DVA_VALUE_F64) {
        if (value->element_count > (std::numeric_limits<uint64_t>::max)() / sizeof(double)) {
            return DVA_STATUS_INVALID_VALUE;
        }
        if (value->byte_size != value->element_count * sizeof(double)) {
            return DVA_STATUS_INVALID_VALUE;
        }
    } else if (value->type == DVA_VALUE_UTF8 || value->type == DVA_VALUE_BYTES) {
        if (value->byte_size != value->element_count) {
            return DVA_STATUS_INVALID_VALUE;
        }
    } else {
        return DVA_STATUS_INVALID_VALUE;
    }
    return DVA_STATUS_OK;
}

// ---------------------------------------------------------------- 算子

uint32_t op_echo(const dva_value *inputs, uint32_t input_count, dva_value *outputs,
                 uint32_t output_count, char *err, uint64_t ecap, uint64_t *ereq)
{
    if ((input_count > 0u && inputs == nullptr) || (output_count > 0u && outputs == nullptr)) {
        set_error(err, ecap, ereq, "输入/输出数组指针为空");
        return DVA_STATUS_INVALID_ARGUMENT;
    }
    if (input_count != 1u || output_count != 1u) {
        set_error(err, ecap, ereq, "test.echo 需要 1 个输入与 1 个输出");
        return DVA_STATUS_INVALID_ARGUMENT;
    }
    const uint32_t input_status = validate_payload(&inputs[0]);
    if (input_status != DVA_STATUS_OK) {
        set_error(err, ecap, ereq, "输入值的布局或载荷非法");
        return input_status;
    }

    dva_value *output = &outputs[0];
    if (!valid_value_header(output)) {
        set_error(err, ecap, ereq, "输出值的 header 非法");
        return DVA_STATUS_INVALID_VALUE;
    }
    if (output->type != inputs[0].type) {
        set_error(err, ecap, ereq, "输入与输出的类型必须一致");
        return DVA_STATUS_INVALID_VALUE;
    }
    // 输入输出别名是未定义行为：主动拒绝，而不是把调用方的输入覆盖掉。
    if (dva::abi::ranges_overlap(inputs[0].data, inputs[0].byte_size, output->data,
                                 output->byte_capacity)) {
        set_error(err, ecap, ereq, "输入与输出缓冲不得重叠（别名）");
        return DVA_STATUS_INVALID_ARGUMENT;
    }

    const dva::abi::output_req req{ inputs[0].type, inputs[0].byte_size, inputs[0].element_count };
    const uint32_t pre = dva::abi::precheck_outputs(output, 1u, &req);
    if (pre != DVA_STATUS_OK) {
        set_error(err, ecap, ereq,
                  pre == DVA_STATUS_BUFFER_TOO_SMALL ? "输出缓冲不足" : "输出值不合法");
        return pre;
    }

    const void *sources[1] = { inputs[0].data };
    dva::abi::commit_outputs(output, 1u, &req, sources);
    set_error(err, ecap, ereq, "");
    return DVA_STATUS_OK;
}

// 三个输出，长度都等于输入的 element_count。用来验证"任一输出容量不足时
// 一个字节都不写"——这正是 GATE-0D 的原始缺陷。
uint32_t op_multi(const dva_value *inputs, uint32_t input_count, dva_value *outputs,
                  uint32_t output_count, char *err, uint64_t ecap, uint64_t *ereq)
{
    if ((input_count > 0u && inputs == nullptr) || (output_count > 0u && outputs == nullptr)) {
        set_error(err, ecap, ereq, "输入/输出数组指针为空");
        return DVA_STATUS_INVALID_ARGUMENT;
    }
    if (input_count != 1u || output_count != 3u) {
        set_error(err, ecap, ereq, "test.multi 需要 1 个输入与 3 个输出");
        return DVA_STATUS_INVALID_ARGUMENT;
    }
    const uint32_t input_status = validate_payload(&inputs[0]);
    if (input_status != DVA_STATUS_OK) {
        set_error(err, ecap, ereq, "输入值的布局或载荷非法");
        return input_status;
    }
    if (inputs[0].element_count == 0u) {
        set_error(err, ecap, ereq, "test.multi 的输入不能为空");
        return DVA_STATUS_INVALID_VALUE;
    }

    const dva::abi::output_req reqs[3] = {
        { DVA_VALUE_F64, inputs[0].byte_size, inputs[0].element_count },
        { DVA_VALUE_F64, inputs[0].byte_size, inputs[0].element_count },
        { DVA_VALUE_F64, inputs[0].byte_size, inputs[0].element_count },
    };
    const uint32_t pre = dva::abi::precheck_outputs(outputs, 3u, reqs);
    if (pre != DVA_STATUS_OK) {
        set_error(err, ecap, ereq,
                  pre == DVA_STATUS_BUFFER_TOO_SMALL ? "至少一个输出缓冲不足" : "输出值不合法");
        return pre;
    }
    const void *sources[3] = { inputs[0].data, inputs[0].data, inputs[0].data };
    dva::abi::commit_outputs(outputs, 3u, reqs, sources);
    set_error(err, ecap, ereq, "");
    return DVA_STATUS_OK;
}

uint32_t op_longrun(const dva_value *inputs, uint32_t input_count, const dva_task_ctx *task,
                    char *err, uint64_t ecap, uint64_t *ereq)
{
    double total_ms = 300.0;
    if (input_count >= 1u && inputs[0].type == DVA_VALUE_F64 && inputs[0].data != nullptr
        && inputs[0].element_count == 1u && inputs[0].byte_size == sizeof(double)) {
        total_ms = *static_cast<const double *>(inputs[0].data);
    }
    if (!(total_ms > 0.0)) {
        set_error(err, ecap, ereq, "test.longrun 的时长必须为正");
        return DVA_STATUS_INVALID_ARGUMENT;
    }

    const int slices = static_cast<int>(total_ms / 10.0) + 1;
    for (int i = 0; i < slices; ++i) {
        // 约定：≤200 ms 轮询一次。这里 10 ms 一片，留足响应余量。
        if (task && task->cancelled && task->cancelled(task->user) != 0) {
            set_error(err, ecap, ereq, "已取消");
            return DVA_STATUS_CANCELLED;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (task && task->progress) {
            task->progress(task->user, static_cast<double>(i + 1) / slices);
        }
    }
    set_error(err, ecap, ereq, "");
    return DVA_STATUS_OK;
}

// 长任务，第 N 片返回错误。用来验证"失败 > 取消"的终态优先级：
// 同一个调用里既有取消请求、又已经发生错误时，必须报错误，不能报 CANCELLED
// （报取消会把真实缺陷藏起来，用户以为只是自己点了取消）。
//
// 入参：[0] total_ms（默认 200），[1] fail_at_slice（默认 1）。
// 每片顺序：先判错误点，再判取消——这正是契约要求的优先级顺序。
uint32_t op_failafter(const dva_value *inputs, uint32_t input_count, const dva_task_ctx *task,
                      char *err, uint64_t ecap, uint64_t *ereq)
{
    double total_ms = 200.0;
    double fail_at = 1.0;
    if (input_count >= 1u && inputs[0].type == DVA_VALUE_F64 && inputs[0].data != nullptr
        && inputs[0].element_count == 1u) {
        total_ms = *static_cast<const double *>(inputs[0].data);
    }
    if (input_count >= 2u && inputs[1].type == DVA_VALUE_F64 && inputs[1].data != nullptr
        && inputs[1].element_count == 1u) {
        fail_at = *static_cast<const double *>(inputs[1].data);
    }
    if (!(total_ms > 0.0) || fail_at < 0.0) {
        set_error(err, ecap, ereq, "test.failafter 的参数非法");
        return DVA_STATUS_INVALID_ARGUMENT;
    }

    const int slices = static_cast<int>(total_ms / 10.0) + 1;
    const int fail_slice = static_cast<int>(fail_at);
    for (int i = 0; i < slices; ++i) {
        // 顺序即契约：错误优先于取消，取消优先于成功。
        if (i == fail_slice) {
            set_error(err, ecap, ereq, "模拟：第 N 片检测到输入非法（错误优先于取消）");
            return DVA_STATUS_INVALID_VALUE;
        }
        if (task && task->cancelled && task->cancelled(task->user) != 0) {
            set_error(err, ecap, ereq, "已取消（取消先于错误发生）");
            return DVA_STATUS_CANCELLED;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (task && task->progress) {
            task->progress(task->user, static_cast<double>(i + 1) / slices);
        }
    }
    set_error(err, ecap, ereq, "");
    return DVA_STATUS_OK;
}

// 长任务但**不**响应取消：正确行为是明确返回 UNSUPPORTED，
// 而不是跑完再报 OK（用户点了取消却停不下来）或假装已取消。
uint32_t op_uncancellable(const dva_task_ctx *task, char *err, uint64_t ecap, uint64_t *ereq)
{
    if (task != nullptr) {
        set_error(err, ecap, ereq, "test.uncancellable 无法协作取消，调用方应改用进程隔离");
        return DVA_STATUS_UNSUPPORTED;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    set_error(err, ecap, ereq, "");
    return DVA_STATUS_OK;
}

// 实例生命周期探针：有有效实例时回实例号；instance 为空、句柄非法或已关闭时
// 明确拒绝（而不是"悄悄当作无实例跑通"——那会让"关闭后调用"看起来正常）。
constexpr const char *kOpInstancePing = "test.instance.ping";

#if !defined(DVA_ABI_EMULATE_V1_0)
uint32_t op_instance_ping(void *instance, uint32_t output_count, dva_value *outputs, char *err,
                          uint64_t ecap, uint64_t *ereq)
{
    if (instance == nullptr) {
        set_error(err, ecap, ereq, "test.instance.ping 需要有效实例（当前 instance = NULL）");
        return DVA_STATUS_INVALID_VALUE;
    }
    int instance_id = 0;
    {
        std::lock_guard<std::mutex> lock(instance_mutex());
        const auto it = instance_registry().find(instance);
        if (it == instance_registry().end()) {
            set_error(err, ecap, ereq, "实例句柄非法或已关闭");
            return DVA_STATUS_INVALID_VALUE;
        }
        instance_id = it->second;
    }
    if (output_count < 1u || outputs == nullptr) {
        set_error(err, ecap, ereq, "test.instance.ping 需要 1 个输出");
        return DVA_STATUS_INVALID_ARGUMENT;
    }
    const dva::abi::output_req req{ DVA_VALUE_F64, sizeof(double), 1u };
    const uint32_t pre = dva::abi::precheck_outputs(outputs, 1u, &req);
    if (pre != DVA_STATUS_OK) {
        set_error(err, ecap, ereq,
                  pre == DVA_STATUS_BUFFER_TOO_SMALL ? "输出缓冲不足" : "输出值不合法");
        return pre;
    }
    const double value = static_cast<double>(instance_id);
    const void *sources[1] = { &value };
    dva::abi::commit_outputs(outputs, 1u, &req, sources);
    set_error(err, ecap, ereq, "");
    return DVA_STATUS_OK;
}

uint32_t DVA_CALL create_instance_impl(void * /*host_context*/, void **out_instance, char *err,
                                       uint64_t ecap, uint64_t *ereq)
{
    if (ereq) {
        *ereq = 0u;
    }
    if (err && ecap > 0u) {
        err[0] = '\0';
    }
    if (out_instance == nullptr) {
        set_error(err, ecap, ereq, "out_instance 为空");
        return DVA_STATUS_INVALID_ARGUMENT;
    }
    *out_instance = nullptr;
    try {
        auto *state = new int(next_instance_id());
        {
            std::lock_guard<std::mutex> lock(instance_mutex());
            instance_registry()[state] = *state;
        }
        *out_instance = state;
        set_error(err, ecap, ereq, "");
        return DVA_STATUS_OK;
    } catch (...) {
        set_error(err, ecap, ereq, "实例分配失败");
        return DVA_STATUS_INTERNAL_ERROR;
    }
}

uint32_t DVA_CALL destroy_instance_impl(void *instance, char *err, uint64_t ecap, uint64_t *ereq)
{
    if (ereq) {
        *ereq = 0u;
    }
    if (err && ecap > 0u) {
        err[0] = '\0';
    }
    if (instance == nullptr) {
        set_error(err, ecap, ereq, "instance 为空");
        return DVA_STATUS_INVALID_ARGUMENT;
    }
    std::lock_guard<std::mutex> lock(instance_mutex());
    const auto it = instance_registry().find(instance);
    if (it == instance_registry().end()) {
        set_error(err, ecap, ereq, "实例不存在或已关闭（重复 close）");
        return DVA_STATUS_INVALID_VALUE;
    }
    instance_registry().erase(it);
    delete static_cast<int *>(instance);
    set_error(err, ecap, ereq, "");
    return DVA_STATUS_OK;
}
#endif // !DVA_ABI_EMULATE_V1_0

// ---------------------------------------------------------------- 调用分发

uint32_t DVA_CALL invoke_impl(void *instance, const char *op_id, const dva_value *inputs,
                              uint32_t input_count, dva_value *outputs, uint32_t output_count,
                              char *error_buffer, uint64_t error_capacity, uint64_t *error_required)
{
    if (error_required) {
        *error_required = 0u;
    }
    if (error_buffer && error_capacity > 0u) {
        error_buffer[0] = '\0';
    }
    try {
        if (!op_id) {
            set_error(error_buffer, error_capacity, error_required, "op_id 为空");
            return DVA_STATUS_INVALID_ARGUMENT;
        }
        if (std::strcmp(op_id, DVA_ABI_OP_ECHO) == 0) {
            return op_echo(inputs, input_count, outputs, output_count, error_buffer, error_capacity,
                           error_required);
        }
        if (std::strcmp(op_id, DVA_ABI_OP_MULTI) == 0) {
            return op_multi(inputs, input_count, outputs, output_count, error_buffer,
                            error_capacity, error_required);
        }
        if (std::strcmp(op_id, DVA_ABI_OP_LONGRUN) == 0) {
            return op_longrun(inputs, input_count, nullptr, error_buffer, error_capacity,
                              error_required);
        }
        if (std::strcmp(op_id, DVA_ABI_OP_FAILAFTER) == 0) {
            return op_failafter(inputs, input_count, nullptr, error_buffer, error_capacity,
                                error_required);
        }
        if (std::strcmp(op_id, DVA_ABI_OP_UNCANCELLABLE) == 0) {
            return op_uncancellable(nullptr, error_buffer, error_capacity, error_required);
        }
        if (std::strcmp(op_id, kOpInstancePing) == 0) {
#if defined(DVA_ABI_EMULATE_V1_0)
            (void)instance; // v1.0 模拟构建里没有实例概念，显式标记未使用
            set_error(error_buffer, error_capacity, error_required, "v1.0 插件没有实例概念");
            return DVA_STATUS_UNSUPPORTED;
#else
            return op_instance_ping(instance, output_count, outputs, error_buffer, error_capacity,
                                    error_required);
#endif
        }
        if (std::strcmp(op_id, DVA_ABI_OP_THROW) == 0) {
            // 故意抛：验证 catch 兜底真的在，且异常不会穿过 extern "C"。
            throw std::runtime_error("deliberate exception from test.throw");
        }
        set_error(error_buffer, error_capacity, error_required,
                  "未实现的算子（返回 UNSUPPORTED，而不是符号缺失）");
        return DVA_STATUS_UNSUPPORTED;
    } catch (const std::exception &e) {
        set_error(error_buffer, error_capacity, error_required, e.what());
        return DVA_STATUS_INTERNAL_ERROR;
    } catch (...) {
        set_error(error_buffer, error_capacity, error_required, "未识别的异常，已在 ABI 边界拦截");
        return DVA_STATUS_INTERNAL_ERROR;
    }
}

// v1.0 模拟构建里不导出 invoke_ex，所以这个函数必须一并裁掉——
// 否则 GCC 会报 -Wunused-function，而"第三方告警可以忽略"的先例会一路扩散。
#if !defined(DVA_ABI_EMULATE_V1_0)
uint32_t DVA_CALL invoke_ex_impl(void *instance, const char *op_id, const dva_value *inputs,
                                 uint32_t input_count, dva_value *outputs, uint32_t output_count,
                                 const dva_task_ctx *task, char *error_buffer,
                                 uint64_t error_capacity, uint64_t *error_required)
{
    if (error_required) {
        *error_required = 0u;
    }
    if (error_buffer && error_capacity > 0u) {
        error_buffer[0] = '\0';
    }
    try {
        if (!op_id) {
            set_error(error_buffer, error_capacity, error_required, "op_id 为空");
            return DVA_STATUS_INVALID_ARGUMENT;
        }
        if (task && task->struct_size < sizeof(dva_task_ctx)) {
            set_error(error_buffer, error_capacity, error_required,
                      "task_ctx 的 struct_size 小于已知前缀");
            return DVA_STATUS_INVALID_VALUE;
        }
        if (std::strcmp(op_id, DVA_ABI_OP_LONGRUN) == 0) {
            return op_longrun(inputs, input_count, task, error_buffer, error_capacity,
                              error_required);
        }
        if (std::strcmp(op_id, DVA_ABI_OP_FAILAFTER) == 0) {
            return op_failafter(inputs, input_count, task, error_buffer, error_capacity,
                                error_required);
        }
        if (std::strcmp(op_id, DVA_ABI_OP_UNCANCELLABLE) == 0) {
            return op_uncancellable(task, error_buffer, error_capacity, error_required);
        }
        // 短算子（echo/multi）不轮询取消是允许的：它们不存在"停不下来"的风险。
        // 真正的长算子若无法取消，必须像 test.uncancellable 那样显式返回
        // UNSUPPORTED——不能静默忽略 task 当作完成。
        return invoke_impl(instance, op_id, inputs, input_count, outputs, output_count,
                           error_buffer, error_capacity, error_required);
    } catch (const std::exception &e) {
        set_error(error_buffer, error_capacity, error_required, e.what());
        return DVA_STATUS_INTERNAL_ERROR;
    } catch (...) {
        set_error(error_buffer, error_capacity, error_required, "未识别的异常，已在 ABI 边界拦截");
        return DVA_STATUS_INTERNAL_ERROR;
    }
}
#endif // !DVA_ABI_EMULATE_V1_0

} // namespace

// 签名是 ABI v1.1 冻结契约（见 dva/p0/abi/ABI-SPEC.md 与 ADR-0001），不可为消告警而改。
// clang-tidy 的 bugprone-easily-swappable-parameters 会指出"两个相邻 uint32_t 容易调换"——
// 这个意见本身是对的，但冻结的 ABI 不是它能改的地方，所以在这里显式豁免并说明理由。
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
extern "C" DVA_ABI_EXPORT uint32_t DVA_CALL dva_module_entry(uint32_t host_abi_major,
                                                             uint32_t host_abi_minor,
                                                             dva_module_api *out_api)
{
    try {
        if (!out_api) {
            return DVA_STATUS_INVALID_ARGUMENT;
        }
        const uint32_t caller_capacity = out_api->struct_size;
        // 关键：只要求 v1.0 的已知前缀，不要求当前完整大小。
        // 旧宿主（40 字节）必须能加载本插件——这是 GATE-0A 的原始缺陷。
        if (caller_capacity < DVA_ABI_API_V1_0_SIZE) {
            return DVA_STATUS_INVALID_ARGUMENT;
        }
        if (host_abi_major != DVA_ABI_MAJOR) {
            return DVA_STATUS_ABI_MISMATCH;
        }
        if (!DVA_ABI_HOST_MINOR_ACCEPTED(host_abi_minor)) {
            return DVA_STATUS_ABI_MISMATCH;
        }

#if defined(DVA_ABI_EMULATE_V1_0)
        // 模拟 v1.0 插件：只提供到 invoke 为止，minor 报 0，且不认识 v1.1 的
        // "宿主最低要求"语义——宿主若要求 minor 1 就如实拒绝。
        if (host_abi_minor > 0u) {
            return DVA_STATUS_ABI_MISMATCH;
        }
        const uint32_t own_size = static_cast<uint32_t>(DVA_ABI_API_V1_0_SIZE);
#else
        const uint32_t own_size = static_cast<uint32_t>(sizeof(dva_module_api));
#endif

        dva_module_api api = {};
        api.abi_major = DVA_ABI_MAJOR;
#if defined(DVA_ABI_EMULATE_V1_0)
        api.abi_minor = 0u;
#else
        api.abi_minor = DVA_ABI_MINOR;
        api.invoke_ex = &invoke_ex_impl;
        api.create_instance = &create_instance_impl;
        api.destroy_instance = &destroy_instance_impl;
#endif
        api.reserved = 0u;
        api.module_id = kModuleId;
        api.module_version = kModuleVersion;
        api.invoke = &invoke_impl;

        // 只写 min(调用方容量, 自己大小)；struct_size 回填"实际写了多少"，
        // 让接收方能判断尾部字段是否有效（R3 的落地方式）。
        const uint32_t written = caller_capacity < own_size ? caller_capacity : own_size;
        api.struct_size = written;
        std::memcpy(out_api, &api, written);
        return DVA_STATUS_OK;
    } catch (...) {
        return DVA_STATUS_INTERNAL_ERROR;
    }
}
