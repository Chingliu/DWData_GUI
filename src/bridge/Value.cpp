// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// bridge 层：类型化值的实现（P3-S2）。
//
// 所有构造都把 struct_size 填成 sizeof(dva_value)（宪法 C-21），
// 并保证 element_count / byte_size / byte_capacity 三者自洽：
//   F64   —— byte_size == element_count * sizeof(double)
//   UTF8  —— element_count == byte_size（1 字节 = 1 元素）
//   BYTES —— element_count == byte_size
// 这三条是 ABI-SPEC §5.1 的原文要求，写错会被 abi.negative.contract 拦住。

#include "dva/bridge/Value.h"

namespace dva {
namespace bridge {
namespace {

dva_value base(std::uint32_t type) noexcept
{
    dva_value v{};
    v.struct_size = static_cast<std::uint32_t>(sizeof(dva_value));
    v.type = type;
    return v;
}

} // namespace

value value::from_f64(std::string name, const double *data, std::size_t n)
{
    value out;
    out.v_ = base(DVA_VALUE_F64);
    // ABI 的 data 是 void*（v1.1 冻结签名）；输入侧插件不得写，const_cast 不构成写通道。
    out.v_.data = const_cast<double *>(data);
    out.v_.element_count = static_cast<std::uint64_t>(n);
    out.v_.byte_size = out.v_.element_count * sizeof(double);
    out.v_.byte_capacity = out.v_.byte_size;
    out.name_ = std::move(name);
    return out;
}

value value::from_utf8(std::string name, std::string_view text)
{
    value out;
    out.v_ = base(DVA_VALUE_UTF8);
    out.v_.data = const_cast<char *>(text.data());
    out.v_.element_count = static_cast<std::uint64_t>(text.size());
    out.v_.byte_size = out.v_.element_count;
    out.v_.byte_capacity = out.v_.byte_size;
    out.name_ = std::move(name);
    return out;
}

value value::owned_utf8(std::string name, std::string text)
{
    value out;
    out.v_ = base(DVA_VALUE_UTF8);
    out.owned_ = std::make_shared<const std::string>(std::move(text));
    out.v_.data = const_cast<char *>(out.owned_->data());
    out.v_.element_count = static_cast<std::uint64_t>(out.owned_->size());
    out.v_.byte_size = out.v_.element_count;
    out.v_.byte_capacity = out.v_.byte_size;
    out.name_ = std::move(name);
    return out;
}

value value::from_bytes(std::string name, const void *data, std::size_t n)
{
    value out;
    out.v_ = base(DVA_VALUE_BYTES);
    out.v_.data = const_cast<void *>(data);
    out.v_.element_count = static_cast<std::uint64_t>(n);
    out.v_.byte_size = out.v_.element_count;
    out.v_.byte_capacity = out.v_.byte_size;
    out.name_ = std::move(name);
    return out;
}

value value::writable_f64(std::string name, double *buf, std::size_t capacity)
{
    value out;
    out.v_ = base(DVA_VALUE_F64);
    out.v_.data = buf;
    out.v_.element_count = 0; // 由插件回填实际写入量
    out.v_.byte_size = 0;
    out.v_.byte_capacity = static_cast<std::uint64_t>(capacity * sizeof(double));
    out.name_ = std::move(name);
    return out;
}

value value::writable_bytes(std::string name, void *buf, std::size_t capacity)
{
    value out;
    out.v_ = base(DVA_VALUE_BYTES);
    out.v_.data = buf;
    out.v_.element_count = 0;
    out.v_.byte_size = 0;
    out.v_.byte_capacity = static_cast<std::uint64_t>(capacity);
    out.name_ = std::move(name);
    return out;
}

value value::writable_utf8(std::string name, char *buf, std::size_t capacity)
{
    value out;
    out.v_ = base(DVA_VALUE_UTF8);
    out.v_.data = buf;
    out.v_.element_count = 0; // 由插件回填实际写入长度
    out.v_.byte_size = 0;
    out.v_.byte_capacity = static_cast<std::uint64_t>(capacity);
    out.name_ = std::move(name);
    return out;
}

dva_value value::abi() const noexcept
{
    dva_value v = v_;
    // 每次重新指向：value 被移动/拷贝后 name_ 的地址会变，缓存旧指针必然悬垂。
    v.name = name_.empty() ? nullptr : name_.c_str();
    return v;
}

const char *value_type_name(value_type t) noexcept
{
    switch (t) {
    case value_type::f64:
        return "f64";
    case value_type::utf8:
        return "utf8";
    case value_type::bytes:
        return "bytes";
    }
    return "unknown";
}

} // namespace bridge
} // namespace dva
