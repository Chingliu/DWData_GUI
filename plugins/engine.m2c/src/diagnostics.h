// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 算子调用的记账（设计 §7.7 / T-ANA-023）。插件不写日志（§5.8），所以记账必须作为
// **返回值**：每个非元 op 的最后一个输出，名字固定 `diagnostics`，UTF8，8192 B。
//
// 为什么单独一个 TU：设计 §7.7 要求这段 JSON 由 `dva::json` 的 Writer 产出
// （手写拼接遇到中文引号/反斜杠就产出非法 JSON，§4.3.1），而 C-25 规定
// 只有 json 层的 .cpp 能碰 nlohmann——所以这里只 include facade 头。
//
// 2026-10-25：S3 之前这里只有 op_id / fft_backend / 硬编码 elapsed_ms:0，
// 12 个字段缺 9 个，`quality` 与 `algorithm_version` 更是完全没有。

#pragma once

#include "dva/abi/dva_abi.h"

#include <cstdint>
#include <string>
#include <vector>

namespace dva {
namespace engine {

/// 一次调用的记账。字段与设计 §7.7 的清单一一对应，增删字段要先改设计（§18）。
struct Diagnostics
{
    const char *op_id = "";
    double elapsed_ms = 0.0;
    std::uint64_t input_samples = 0;
    std::uint64_t output_elements = 0;
    std::uint64_t params_hash = 0;
    std::uint32_t cancel_checks = 0;
    std::uint32_t threads_used = 1;
    const char *fft_backend = "none";
    std::vector<std::string> notes;
};

/// 目录里该 op 的两项元数据。**由嵌入的目录解析而来，插件不得自填**：
/// 自填就会出现"目录声明 DEGRADED、诊断说 EXACT"这种两份事实。
struct OpMeta
{
    std::string algorithm_version;
    std::string quality;
};

/// 取该 op 的元数据；目录里没有该 op 时返回全空（不抛、不崩）。
const OpMeta &op_meta(const char *op_id);

/// 参数哈希（FNV-1a64）：只吃**参数**，不吃样本内容。
/// 标量取 8 字节，字符串取前 64 字节，向量只取长度——否则 bode 一次要哈希 7.68M 个 double，
/// 记账开销会盖过算子本身（设计 §7.7 要求这段约 10 µs）。
std::uint64_t params_hash(const dva_value *inputs, std::uint32_t count);

/// 把记账序列化进 out。**不改变主状态码**（§7.7.1）：
///   * 装得下 → 完整形式，`truncated:false`；
///   * 装不下 → 丢 `notes` 并置 `truncated:true`，仍是合法 JSON；
///   * 连降级形式都装不下（容量远小于目录声明的 8192 B）→ **记账放弃**，
///     `byte_size = 0` 且返回 OK。返回 BUFFER_TOO_SMALL 会把"调用方给了 64 字节"
///     变成"一次成功的分析失败"，正是 §7.7.1 要防的事；`byte_size=0` 是可观测的。
std::uint32_t write_diagnostics(const Diagnostics &diag, dva_value *out);

/// 毫秒级计时器（steady_clock，不受系统时间调整影响）。
class Timer
{
public:
    Timer();
    double elapsed_ms() const;

private:
    std::uint64_t start_ns_ = 0;
};

} // namespace engine
} // namespace dva
