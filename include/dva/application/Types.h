// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 应用层公共类型（P5-S0-10，对应 P5 详细设计 §4.1 / §A.7.7）
//
// 这里只放"跨模块共享的标识与错误结构"。**不放业务逻辑**——应用层的每个模块
// 在自己的头里声明，避免出现"公共头变成第二个大杂烩"（P5 设计 §2.1 的教训是
// 13 个模块各写一套 ID 类型，最后由 A.0 表统一）。

#pragma once

#include "dva/domain/AnalysisTask.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <string>

namespace dva {
namespace application {

// 标识空间（§4.1）。全部是"裸整数 + 语义别名"，不引入强类型包装：
// P4 的 AnalysisTask 与 ABI 都按整数传递，包装一层会在跨边界时制造转换代码，
// 而 GATE-P5-17 要求"同名类型只有一处定义"，包装类型反而更容易被复制出第二份。
using TaskId = std::uint64_t;
using BatchId = std::uint64_t;
using RequestId = std::uint64_t;
using TestRunId = std::uint64_t;
using ChannelId = std::uint32_t;
using ComparisonId = std::uint64_t;
using OperatorId = std::string;
/// 结果标识（§8.2 的 `ResultId`）。放在这里而不是 `Result.h`：
/// `TerminalEvent`（事件总线）与 `AnalysisResult`（结果契约）都要用它，
/// 让事件总线为了一个整数去 include 整个结果契约是本末倒置的。
using ResultId = std::uint64_t;

// 参数值复用领域层：P5 不重新发明参数类型（§4.1 的 parameters 字段）。
using ParamValue = domain::ParamValue;
using ParameterSet = std::map<std::string, ParamValue, std::less<>>;

// ---- 归档与台账状态（§A.2）----
//
// 定义放在这里而不是 `ports/LedgerSink.h`，因为 `AnalysisResult` 要携带
// `archive_state`（SC-10 断言 ③："结果里 `archive_state` 字段可见"），而
// `Result.h` 不应该为了两个枚举去 include 一个端口头——那会让"结果契约"
// 反向依赖"存储端口"。两个枚举本身也不是端口：它们是**状态**。
//
// `ArchiveState` 与 `LedgerState` 必须分开（ADR-P5-B）：
// "文件拷过去了"与"这件事被记下来了"是两个独立事实，合成一个布尔就会出现
// "归档成功但台账没写"被当成成功。
enum class ArchiveState {
    kNotRequired = 0,
    kPending = 1,
    kCopying = 2,
    kCopied = 3,
    kVerified = 4,
    kFailed = 5,
};

enum class LedgerState {
    kNotRequired = 0,
    kPending = 1,
    kCommitted = 2,
    kFailed = 3,
};

const char *to_string(ArchiveState state) noexcept;
const char *to_string(LedgerState state) noexcept;

// 执行通道（§2.4 / A.7.7）：调度按类计量，不是"七个线程池"。
enum class TaskClass {
    kInteractive = 0, // UI 提交
    kBatch = 1, // 批次展开的子任务
    kBackground = 2, // 归档/维护
};

// M5 的输出：**结构化**错误，不是异常、不是 bool（A.7.7）。
// code 是稳定码，UI 与测试都按 code 断言；message_zh 给人看。
struct SubmitError
{
    std::string code;
    std::string message_zh;
    std::string detail;

    explicit operator bool() const noexcept { return !code.empty(); }
};

/// 协作式停止信号（P5-S2-03）。
///
/// 为什么自己写一个而不是用 `std::stop_token`：那是 **C++20** 的，而本项目的
/// 语言基线是 C++17（`engineering-baseline.md` 的 DVA-EBS-001），麒麟侧 GCC 9.3
/// 也不提供。为什么不用 `std::atomic<bool>*` 裸传：指针可空、可悬垂、无所有权，
/// 调用方每次都要判空，而"忘了判空"的后果是段错误而不是"没取消"。
///
/// `StopSource` 拥有原子标志，`StopToken` 是它的只读视图（可拷贝、可空）。
/// 空的 `StopToken` 表示"不关心取消"，`stop_requested()` 恒为 false。
class StopSource
{
public:
    struct Token
    {
        const std::atomic<bool> *flag = nullptr;
        bool stop_requested() const noexcept
        {
            return flag != nullptr && flag->load(std::memory_order_acquire);
        }
    };

    void request_stop() noexcept { flag_.store(true, std::memory_order_release); }
    void reset() noexcept { flag_.store(false, std::memory_order_release); }
    bool stop_requested() const noexcept { return flag_.load(std::memory_order_acquire); }
    Token token() const noexcept { return Token{ &flag_ }; }

private:
    mutable std::atomic<bool> flag_{ false };
};

using StopToken = StopSource::Token;

// M5 八步校验的 8 个稳定错误码（A.7.7 的封闭集合，禁止新增自由文本码）。
namespace submit_code {
inline constexpr const char *kInvalidRequest = "invalid_request";
inline constexpr const char *kNotFound = "not_found";
inline constexpr const char *kUnsupportedCapability = "unsupported_capability";
inline constexpr const char *kCapabilityExceeded = "capability_exceeded";
inline constexpr const char *kResourceExhausted = "resource_exhausted";
inline constexpr const char *kQueueFull = "queue_full";
inline constexpr const char *kBackendBusy = "backend_busy";
inline constexpr const char *kAlignmentPolicyMissing = "alignment_policy_missing";
} // namespace submit_code

} // namespace application
} // namespace dva
