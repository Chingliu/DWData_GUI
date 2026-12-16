// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 引擎门面端口（P5-S1-08 建，P5-S2-05 改成租约形态；对应 §10.10、F-16、N-01）
//
// ## 为什么 S2 把它重写了，而不是"再加一个租约端口"
//
// S1 的版本只有一个裸 `invoke(op, params, inputs)`，头注释写着"**S1 不接真引擎**，
// S2 才换成 `bridge::PluginHost` 的适配器（那时租约语义才进来）"。全仓 grep 的
// 结果是：除了 `Ports.cpp` 里两个 stub 的实现，**没有任何调用方**。所以 S2 该做的
// 是把它改成 §10.10 要的形状，而不是在旁边再挂一个 `IEngineLease`——两个端口
// 描述同一件事，必然一个被用、一个烂掉，而烂掉的那个还会被后来的人当成"另一种
// 合法接法"。
//
// ## 租约为什么是端口的一部分
//
// §10.10 伪代码第一行就是 `lease = host.acquire(task.engine_id)`，退出时归还，
// 并明确要求"**租约期间插件不得被卸载**"。这不是内部细节：插件卸载会
// `dlclose` 掉正在执行的代码。把 acquire 藏进一个"帮你取租约再释放"的便利函数里，
// 就会出现"分配输出 → 插件被卸载 → invoke 打到已释放的代码页"这个窗口。
// 所以端口暴露 `acquire()`，由 `ExecutionBackend` 持有到整个调用结束。
//
// ## 状态码为什么不翻译成 bool
//
// F-16 的判据是"**未知码不得当成功**"。ABI 的状态码是 `uint32`，
// `DVA_STATUS_MAX_KNOWN` 之外的任何值都可能是新版插件引入的语义。把它压成
// `bool ok` 就永久丢失了"这是哪个码"的信息，而 `map_engine_status()` 是**唯一**
// 的判据表——它由测试对着 `dva_abi.h` 逐值对照（两边不许漂移）。

#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "dva/application/Result.h"
#include "dva/application/Types.h"

namespace dva {
namespace application {

// ---------------------------------------------------------------- 状态码词表
//
// application 层**不 include `dva/abi/dva_abi.h`**（分层规则：abi 不在
// application 的允许前缀里，见 `dependency-rules.json`）。所以这里复制一份常量，
// 并由 `tests/p5/execution_backend_test.cpp` 的对照断言钉住"与 ABI 逐值相同"。
// 复制而不引用的代价是可能漂移；用测试消除漂移，比破例 include 一层更划算。

inline constexpr std::uint32_t kEngineStatusOk = 0;
inline constexpr std::uint32_t kEngineStatusInvalidArgument = 1;
inline constexpr std::uint32_t kEngineStatusAbiMismatch = 2;
inline constexpr std::uint32_t kEngineStatusUnsupported = 3;
inline constexpr std::uint32_t kEngineStatusBufferTooSmall = 4;
inline constexpr std::uint32_t kEngineStatusInvalidValue = 5;
inline constexpr std::uint32_t kEngineStatusInternalError = 6;
inline constexpr std::uint32_t kEngineStatusCancelled = 7;
inline constexpr std::uint32_t kEngineStatusPartial = 8;
inline constexpr std::uint32_t kEngineStatusMaxKnown = 8;

/// 状态码 → 判定。`code` 是稳定短码，UI 与测试按码断言（不按中文文案）。
struct EngineStatusMapping
{
    bool ok = false;
    /// "ok" / "invalid_argument" / "abi_mismatch" / "unsupported" /
    /// "buffer_too_small" / "invalid_value" / "internal_error" / "cancelled" /
    /// "partial_output" / "unknown_status_code"
    const char *code = "unknown_status_code";
};

/// **唯一的**状态码判据表（F-16）。
///
/// `DVA_STATUS_PARTIAL` 被判成**失败**（`partial_output`），这是刻意的：
/// 分析算子的"部分输出"没有任何合法语义——把它当成功，发布出去的就会是
/// "只算了一半但标称完整"的结果，正是旧系统 `Take(50000)` 静默截断的那一类。
/// 分块语义只属于 `io.read`（那里 PARTIAL 是正常返回，见 IO 契约 §5），
/// 由 `IngestionService` 自己判，不经过这里。
EngineStatusMapping map_engine_status(std::uint32_t status) noexcept;

// ---------------------------------------------------------------- 调用

/// 一次引擎调用的返回。`outputs` 与 `written` 等长：`written[i]` 是第 i 路
/// **实际写入**的元素数（ABI 的 `element_count` 语义），不是容量。
struct EngineReply
{
    std::uint32_t status = kEngineStatusInternalError;
    bool error_truncated = false;
    std::string error;
    std::vector<std::vector<double>> outputs;
    std::vector<std::uint64_t> written;
    std::uint64_t elapsed_ms = 0;

