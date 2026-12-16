// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// dva::json 的契约语料（C-25 / T-ENG-052 / 设计 §17.2 4.2）。
//
// 这个文件是"迁移 Manifest 解析器"的安全网：S8b 会把同一批输入同时喂给
// 旧解析器与 facade，断言**接受/拒绝的结论一致**。所以这里的用例不是随便挑的——
// 每一条都对应既有 Manifest 解析器的一个已实现语义：
//   * 容忍 UTF-8 BOM（Manifest.cpp:801）
//   * 嵌套深度上限 32（Manifest.cpp:43）
//   * 重复键判错（Manifest.cpp:187）
//   * 尾部多余内容判错（Manifest.cpp:79）
//   * 数字溢出判错
// 另有 writer 的转义与往返、Value 的严格取值。

#include "dva/json/Json.h"

#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <string_view>

namespace {

int failures = 0;

void check(bool ok, const char *what)
{
    if (!ok) {
        std::printf("[FAIL] %s\n", what);
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

using dva::json::Document;
using dva::json::Kind;
using dva::json::ParseError;

bool parses(std::string_view text, ParseError *error = nullptr)
{
    Document doc;
    return doc.parse(text, error);
}

void rejects(const char *what, std::string_view text)
{
    ParseError error;
    Document doc;
    const bool ok = doc.parse(text, &error);
    if (ok) {
        std::printf("[FAIL] %s（本应拒绝，却解析成功）\n", what);
        ++failures;
        return;
    }
    // 失败路径必须带非空诊断——这是 ABI-SPEC §5.4 的同一要求。
    if (error.message.empty()) {
        std::printf("[FAIL] %s（拒绝了但诊断为空）\n", what);
        ++failures;
        return;
    }
    std::printf("[PASS] %s -> %s\n", what, error.message.c_str());
}

// ---------------------------------------------------------------- 接受面

void corpus_accept()
{
    check(parses("{}"), "空对象");
    check(parses("[]"), "空数组");
    check(parses(" \t\r\n{ }\n"), "首尾空白");
    check(parses("\xEF\xBB\xBF{\"a\":1}"), "容忍 UTF-8 BOM");

    // 文档顺序：catalog 靠 key_at 保持顺序，不能是字典序。
    Document doc;
    ParseError error;
    const bool ok = doc.parse(R"({"zeta":1,"alpha":2,"mid":3})", &error);
    check(ok, "普通对象");
    if (ok) {
        const auto root = doc.root();
        check(root.is_object() && root.size() == 3, "对象元素数");
        check(root.key_at(0) == "zeta" && root.key_at(1) == "alpha" && root.key_at(2) == "mid",
              "key_at 保持文档顺序（不是字典序）");
        check(root.member("alpha").integer() == 2, "member 取值");
        check(root.member("nope").is_null(), "缺失成员返回 null");
        check(root.key_at(99).empty(), "key_at 越界返回空串");
        check(root.at(0).is_null(), "对 object 调 at() 返回 null（不越界）");
    }

    // 类型与嵌套
    Document nested;
    check(nested.parse(R"({"a":[1,2.5,true,null,"s"],"b":{"c":-7}})", &error), "嵌套结构");
    const auto root = nested.root();
    const auto arr = root.member("a");
    check(arr.is_array() && arr.size() == 5, "数组元素数");
    check(arr.at(0).kind() == Kind::number && arr.at(0).integer() == 1, "整数元素");
    check(std::fabs(arr.at(1).number() - 2.5) < 1e-12, "浮点元素");
    check(arr.at(2).boolean(), "布尔元素");
    check(arr.at(3).is_null(), "null 元素");
    check(arr.at(4).string() == "s", "字符串元素");
    check(root.member("b").member("c").integer() == -7, "嵌套对象取值");
    check(arr.at(9).is_null(), "数组越界返回 null");

    // 严格取值：不静默截断
    Document strict;
    check(strict.parse(R"({"f":1.5,"big":18446744073709551615,"s":1})", &error), "严格取值用例");
    check(strict.root().member("f").integer(-1) == -1, "1.5 不截断成 1（返回 fallback）");
    check(strict.root().member("big").integer(-1) == -1, "超出 long long 的整数返回 fallback");
    check(strict.root().member("s").string("def") == "def", "类型不符时 string 返回 fallback");

    // Unicode 转义
    Document uni;
    check(uni.parse(R"({"k":"\u4e2d\u6587"})", &error), "\\u 转义");
    check(uni.root().member("k").string() == "中文", "\\u 转义解码为 UTF-8");
}

// ---------------------------------------------------------------- 拒绝面

void corpus_reject()
{
    rejects("重复键", R"({"a":1,"a":2})");
    rejects("嵌套重复键", R"({"o":{"a":1,"a":2}})");
    rejects("尾部垃圾", R"({"a":1} x)");
    rejects("单引号", "{'a':1}");
    rejects("注释", R"({"a":1} // hi)");
    rejects("未闭合对象", R"({"a":1)");
    rejects("未闭合字符串", R"({"a":"x})");
    rejects("数字溢出", R"({"a":1e999})");
    // 非法 UTF-8 字节在运行期拼出来：直接写进源码会让源文件本身不是合法 UTF-8，
    // MSVC 会报 C4819（"当前代码页无法表示的字符"）——2026-10-25 实测。
    std::string bad_utf8 = "{\"a\":\"";
    bad_utf8.push_back(static_cast<char>(0xFF));
    bad_utf8 += "\"}";
    rejects("非法 UTF-8 字节", bad_utf8);
    rejects("空文本", "");
    rejects("只有空白", "   \n\t ");

    // 深度 32 可以，33 不行（与 Manifest.cpp 的 kMaxDepth 一致）
    std::string deep32;
    for (int i = 0; i < 32; ++i) {
        deep32 += '[';
    }
    for (int i = 0; i < 32; ++i) {
        deep32 += ']';
    }
    check(parses(deep32), "深度 32 可解析");

    std::string deep33;
    for (int i = 0; i < 33; ++i) {
        deep33 += '[';
    }
    for (int i = 0; i < 33; ++i) {
        deep33 += ']';
    }
    rejects("深度 33 超限", deep33);

    // 字符串里的括号不算深度（预扫必须跳过字符串）
    std::string brackets_in_string = "{\"a\":\"";
    for (int i = 0; i < 40; ++i) {
        brackets_in_string += '[';
    }
    brackets_in_string += "\"}";
    check(parses(brackets_in_string), "字符串内的括号不计入深度");
}

// ---------------------------------------------------------------- Writer

void writer_cases()
{
    std::string out;
    {
        dva::json::Writer writer(out);
        writer.begin_object();
        writer.key("quote");
        writer.value(std::string_view("a\"b"));
        writer.key("backslash");
        writer.value(std::string_view("c\\d"));
        writer.key("newline");
        writer.value(std::string_view("e\nf"));
        writer.key("control");
        writer.value(std::string_view(std::string("g\x01h")));
        writer.key("chinese");
        writer.value(std::string_view("中文"));
        writer.key("number");
        writer.value(1.5);
        writer.key("integer");
        writer.value(static_cast<long long>(-42));
        writer.key("flag");
        writer.value(true);
        writer.key("nothing");
        writer.null_value();
        writer.end_object();
    }

    ParseError error;
    Document doc;
    check(doc.parse(out, &error), "writer 产出的 JSON 可被解析（转义正确）");
    if (doc.valid()) {
        const auto root = doc.root();
        check(root.member("quote").string() == "a\"b", "引号往返");
        check(root.member("backslash").string() == "c\\d", "反斜杠往返");
        check(root.member("newline").string() == "e\nf", "换行往返");
        check(root.member("control").string() == std::string("g\x01h"), "控制字符往返");
        check(root.member("chinese").string() == "中文", "中文原样输出（不转 \\u）");
        check(std::fabs(root.member("number").number() - 1.5) < 1e-12, "浮点往返");
        check(root.member("integer").integer() == -42, "整数往返");
        check(root.member("flag").boolean(), "布尔往返");
        check(root.member("nothing").is_null(), "null 往返");
    }

    // NaN / Inf 写成 null：JSON 没有这两个值，编一个假数字更糟。
    std::string nan_out;
    {
        dva::json::Writer writer(nan_out);
        writer.begin_array();
        writer.value(std::nan(""));
        writer.value(std::numeric_limits<double>::infinity());
        writer.end_array();
    }
    check(nan_out == "[null,null]", "NaN/Inf 写成 null");

    // 嵌套与逗号
    std::string nested;
    {
        dva::json::Writer writer(nested);
        writer.begin_object();
        writer.key("a");
        writer.begin_array();
        writer.value(static_cast<long long>(1));
        writer.begin_object();
        writer.key("b");
        writer.value(std::string_view("c"));
        writer.end_object();
        writer.end_array();
        writer.end_object();
    }
    check(nested == R"({"a":[1,{"b":"c"}]})", "嵌套写出格式正确");

    // written() 用于 diagnostics 的容量判断
    std::string counted;
    {
        dva::json::Writer writer(counted);
        writer.begin_object();
        writer.key("k");
        writer.value(std::string_view("v"));
        writer.end_object();
        check(writer.written() == counted.size(), "written() 等于实际字节数");
    }
}

} // namespace

int main()
{
    corpus_accept();
    corpus_reject();
    writer_cases();

    if (failures == 0) {
        std::printf("json_corpus: PASS\n");
        return 0;
    }
    std::printf("json_corpus: FAIL (%d)\n", failures);
    return 1;
}
