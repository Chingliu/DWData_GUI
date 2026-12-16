// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 记账的实现（设计 §7.7 / §7.7.1）。见 diagnostics.h 的说明。

#include "diagnostics.h"

#include "catalog_data.h"
#include "dva/json/Json.h"

#include <chrono>
#include <cstring>
#include <map>
#include <string>
#include <string_view>

namespace dva {
namespace engine {

namespace {

constexpr std::size_t kMaxTextBytes = 64u;   // 降级时字符串的裁剪长度

struct MetaTable
{
    std::map<std::string, OpMeta, std::less<>> by_id;
};

/// 从嵌入的目录里抽出 (op_id -> algorithm_version, quality)。
///
/// 为什么不在这里写死一张表：写死就有两份事实源，目录改了诊断不改，最后没人知道哪份对。
/// 目录本身就是 engine.catalog 的返回值，逐字节同一份（catalog_data.cpp.in 的注释）。
const MetaTable &meta_table()
{
    static const MetaTable table = [] {
        MetaTable built;
        json::Document doc;
        json::ParseError error;
        if (!doc.parse(catalog_json(), &error)) {
            return built; // 目录坏了：返回空表，诊断里留空字符串（不假装有元数据）
        }
        const json::Value ops = doc.root().member("ops");
        for (std::size_t i = 0; i < ops.size(); ++i) {
            const json::Value op = ops.at(i);
            const std::string id(op.member("op_id").string());
            if (id.empty()) {
                continue;
            }
            OpMeta meta;
            meta.algorithm_version = std::string(op.member("algorithm_version").string());
            meta.quality = std::string(op.member("quality").member("quality").string());
            built.by_id.emplace(id, std::move(meta));
        }
        return built;
    }();
    return table;
}

void append_fnv(std::uint64_t &hash, const void *bytes, std::size_t size)
{
    const unsigned char *data = static_cast<const unsigned char *>(bytes);
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= static_cast<std::uint64_t>(data[i]);
        hash *= 1099511628211ULL;
    }
}

/// 写一份记账。
///
/// `truncated=true` 是**降级形式**（§7.7.1）：只保留"定位一次调用"必需的 8 个字段
/// （op_id / elapsed_ms / input_samples / output_elements / algorithm_version / quality /
/// fft_backend / truncated），丢掉 notes、params_hash、cancel_checks、threads_used、impl_version。
/// 为什么不是"砍半截字符串"：那样产物不是合法 JSON，下游解析失败会把"记账放不下"
/// 变成"分析失败"。为什么丢掉哈希与线程数：它们是追溯用的**附加**信息，
/// 而前 6 个字段是"哪次调用、多大规模、什么质量"——降级时优先保这 6 个。
std::string render(const Diagnostics &diag, bool truncated)
{
    const OpMeta &meta = op_meta(diag.op_id);
    std::string out;
    json::Writer writer(out);
    writer.begin_object();
    writer.key("op_id");
    writer.value(diag.op_id);
    writer.key("elapsed_ms");
    writer.value(diag.elapsed_ms);
    writer.key("input_samples");
    writer.value(static_cast<long long>(diag.input_samples));
    writer.key("output_elements");
    writer.value(static_cast<long long>(diag.output_elements));
    writer.key("algorithm_version");
    writer.value(meta.algorithm_version);
    if (!truncated) {
        writer.key("impl_version");
        writer.value("0.1.0-p4");
    }
    if (!truncated) {
        writer.key("params_hash");
        writer.value("0x" + [&] {
            static const char *digits = "0123456789abcdef";
            std::string text(16, '0');
            std::uint64_t value = diag.params_hash;
            for (int i = 15; i >= 0; --i) {
                text[static_cast<std::size_t>(i)] = digits[value & 0xfu];
                value >>= 4;
            }
            return text;
        }());
    }
    writer.key("quality");
    writer.value(meta.quality);
    if (!truncated) {
        writer.key("cancel_checks");
        writer.value(static_cast<long long>(diag.cancel_checks));
        writer.key("threads_used");
        writer.value(static_cast<long long>(diag.threads_used));
    }
    writer.key("fft_backend");
    writer.value(diag.fft_backend);
    writer.key("truncated");
    writer.value(truncated);
    // 降级形式**整条丢掉 notes**（而不是写成 null）：写 null 反而比 `[]` 更长，
    // 会出现"降级后比完整形式还大"的荒唐结果——2026-10-25 实测踩到过。
    if (!truncated) {
        writer.key("notes");
        writer.begin_array();
        for (const std::string &note : diag.notes) {
            if (note.size() > kMaxTextBytes) {
                writer.value(std::string_view(note).substr(0, kMaxTextBytes));
            } else {
                writer.value(note);
            }
        }
        writer.end_array();
    }
    writer.end_object();
    return out;
}

} // namespace

const OpMeta &op_meta(const char *op_id)
{
    static const OpMeta empty;
    if (op_id == nullptr) {
        return empty;
    }
    const MetaTable &table = meta_table();
    const auto it = table.by_id.find(std::string_view(op_id));
    return (it == table.by_id.end()) ? empty : it->second;
}

std::uint64_t params_hash(const dva_value *inputs, std::uint32_t count)
{
    std::uint64_t hash = 14695981039346656037ULL;
    if (inputs == nullptr) {
        return hash;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        const dva_value &value = inputs[i];
        if (value.name != nullptr) {
            append_fnv(hash, value.name, std::strlen(value.name));
        }
        append_fnv(hash, &value.type, sizeof(value.type));
        if (value.data == nullptr) {
            continue;
        }
        if (value.type == DVA_VALUE_UTF8) {
            const std::size_t take = (value.byte_size < kMaxTextBytes)
                                         ? static_cast<std::size_t>(value.byte_size)
                                         : kMaxTextBytes;
            append_fnv(hash, value.data, take);
        } else if (value.element_count == 1 && value.byte_size == sizeof(double)) {
            append_fnv(hash, value.data, sizeof(double));
        } else {
            // 向量只吃长度：内容哈希会让记账开销随样本数线性增长。
            append_fnv(hash, &value.element_count, sizeof(value.element_count));
        }
    }
    return hash;
}

std::uint32_t write_diagnostics(const Diagnostics &diag, dva_value *out)
{
    if (out == nullptr) {
        return DVA_STATUS_INVALID_ARGUMENT;
    }
    const std::string full = render(diag, false);
    if (out->data != nullptr && out->byte_capacity >= full.size()) {
        std::memcpy(out->data, full.data(), full.size());
        out->byte_size = full.size();
        out->element_count = full.size();
        return DVA_STATUS_OK;
    }

    // 降级：丢 notes、置 truncated:true。**不改变主状态码**——一次成功的分析
    // 不该因为记账写不下而变成失败（§7.7.1 明确要求）。
    const std::string reduced = render(diag, true);
    if (out->data != nullptr && out->byte_capacity >= reduced.size()) {
        std::memcpy(out->data, reduced.data(), reduced.size());
        out->byte_size = reduced.size();
        out->element_count = reduced.size();
        return DVA_STATUS_OK;
    }

    // 连降级形式都装不下（容量远小于目录声明的 8192 B）：**记账放弃，分析照旧成功**。
    // 返回 BUFFER_TOO_SMALL 会把"调用方给了 64 字节"变成"一次成功的分析失败"，
    // 正是 §7.7.1 要防的事。byte_size=0 是可观测的（宿主能看出"这次没记账"）。
    out->byte_size = 0;
    out->element_count = 0;
    return DVA_STATUS_OK;
}

Timer::Timer()
    : start_ns_(static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now().time_since_epoch())
              .count()))
{
}

double Timer::elapsed_ms() const
{
    const std::uint64_t now = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    return static_cast<double>(now - start_ns_) / 1.0e6;
}

} // namespace engine
} // namespace dva