    /// 第 0 路若声明为 **UTF8 输出**，文本放这里（成功路径）。
    ///
    /// 为什么加这个字段：`outputs` 只有 `vector<double>`，承载不了文本，
    /// 于是 `engine.catalog` 的目录 JSON 与 `engine.configure` 的 `active_backend`
    /// 在成功时**无处可放**（P9-S1-NOTES 记的"端口表达能力缺口"）。而"能力必须来自
    /// 引擎自报"（§8.4 的 probe 原则）要求宿主真能读到那份 JSON——不读到就只能靠
    /// 目录的 `impl` 前缀猜，那正是 GAP-7 要消灭的东西。
    ///
    /// 语义边界：**只放第 0 路的文本**。多路文本输出目前没有算子用到，
    /// 真出现时再加 `texts`（数组），不要现在为一个不存在的需求设计。
    std::string text;
};

/// 引擎实例的调用租约。**持有期间插件不会被卸载**（`PluginHost` 的卸载路径
/// 要先进入 DRAINING 并等 `active_calls == 0`）。
///
/// 它只有一个方法：这就是 §10.10 的全部外部依赖。
class IEngineLease
{
public:
    virtual ~IEngineLease() = default;

    /// `output_elements[i]` 是第 i 路输出的**元素容量**（由 `engine.plan` 给出）。
    ///
    /// 容量不足时后端返回 `BUFFER_TOO_SMALL`。**适配器可以按引擎报的所需值重试一次**，
    /// 前提是引擎对每一路都报出了 > 0 的精确所需值（ABI 规定此时 `element_count`
    /// 就是所需值）——那不是猜，是照引擎说的扩。除这一种情形外不得重试：
    /// "该不该扩"需要知道输出语义，瞎试只会把形状错误变成更慢的形状错误。
    virtual EngineReply invoke(const OperatorId &op_id, const ParameterSet &params,
                               const std::vector<std::vector<double>> &inputs,
                               const std::vector<std::uint64_t> &output_elements) = 0;

    /// 租约此刻是否仍然有效。**只用于诊断与断言**：调用路径不得据此分支
    /// （那等于把"插件被卸载了"当成正常控制流）。
    virtual bool held() const noexcept = 0;
};

struct IEngineFacade
{
    virtual ~IEngineFacade() = default;

    /// 取租约。失败返回 `nullptr` 且 `*reason` 非空（"未加载"/"排空中"/"无此引擎"）。
    /// **调用方必须在整个 `execute()` 期间持有**，否则 `dlclose` 可能落在调用中间。
    virtual std::unique_ptr<IEngineLease> acquire(const std::string &engine_id,
                                                  std::string *reason) = 0;

    /// 问引擎每路输出的元素容量（`engine.plan`）。
    ///
    /// **必须在端口上，不能只留在适配器上**：`engine.plan` 同样是一次跨插件调用，
    /// 与 `invoke` 共享同一份"引擎不可并发"的约束。留在适配器上就意味着
    /// `SerialEngineFacade` 包不到它——于是"取容量"和"执行"可以同时在同一个
    /// 非线程安全引擎上发生，而这正是串行化要消灭的情形。
    ///
    /// 默认实现返回空 + 置 `error`：那是"这个门面不知道形状"，调用方已有
    /// "按输入点数兜底 + 留 `output_capacity_guessed` 诊断"的分支，不会静默出错。
    virtual std::vector<std::uint64_t> plan_capacity(const std::string &engine_id,
                                                     const OperatorId &op_id,
                                                     const std::map<std::string, double> &params,
                                                     std::string *error) const
    {
        (void)engine_id;
        (void)op_id;
        (void)params;
        if (error != nullptr) {
            *error = "plan_capacity 未实现";
        }
        return {};
    }

    /// 该引擎此刻是否可用（装配期与 UI 提示用）。**不参与调用路径的判定**：
    /// 判"能不能调"的唯一可靠方式是 `acquire()` 成功。
    virtual bool available(const std::string &engine_id, std::string *reason) const = 0;
};

// ---------------------------------------------------------------- stub
//
// 两个 stub 保留原名（S1 的 `Ports.cpp` 与可能的文档引用还指着它们），
// 但形状跟着端口改成租约版。它们仍然是"恒成功 / 恒失败"的最简实现。

/// 恒成功：每路输出返回与第一路输入等长的序列，让"有载荷"在 S1/S2 都成立。
class StubOkEngine final : public IEngineFacade
{
public:
    std::unique_ptr<IEngineLease> acquire(const std::string &engine_id,
                                          std::string *reason) override;
    bool available(const std::string &engine_id, std::string *reason) const override;
};

/// 恒失败：`status` 可配置，用于 F-16 的错误码映射（含未知码）。
class StubFailEngine final : public IEngineFacade
{
public:
    explicit StubFailEngine(std::uint32_t status = kEngineStatusInternalError,
                            std::string message = "stub")
        : status_(status), message_(std::move(message))
    {
    }

    std::unique_ptr<IEngineLease> acquire(const std::string &engine_id,
                                          std::string *reason) override;
    bool available(const std::string &engine_id, std::string *reason) const override;

private:
    std::uint32_t status_;
    std::string message_;
};

} // namespace application
} // namespace dva
