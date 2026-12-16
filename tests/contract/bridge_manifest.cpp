// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// Manifest v0 与确定性发现的契约测试（P2-S1，T-PLG-001/003）。
// REQ-BRG-002 的 SCN-BRG-101..106。
//
// 这份测试的重点不是"能解析合法文件"，而是**非法输入真的被拒绝、且拒绝原因
// 指得出字段**——正向用例只能证明"happy path 没崩"，负向用例才证明规则存在。
//
// 用法：dva_bridge_manifest <v1.1插件> <v1.0模拟插件>
// 夹具：tests/fixtures/manifests/*.json（路径由 CMake 注入 DVA_MANIFEST_FIXTURES）

#include "dva/bridge/Catalog.h"
#include "dva/bridge/Manifest.h"
#include "dva/bridge/PluginHost.h"

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#ifndef DVA_TEST_TMP_DIR
#  define DVA_TEST_TMP_DIR "."
#endif
#ifndef DVA_MANIFEST_FIXTURES
#  define DVA_MANIFEST_FIXTURES "."
#endif

#if defined(DVA_OS_WINDOWS)
#  define DVA_PLUGIN_SUFFIX ".dll"
#  include <direct.h>
#else
#  define DVA_PLUGIN_SUFFIX ".so"
#  include <sys/stat.h>
#endif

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

std::string join(const std::string &dir, const std::string &name)
{
    return dir + "/" + name;
}

std::string fixture(const char *name)
{
    return join(DVA_MANIFEST_FIXTURES, name);
}

std::string make_dir(const std::string &path)
{
#if defined(DVA_OS_WINDOWS)
    _mkdir(path.c_str());
#else
    mkdir(path.c_str(), 0755);
#endif
    return path;
}

bool copy_file(const char *from, const std::string &to)
{
    std::ifstream in(from, std::ios::binary);
    if (!in) {
        return false;
    }
    std::ofstream out(to, std::ios::binary);
    if (!out) {
        return false;
    }
    out << in.rdbuf();
    return static_cast<bool>(out);
}

bool copy_file(const std::string &from, const std::string &to)
{
    return copy_file(from.c_str(), to);
}

// 一个测试目录：放入库文件（真插件）+ 同名 manifest。
bool prepare_entry(const std::string &dir, const std::string &stem, const char *plugin_source,
                   const char *manifest_fixture)
{
    make_dir(dir);
    const std::string library = join(dir, stem + DVA_PLUGIN_SUFFIX);
    const std::string declaration = join(dir, stem + ".manifest.json");
    return copy_file(plugin_source, library) && copy_file(fixture(manifest_fixture), declaration);
}

