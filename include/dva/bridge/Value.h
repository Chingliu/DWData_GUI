// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// bridge 层：类型化值（P3 详细设计 §6.2）
//
// 为什么需要它：P2 的 invoke 只会传一路 F64（PluginHost.cpp 把 input_count /
// output_count 写死 1u）。P3 的 io.* 需要"一个 UTF8 路径 + 若干 F64 参数 + 多路
// 输出"，所以要在宿主侧有一个能表达 name/type/容量的载体。
//
// **关键设计：value 内部就是 dva_value，不做第二套表示。**
// bridge 的职责是翻译，不是抽象。若 value 有自己的字段集，就出现了"两个事实源"
// （CONTRACT-SOURCES §2.1 第 2 条）。
//
// 命名参数（§4.5）：io.* 的所有输入必须带 name，插件按名字匹配、不依赖顺序。
// name 的存储由 value 自己持有（name_），abi() 每次把指针重新指向它——
// 这样 value 被移动/拷贝后指针仍然有效。

#pragma once

#include "dva/abi/dva_abi.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace dva {
namespace bridge {

enum class value_type : std::uint32_t {
    f64 = DVA_VALUE_F64,
    utf8 = DVA_VALUE_UTF8,
    bytes = DVA_VALUE_BYTES,
};

/// 一次调用的输入或输出。借用语义：data 指向调用方持有的内存，
/// 生命周期 = 本次 invoke（owned_utf8 例外，它自己持有）。
class value
{
public:
    value() = default;

    // ---- 构造：输入 ----
    static value from_f64(std::string name, const double *data, std::size_t n);
    static value from_utf8(std::string name, std::string_view text);
    /// 自己持有文本。**默认应该用它**——from_utf8 指向调用方的 string_view，
    /// 一行表达式里传临时量会悬垂。
    static value owned_utf8(std::string name, std::string text);
    static value from_bytes(std::string name, const void *data, std::size_t n);

    // ---- 构造：输出（可写缓冲，容量由调用方给） ----
    static value writable_f64(std::string name, double *buf, std::size_t capacity);
    static value writable_bytes(std::string name, void *buf, std::size_t capacity);
    /// 可写 UTF-8 输出（如 io.probe 的 format/sdk_version）。
    static value writable_utf8(std::string name, char *buf, std::size_t capacity);

    value_type type() const noexcept { return static_cast<value_type>(v_.type); }
    const std::string &name() const noexcept { return name_; }
    std::size_t element_count() const noexcept
    {
        return static_cast<std::size_t>(v_.element_count);
    }
    std::size_t byte_size() const noexcept { return static_cast<std::size_t>(v_.byte_size); }
    std::size_t byte_capacity() const noexcept
    {
        return static_cast<std::size_t>(v_.byte_capacity);
    }

    /// 输出用：插件回填之后读回实际写入量。
    ///
    /// 两个参数用**不同的强类型**包装，而不是两个 std::size_t：
    ///   1. clang-tidy 的 bugprone-easily-swappable-parameters 会拦同类型相邻参数
    ///      （传反了编译器不报错，但语义全错）
    ///   2. **不能按类型推导**：`dva_channel_desc` 数组用 BYTES 传输时，
    ///      element_count = 通道数 N、byte_size = N × sizeof(desc)，**故意违反**
    ///      "BYTES 的 1 字节 = 1 元素"那条通用规则（ADR-0005 §3.2 明文如此）。
    ///      v1 试图推导，结果把 112 字节的通道表算成 2 字节，第二次 io.channels
    ///      就报缓冲不足。
    struct elements
    {
        std::size_t value;
    };
    struct bytes
    {
        std::size_t value;
    };

    void set_written(elements e, bytes b) noexcept
    {
        v_.element_count = static_cast<std::uint64_t>(e.value);
        v_.byte_size = static_cast<std::uint64_t>(b.value);
    }

    /// 转成 ABI 结构体。返回的 name 指针指向本对象的 name_，
    /// 所以**只要本对象活着就有效**（不要保存返回值的 name）。
    dva_value abi() const noexcept;

private:
    dva_value v_{};
    std::string name_;
    /// owned_utf8 时持有文本内容；其它构造方式为空。
    std::shared_ptr<const std::string> owned_;
};

const char *value_type_name(value_type t) noexcept;

} // namespace bridge
} // namespace dva
