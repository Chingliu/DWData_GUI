// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 引擎能力探测的实现（T-UI-020）。

#include "engine_capabilities.h"

#include "dva/json/Json.h"

namespace dva {
namespace app {

bool EngineCapabilities::refresh(application::IEngineFacade &facade,
                                const std::string &engine_id)
{
    Info info;
    info.probed = true;
    std::string reason;
    std::unique_ptr<application::IEngineLease> lease = facade.acquire(engine_id, &reason);
    if (!lease) {
        info.ok = false;
        info.error = reason.empty() ? std::string("取不到引擎租约") : reason;
        infos_[engine_id] = std::move(info);
        return false;
    }
    // `engine.catalog` 只有一路 UTF8 输出；容量按目录的 max_bytes（8192）给。
    // 文本经 `EngineReply::text` 回来（端口缺文本通道的历史问题已在 S3 修掉）。
    application::ParameterSet params;
    std::vector<std::vector<double>> inputs;
    // 目录的 `max_bytes` 是 8192，但**引擎的实际目录可能更大**（m2c 的 28 个算子带
    // params/outputs 就超过 8 KB）。先按声明给，不够就按引擎报的所需值重试一次——
    // 这不是猜，是照它说的扩（与容量协商同一条规矩）。
    std::vector<std::uint64_t> output_elements{ 8192 };
    application::EngineReply reply = lease->invoke("engine.catalog", params, inputs,
                                                   output_elements);
    if (reply.status == application::kEngineStatusBufferTooSmall && !reply.written.empty()
        && reply.written[0] > output_elements[0]) {
        output_elements[0] = reply.written[0] + 1;
        reply = lease->invoke("engine.catalog", params, inputs, output_elements);
    }
    if (reply.status != application::kEngineStatusOk) {
        info.ok = false;
        info.error = reply.error.empty() ? std::string("engine.catalog 调用失败") : reply.error;
        info.error += "（status=" + std::to_string(reply.status) + "，written="
                + (reply.written.empty() ? std::string("空")
                                         : std::to_string(reply.written[0]))
                + "，text=" + std::to_string(reply.text.size()) + "）";
        infos_[engine_id] = std::move(info);
        return false;
    }
    if (reply.text.empty()) {
        info.ok = false;
        info.error = "engine.catalog 没有返回目录文本（引擎没实现或端口被丢弃）";
        infos_[engine_id] = std::move(info);
        return false;
    }
    json::Document doc;
    json::ParseError parse_error;
    if (!doc.parse(reply.text, &parse_error)) {
        info.ok = false;
        info.error = "引擎目录不是合法 JSON：" + parse_error.message;
        infos_[engine_id] = std::move(info);
        return false;
    }
    const json::Value root = doc.root();
    // 老引擎（m2c 的 catalog 里没有这个字段）不给就写 unknown，
    // 让日志与界面都有东西可显示——空串在 printf 里看起来像"程序少打了一段"。
    info.engine_version = std::string(root.member("engine_version").string("unknown"));
    info.mcr_version = std::string(root.member("mcr_version").string());
    info.mcr_root = std::string(root.member("mcr_root").string());
    info.mcr_ready = root.member("mcr_ready").boolean(false);
    const json::Value ops = root.member("ops");
    for (std::size_t i = 0; i < ops.size(); ++i) {
        const std::string op_id(ops.at(i).member("op_id").string());
        if (!op_id.empty()) {
            info.ops.insert(op_id);
        }
    }
    // **空目录不算成功**：`engine.catalog` 返回 `ops: []` 说明 worker 一个算子都没自报
    // （没编入桥、或绑定表坏了）。把它当"可用"会让设置页显示"25 个算子"却一个都点不动。
    info.ok = !info.ops.empty();
    if (!info.ok) {
        info.error = "引擎没有自报任何算子（worker 可能未编入 C++/CLI 桥）";
    }
    infos_[engine_id] = std::move(info);
    return infos_[engine_id].ok;
}

bool EngineCapabilities::has(const std::string &engine_id, const std::string &op_id) const
{
    const auto it = infos_.find(engine_id);
    if (it == infos_.end() || !it->second.ok) {
        return false;
    }
    return it->second.ops.find(op_id) != it->second.ops.end();
}

const EngineCapabilities::Info *EngineCapabilities::info(const std::string &engine_id) const
{
    const auto it = infos_.find(engine_id);
    return (it == infos_.end()) ? nullptr : &it->second;
}

} // namespace app
} // namespace dva