// 断言某个解析/校验结果是"用 code 拒绝，并且指出 field"。
// 注意：含中文的窄字符串字面量里**不写** `\n` 转义（C4819 的已知触发条件：
// MSVC 按系统代码页成对读字节时会把转义反斜杠吞掉）。所以消息先拼成
// std::string，换行由纯 ASCII 的 "%s\n" 负责。
void expect_reject(const dva::bridge::manifest_result &result, dva::bridge::manifest_error code,
                   const char *field, const char *what)
{
    std::string problem;
    if (result.ok) {
        problem = std::string("[FAIL] ") + what + "（预期被拒绝，实际通过）";
    } else if (result.code != code) {
        problem = std::string("[FAIL] ") + what + "（预期 " + dva::bridge::manifest_error_name(code)
                + "，实际 " + dva::bridge::manifest_error_name(result.code) + "：" + result.message
                + "）";
    } else if (result.field != field) {
        problem = std::string("[FAIL] ") + what + "（预期 field=" + field
                + "，实际 field=" + result.field + "）";
    } else if (result.message.empty()) {
        problem = std::string("[FAIL] ") + what + "（拒绝但 message 为空——现场无法定位）";
    }
    if (!problem.empty()) {
        std::fprintf(stderr, "%s\n", problem.c_str());
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

} // namespace

int run(int argc, char **argv)
{
    if (argc < 3) {
        std::fprintf(stderr, "%s\n", "用法: dva_bridge_manifest <v1.1插件> <v1.0模拟插件>");
        return 2;
    }
    const char *modern_plugin = argv[1];
    const char *legacy_plugin = argv[2];

    const std::string base = std::string(DVA_TEST_TMP_DIR) + "/bridge_manifest";
    make_dir(base);

    // ------------------------------------------------------------ 解析与值域
    {
        const dva::bridge::manifest_result r =
                dva::bridge::load_manifest(fixture("echo-valid.json"));
        check(r.ok, "parse：合法 Manifest 解析通过");
        check(r.value.id == "org.dva.test.echo", "parse：id 读对");
        check(r.value.schema_version == 1, "parse：schema_version == 1");
        check(r.value.abi_major == 1u && r.value.abi_minor_min == 0u, "parse：ABI 字段读对");
        check(r.value.platform == "any" && r.value.arch == "any", "parse：platform/arch 读对");
        check(r.value.entry_symbol == DVA_ABI_ENTRY_SYMBOL, "parse：entry_symbol 取默认值");
        check(!r.value.has_reserved_capabilities, "parse：未出现 reserved 字段时标记为 false");
    }
    {
        const dva::bridge::manifest_result r =
                dva::bridge::load_manifest(fixture("reserved-ok.json"));
        check(r.ok, "parse：带 reserved 占位的 Manifest 仍可解析");
        check(r.value.has_reserved_capabilities && r.value.has_reserved_validation
                      && r.value.has_reserved_requirements,
              "parse：三个 reserved 字段都被记录（语法占位，不校验语义）");
        check(r.value.depends.size() == 1 && r.value.depends[0] == "org.dva.platform.runtime",
              "parse：depends 解析为字符串数组");
    }

    expect_reject(dva::bridge::load_manifest(fixture("missing-id.json")),
                  dva::bridge::manifest_error::missing_field, "id",
                  "reject：缺 id → MISSING_FIELD");
    expect_reject(dva::bridge::load_manifest(fixture("bad-schema.json")),
                  dva::bridge::manifest_error::unsupported_schema, "schema_version",
                  "reject：未知 schema_version → UNSUPPORTED_SCHEMA");
    expect_reject(dva::bridge::load_manifest(fixture("bad-id.json")),
                  dva::bridge::manifest_error::invalid_id, "id",
                  "reject：id 不是反向域名 → INVALID_ID");
    expect_reject(dva::bridge::load_manifest(fixture("bad-version.json")),
                  dva::bridge::manifest_error::invalid_version, "version",
                  "reject：version 含空格 → INVALID_VERSION");
    expect_reject(dva::bridge::load_manifest(fixture("wrong-type.json")),
                  dva::bridge::manifest_error::wrong_type, "abi_major",
                  "reject：abi_major 是字符串 → WRONG_TYPE");
    expect_reject(dva::bridge::load_manifest(fixture("garbage.json")),
                  dva::bridge::manifest_error::parse_error, "",
                  "reject：JSON 语法错 → PARSE_ERROR");
    expect_reject(dva::bridge::load_manifest(join(base, "no-such.manifest.json")),
                  dva::bridge::manifest_error::file_missing, "",
                  "reject：文件不存在 → FILE_MISSING");

    // ------------------------------------------------------------ 环境匹配
    {
        const dva::bridge::manifest_result parsed =
                dva::bridge::load_manifest(fixture("abi-too-new.json"));
        check(parsed.ok, "env：abi_minor_min=99 的 Manifest 语法合法（拒绝发生在环境校验）");
        dva::bridge::host_env env = dva::bridge::default_host_env();
        expect_reject(dva::bridge::validate_manifest(parsed.value, env),
                      dva::bridge::manifest_error::abi_incompatible, "abi_minor_min",
                      "env：要求的 minor 超过宿主 → ABI_INCOMPATIBLE");
    }
    {
        const dva::bridge::manifest_result parsed =
                dva::bridge::load_manifest(fixture("windows-only.json"));
        check(parsed.ok, "env：windows-only Manifest 语法合法");
        dva::bridge::host_env env = dva::bridge::default_host_env();
        env.platform = "linux";
        expect_reject(dva::bridge::validate_manifest(parsed.value, env),
                      dva::bridge::manifest_error::platform_mismatch, "platform",
                      "env：平台不匹配 → PLATFORM_MISMATCH（可解释的拒绝，不是错误）");
        env.platform = "windows";
        env.arch = "arm64";
        expect_reject(dva::bridge::validate_manifest(parsed.value, env),
                      dva::bridge::manifest_error::arch_mismatch, "arch",
                      "env：架构不匹配 → ARCH_MISMATCH");
        env.arch = "x86_64";
        check(dva::bridge::validate_manifest(parsed.value, env).ok, "env：平台与架构都匹配时通过");
    }

    // ------------------------------------------------------------ 路径工具
    {
        check(dva::bridge::manifest_path_for_library("C:/plugins/foo.dll").find("foo.manifest.json")
                      != std::string::npos,
              "path：库路径 → 同名 manifest 路径");
        const std::string root = dva::bridge::normalize_path(base);
        check(dva::bridge::path_within(root, join(root, "a.manifest.json")),
              "path：子路径判定为在内");
        check(!dva::bridge::path_within(root, join(root, ".." + std::string("/escape.json"))),
              "path：越界路径判定为在外");
        check(dva::bridge::normalize_path(join(root, "sub/../x.json"))
                      == dva::bridge::normalize_path(join(root, "x.json")),
              "path：.. 被词法消解");
    }

    // ------------------------------------------------------------ catalog
    const std::string valid_dir = join(base, "valid");
    const std::string mixed_dir = join(base, "mixed");
    const std::string dup_a_dir = join(base, "dup_a");
    const std::string dup_b_dir = join(base, "dup_b");
    const std::string outside_dir = join(base, "outside");

    check(prepare_entry(valid_dir, "dva_echo", modern_plugin, "echo-valid.json"),
          "catalog：valid 目录就位");
    check(prepare_entry(mixed_dir, "reserved", modern_plugin, "reserved-ok.json"),
          "catalog：mixed 目录的合法候选就位");
    check(prepare_entry(mixed_dir, "broken", modern_plugin, "garbage.json"),
          "catalog：mixed 目录的损坏候选就位");
    check(prepare_entry(dup_a_dir, "a", modern_plugin, "dup-a.json")
                  && prepare_entry(dup_b_dir, "b", modern_plugin, "dup-b.json"),
          "catalog：两个重复 ID 目录就位");
    check(prepare_entry(outside_dir, "outside", modern_plugin, "echo-valid.json"),
          "catalog：越界目录就位");

    {
        dva::bridge::catalog_options options;
        options.roots = { valid_dir };
        const dva::bridge::catalog result = dva::bridge::build_catalog(options);
        check(result.entries.size() == 1u, "catalog：单个目录只有 1 条候选");
        check(result.accepted_count == 1u && result.rejected_count == 0u,
              "catalog：合法候选被接受");
        check(result.entries[0].decl.id == "org.dva.test.echo", "catalog：id 读出");
        check(result.entries[0].library_path.find("dva_echo" DVA_PLUGIN_SUFFIX)
                      != std::string::npos,
              "catalog：库路径按约定从 manifest 推导");
        check(result.find("org.dva.test.echo") != nullptr, "catalog：find 能按 id 找到");
        check(result.find("org.dva.test.nosuch") == nullptr, "catalog：find 未知 id 返回空");
    }
    {
        dva::bridge::catalog_options options;
        options.roots = { mixed_dir };
        const dva::bridge::catalog result = dva::bridge::build_catalog(options);
        check(result.entries.size() == 2u, "catalog：坏候选不会被静默丢弃");
        check(result.accepted_count == 1u && result.rejected_count == 1u,
              "catalog：一个合法 + 一个损坏，互不影响");
        bool broken_reported = false;
        for (const auto &entry : result.entries) {
            if (!entry.accepted() && entry.code == dva::bridge::manifest_error::parse_error) {
                broken_reported = true;
            }
        }
        check(broken_reported, "catalog：损坏候选以 PARSE_ERROR 记录在案");
    }
    {
        dva::bridge::catalog_options options;
        options.roots = { dup_a_dir, dup_b_dir };
        const dva::bridge::catalog result = dva::bridge::build_catalog(options);
        check(result.entries.size() == 2u, "catalog：两个目录各一条候选");
        check(result.accepted_count == 0u, "catalog：重复 ID 一条都不接受（拒绝歧义）");
        bool both_flagged = true;
        for (const auto &entry : result.entries) {
            if (entry.code != dva::bridge::manifest_error::duplicate_id || !entry.duplicate) {
                both_flagged = false;
            }
        }
        check(both_flagged, "catalog：两条重复候选都被标记 DUPLICATE_ID");
        check(result.find("org.dva.test.dup") == nullptr, "catalog：歧义 ID 的 find 返回空");
    }
    {
        dva::bridge::catalog_options options;
        options.roots = { valid_dir };
        options.extra_manifests = { join(outside_dir, "outside.manifest.json") };
        const dva::bridge::catalog result = dva::bridge::build_catalog(options);
        bool rejected = false;
        for (const auto &entry : result.entries) {
            if (entry.code == dva::bridge::manifest_error::path_rejected) {
                rejected = true;
            }
        }
        check(rejected, "catalog：显式 manifest 越出根目录 → PATH_REJECTED");
    }
    {
        // 确定性：目录传入顺序不同，结果顺序必须一致。
        dva::bridge::catalog_options forward;
        forward.roots = { valid_dir, mixed_dir };
        dva::bridge::catalog_options backward;
        backward.roots = { mixed_dir, valid_dir };
        const dva::bridge::catalog a = dva::bridge::build_catalog(forward);
        const dva::bridge::catalog b = dva::bridge::build_catalog(backward);
        bool same = a.entries.size() == b.entries.size();
        if (same) {
            for (std::size_t i = 0; i < a.entries.size(); ++i) {
                if (a.entries[i].manifest_path != b.entries[i].manifest_path) {
                    same = false;
                    break;
                }
            }
        }
        check(same, "catalog：枚举顺序变化不影响结果顺序（确定性）");
    }

    // ------------------------------------------------------------ 宿主阶段 B
    {
        const dva::bridge::manifest_result parsed =
                dva::bridge::load_manifest(join(valid_dir, "dva_echo.manifest.json"));
        check(parsed.ok, "host：manifest 可读");
        dva::bridge::plugin_host host;
        const dva::bridge::load_result r = host.load(parsed.value);
        check(r.ok, "host：按 manifest 加载成功");
        check(r.info.manifest_id == "org.dva.test.echo", "host：plugin_info 带上 manifest id");
        check(r.info.has_instance_lifecycle, "host：v1.2 插件如实报告实例生命周期可用");
        host.unload_all();
    }
    {
        // 声明"至少需要 minor 1"，但 v1.0 插件只报 0 → 声明与运行时矛盾，必须拒绝。
        const std::string v10_dir = join(base, "v10");
        check(prepare_entry(v10_dir, "dva_echo_v10", legacy_plugin, "echo-v10-needs-1.json"),
              "host：v1.0 插件 + 声明 minor>=1 的 manifest 就位");
        const dva::bridge::manifest_result parsed =
                dva::bridge::load_manifest(join(v10_dir, "dva_echo_v10.manifest.json"));
        check(parsed.ok, "host：该 manifest 本身合法");
        dva::bridge::plugin_host host;
        const dva::bridge::load_result r = host.load(parsed.value);
        check(!r.ok, "host：运行时 minor 低于声明 → 拒绝加载");
        check(r.error.find("不一致") != std::string::npos, "host：诊断写明声明与运行时不一致");
        check(host.plugins().empty(), "host：被拒绝的插件没有留在 plugins 里");
    }

    std::printf("\nbridge.manifest: %s (%d failure(s))\n", failures == 0 ? "PASS" : "FAIL",
                failures);
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    try {
        return run(argc, argv);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "%s\n", "[FAIL] 未预期的异常：");
        std::fprintf(stderr, "%s\n", e.what());
        return 2;
    } catch (...) {
        std::fprintf(stderr, "%s\n", "[FAIL] 未识别的异常");
        return 2;
    }
}
