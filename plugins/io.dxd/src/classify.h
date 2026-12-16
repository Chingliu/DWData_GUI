// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 通道"能不能读"的分类（契约 §10 的五类）
//
// 为什么单独一个头文件而不是塞进 io_dxd.cpp：
//   `native_channel_count - supported_channel_count` 这个差值可能来自五种完全
//   不同的原因，契约要求逐类点名。而真实样本里**一个都没有**（4 通道样本全是
//   数值型，338 通道样本全是 dtSingle/dtByte），所以这条路径在 L4 上无法被
//   证伪——只能靠 L3 的单测覆盖分类函数本身。分类逻辑一旦埋在 500 行的
//   op_channels 里，就没有独立的证伪手段了。
//
// 纯函数、不依赖 SDK 类型（用 int 而不是 enum DWDataType），所以单测不需要
// 加载 SDK，CI 上也能跑。

#pragma once

#include <cstdint>
#include <string>

namespace dva
{
namespace io_dxd
{

/// 不支持的类别。`none` 表示可读。
enum class unsupported : std::uint32_t
{
    none = 0,
    array, // array_size > 1：多值共享同一组时间戳
    text, // dtText
    complex, // dtComplexSingle / dtComplexDouble
    binary, // dtBinary / dtCAN* / dtBytes*
    unknown_kind, // DW_CH_TYPE >= 3（SDK 新语义，本版不认识）
};

/// 分类输入。字段名与 SDK 的 DWChannel 对齐。
struct channel_traits
{
    std::int32_t array_size = 1;
    std::int32_t data_type = 0;
    std::int32_t ch_type = 0;
    bool kind_known = true; // ch_type 是否落在已知值域 0/1/2
};

/// 判定顺序即优先级：数组优先于类型（一个 array_size=2 的 dtText 通道，
/// 对用户来说首先是"数组通道"）；未知 kind 放最后——它意味着"SDK 说了什么
/// 我们不认识"，这比"类型不支持"更需要报告。
inline unsupported classify(const channel_traits &t)
{
    if (t.array_size > 1)
    {
        return unsupported::array;
    }
    switch (t.data_type)
    {
    case 11: // dtText
        return unsupported::text;
    case 9: // dtComplexSingle
    case 10: // dtComplexDouble
        return unsupported::complex;
    case 12: // dtBinary
    case 13: // dtCANPortData
    case 14: // dtCANFDPortData
    case 15: // dtBytes8
    case 16: // dtBytes16
    case 17: // dtBytes32
    case 18: // dtBytes64
        return unsupported::binary;
    default:
        break;
    }
    if (!t.kind_known)
    {
        return unsupported::unknown_kind;
    }
    return unsupported::none;
}

/// 诊断里的字段名（契约 §10 的表）。
inline const char *unsupported_field(unsupported u)
{
    switch (u)
    {
    case unsupported::array:
        return "unsupported.array_channel";
    case unsupported::text:
        return "unsupported.text_channel";
    case unsupported::complex:
        return "unsupported.complex_channel";
    case unsupported::binary:
        return "unsupported.binary_channel";
    case unsupported::unknown_kind:
        return "unsupported.unknown_kind";
    case unsupported::none:
        break;
    }
    return "";
}

/// 五类的聚合计数 + 每类的原生索引（最多记 8 个，够定位且不让诊断串无限长）。
struct unsupported_summary
{
    std::uint32_t count[6] = { 0, 0, 0, 0, 0, 0 };
    std::string indices[6];

    void add(unsupported u, int native_index)
    {
        const auto k = static_cast<std::size_t>(u);
        if (k >= 6)
        {
            return;
        }
        ++count[k];
        if (count[k] <= 8)
        {
            if (!indices[k].empty())
            {
                indices[k] += ",";
            }
            indices[k] += std::to_string(native_index);
        }
    }

    std::uint32_t total() const
    {
        std::uint32_t sum = 0;
        for (std::uint32_t c : count)
        {
            sum += c;
        }
        return sum;
    }

    /// 组装成一行可上屏的诊断；无未支持通道时返回空串。
    std::string text() const
    {
        std::string out;
        for (std::size_t k = 1; k < 6; ++k)
        {
            if (count[k] == 0)
            {
                continue;
            }
            if (!out.empty())
            {
                out += "；";
            }
            out += unsupported_field(static_cast<unsupported>(k));
            out += "=" + std::to_string(count[k]);
            out += "（原生索引 " + indices[k];
            if (count[k] > 8)
            {
                out += ",…";
            }
            out += "）";
        }
        if (out.empty())
        {
            return out;
        }
        return "另有 " + std::to_string(total()) + " 个通道未列出：" + out;
    }
};

} // namespace io_dxd
} // namespace dva
