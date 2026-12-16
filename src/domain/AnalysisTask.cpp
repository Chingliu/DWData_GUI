// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu

#include "dva/domain/AnalysisTask.h"

#include <string>
#include <utility>

namespace dva {
namespace domain {

ParamValue ParamValue::make_f64(double value)
{
    ParamValue out;
    out.kind = Kind::f64;
    out.scalar = value;
    return out;
}

ParamValue ParamValue::make_vec(std::vector<double> values)
{
    ParamValue out;
    out.kind = Kind::f64_vec;
    out.vec = std::move(values);
    return out;
}

ParamValue ParamValue::make_text(std::string value)
{
    ParamValue out;
    out.kind = Kind::utf8;
    out.text = std::move(value);
    return out;
}

namespace {

/// 把合法参数名拼成一句话，用于拒绝时告诉调用方"到底能传什么"。
/// 设计 §4.6.3 的第三种失败模式（外部调用方拼错参数名）只能靠这条消息自救。
std::string accepted_names(const OpSpecView &spec)
{
    std::string out;
    for (const auto &param : spec.params) {
        if (!out.empty()) {
            out += ", ";
        }
        out += param.name;
    }
    return out.empty() ? "（该算子不接受任何参数）" : out;
}

} // namespace

std::string validate(const AnalysisTask &task, const TestRun &run, const OpSpecView &spec)
{
    if (spec.op_id.empty()) {
        return "算子规格缺失（op_id 为空）";
    }
    if (task.op_id != spec.op_id) {
        return "任务算子 \"" + task.op_id + "\" 与目录算子 \"" + spec.op_id + "\" 不一致";
    }
    if (task.algorithm_version.empty()) {
        return "缺少算法版本（必须由目录给出，调用方不得自填）";
    }

    // ---- I-1 输入通道必须属于本次 TestRun
    if (task.inputs.empty()) {
        return "没有输入通道";
    }
    for (const auto &ref : task.inputs) {
        const Channel *channel = run.find(ref.channel);
        if (channel == nullptr) {
            return "输入通道 " + std::to_string(ref.channel) + " 不属于本次试验数据";
        }
        // 起点检查与 count 无关：count==0 表示"到末尾"，起点越界仍然是错的。
        // 2026-10-25：S1 的测试抓出来的——原实现把起点检查放在了 count!=0 里面。
        const std::uint64_t available = channel->sample_count;
        if (ref.start >= available) {
            return "输入通道 " + std::to_string(ref.channel) + " 的起始下标 "
                    + std::to_string(ref.start) + " 超出样本数 " + std::to_string(available);
        }
        if (ref.count != 0 && ref.count > available - ref.start) {
            return "输入通道 " + std::to_string(ref.channel) + " 请求 " + std::to_string(ref.count)
                    + " 点，但从 " + std::to_string(ref.start) + " 起只剩 "
                    + std::to_string(available - ref.start) + " 点";
        }
    }

    // ---- I-2 参数键 ⊆ 目录声明；必填项齐全
    for (const auto &entry : task.params) {
        bool declared = false;
        for (const auto &param : spec.params) {
            if (param.name == entry.first) {
                declared = true;
                break;
            }
        }
        if (!declared) {
            return "未知参数 \"" + entry.first + "\"，本算子接受：" + accepted_names(spec);
        }
    }
    for (const auto &param : spec.params) {
        if (!param.required) {
            continue;
        }
        if (task.params.find(param.name) == task.params.end()) {
            return "缺少必需参数 \"" + param.name + "\"，本算子接受：" + accepted_names(spec);
        }
    }

    // ---- I-3 期望输出个数必须与目录一致
    if (task.expected.output_count != 0 && task.expected.output_count != spec.output_count) {
        return "期望输出个数 " + std::to_string(task.expected.output_count) + " 与目录声明的 "
                + std::to_string(spec.output_count) + " 不一致";
    }

    return {};
}

} // namespace domain
} // namespace dva
