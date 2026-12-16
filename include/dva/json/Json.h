// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// dva::json —— 全仓唯一的 JSON 门面（宪法 C-25 / ADR-0008 / T-ENG-052）。
//
// 硬约束（违反即缺陷，由 dependency-rules.json 的 C-25 与 arch_check 强制）：
//   * 只有 src/json/Json.cpp 可以 #include <nlohmann/json.hpp>；本头文件**不得**出现任何
//     第三方类型——所以内部用 void* 持有节点，用 shared_ptr<const void> 保活整棵树。
//   * 解析语义与既有的 Manifest 解析器保持一致（这是 json_corpus 等价性测试的前提）：
//       1) 容忍 UTF-8 BOM；2) 嵌套深度上限 32；3) 重复键判错（不是"后者覆盖"）；
//       4) 尾部多余内容判错；5) 数字溢出判错。
//   * 不抛异常跨边界：parse() 内部 catch 全部异常，转成 ParseError。
//   * 字符串视图（string_view）只在底层 Document 存活期间有效；Document 被销毁后
//     任何先前取到的 Value / string_view 都失效（Value 通过 shared_ptr 延长树的生命，
//     所以 Value 本身是安全的，但 string_view 指向树内存储，随树一起失效）。

#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

namespace dva {
namespace json {

enum class Kind {
    null_value,
    boolean,
    number,
    string,
    array,
    object,
};

const char *kind_name(Kind kind) noexcept;

/// 解析失败信息。message 是中文、可直接上屏；offset 是**字节**偏移（不是字符数）。
struct ParseError
{
    std::size_t offset = 0;
    std::string message;
};

class Document;

/// 指向文档内某个节点的轻量句柄。拷贝廉价；持有整棵树的共享所有权，因此
/// 即使 Document 先被销毁，Value 仍然可读（不是悬垂）。
class Value
{
public:
    Value() = default;

    Kind kind() const noexcept;
    bool is_null() const noexcept { return kind() == Kind::null_value; }
    bool is_object() const noexcept { return kind() == Kind::object; }
    bool is_array() const noexcept { return kind() == Kind::array; }

    /// array / object 的元素个数；其它类型返回 0。
    std::size_t size() const noexcept;

    /// object 的第 i 个键（保持**文档顺序**，不是字典序）。越界返回空串。
    std::string_view key_at(std::size_t index) const noexcept;

    /// array 的第 i 个元素；越界返回 null 值。
    Value at(std::size_t index) const;

    /// object 的第 i 个成员的值（与 `key_at(i)` 配对，用于**按文档顺序遍历对象**）。
    /// 为什么必须有它：`at(i)` 只对数组有意义（对 object 返回 null），
    /// 而"遍历对象的键值对"是解析后做结构转换时的常见需求——2026-10-26 迁移
    /// Manifest 解析器时踩到：用 `at(i)` 遍历对象得到一片 null，症状是
    /// "字段存在但类型不对"。越界或非 object 返回 null 值。
    Value member_at(std::size_t index) const;

    /// object 的成员；不存在返回 null 值。key 必须是合法 UTF-8。
    Value member(std::string_view key) const;
    bool has(std::string_view key) const;

    bool boolean(bool fallback = false) const noexcept;
    double number(double fallback = 0.0) const noexcept;
    /// 整数取值：非整数或越界时返回 fallback（不做静默截断）。
    long long integer(long long fallback = 0) const noexcept;
    /// 字符串取值；类型不符返回 fallback。视图随底层树失效。
    std::string_view string(std::string_view fallback = {}) const noexcept;

private:
    friend class Document;

    Value(std::shared_ptr<const void> root, const void *node) noexcept
        : root_(std::move(root)), node_(node)
    {
    }

    std::shared_ptr<const void> root_;
    const void *node_ = nullptr;
};

/// 一个已解析的 JSON 文档。不可拷贝（树可能很大），可移动。
class Document
{
public:
    Document();
    ~Document();
    Document(Document &&other) noexcept;
    Document &operator=(Document &&other) noexcept;
    Document(const Document &) = delete;
    Document &operator=(const Document &) = delete;

    /// 解析。成功返回 true；失败返回 false 并填 error（error 可为 nullptr）。
    /// 同一个 Document 可重复调用 parse（旧内容被替换）。
    bool parse(std::string_view text, ParseError *error);

    /// 根节点。解析失败时是 null 值。
    Value root() const;

    /// 是否已成功解析过。
    bool valid() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// 把 text 按 RFC 8259 转义后**追加**到 out（不加首尾引号）。
/// 非 ASCII 的 UTF-8 字节原样输出（不转成 \u），与控制字符的处理方式见实现注释。
void append_escaped(std::string &out, std::string_view text);

/// 极简 JSON 写出器：只负责"生成合法 JSON"，不做 schema 校验。
/// 为什么要它：手写拼接遇到引号/反斜杠/中文控制字符就会产出非法 JSON，
/// 而症状是"文件打得开、工具解析失败"（engineering-baseline §3.8）。
class Writer
{
public:
    explicit Writer(std::string &out) : out_(out) { }

    void begin_object();
    void end_object();
    void begin_array();
    void end_array();

    /// 写一个键（自动补冒号）。仅在 object 内有效。
    void key(std::string_view name);

    void value(std::string_view text);
    void value(const char *text) { value(std::string_view(text)); }
    void value(double number);
    void value(long long number);
    void value(bool flag);
    void null_value();

    /// 已经写出的字节数（用于 diagnostics 的容量判断）。
    std::size_t written() const noexcept { return out_.size() - base_; }

private:
    void separate();

    std::string &out_;
    std::size_t base_ = 0;
    int depth_ = 0;
    bool first_ = true; // 当前容器内是否还没有元素
    bool after_key_ = false;
};

} // namespace json
} // namespace dva
