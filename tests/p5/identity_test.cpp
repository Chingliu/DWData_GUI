// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 身份三层（P5-S0-10，对应 P5 详细设计 §8.3.2、F-47 的单元版）
//
// 核心断言只有一句：**哈希回填前后 `DiscoveryKey` 逐字节相同**。
// v2.2 把哈希拼进去重键，于是"从未计算"变"已计算"之后同一文件变成另一个文件，
// seen / in_flight / ledger.find / 归档匹配四处同时失效。
//
// DVA_MUTATION: 在 Identity.cpp 的 `DiscoveryKey::str()` 末尾拼上 `|` + 哈希字段
// （或让 trace_id 参与 str）→ "哈希回填后 key 不变" 变红。

#include "dva/application/Identity.h"

#include "evidence.h"
#include <cstdio>
#include <string>

namespace {

using namespace dva::application;

int failures = 0;

/// §11.7 证据：`main` 返回时落 `run.json`。`DVA_TEST_ID` 由 CMake 按 target
/// 注入（`dva_p5_x` → `p5.x`），与本用例的 ctest 名是同一个字符串。
dva::test::Evidence evidence(DVA_TEST_ID);

void check(bool ok, const char *what)
{
    // 断言计数必须进证据：run.json 的 assertions 字段原先恒为 0，
    // 读者会以为"一条断言都没做"（N-03/A-1 要抓的正是这个形态）。
    evidence.add_assertions(1);
    if (!ok) {
        std::printf("[FAIL] %s\n", what);
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

bool contains(const std::string &s, const char *needle)
{
    return s.find(needle) != std::string::npos;
}

} // namespace

int main()
{
    // ---- 发现键的字符串形态：无哈希段 ---------------------------------------
    {
        const DiscoveryKey key = make_discovery_key("proj", "C:/data/a.dxd", 109086208, 123456789);
        const std::string s = key.str();
        check(s == "v1|C:/data/a.dxd|109086208|123456789", "str() 格式为 v1|path|size|mtime");
        check(!contains(s, "hash") && !contains(s, "sha") && !contains(s, "blake"),
              "str() 不含任何哈希字样（GATE-P5-21 的 grep 断言）");
    }

    // ---- 哈希回填：key 不变、trace_id 变 ------------------------------------
    {
        FileIdentity identity;
        identity.key = make_discovery_key("proj", "C:/data/a.dxd", 109086208, 123456789);
        identity.frozen_at_unix_ns = 1000;

        const std::string key_before = identity.key.str();
        const std::string trace_before = identity.trace_id();
        check(!identity.has_content_hash(), "初始状态无内容哈希");
        check(contains(trace_before, "nohash"), "未计算哈希时 trace_id 以 nohash 结尾");

        // 解析完成后补算哈希（模拟 T1→T3）
        identity.content.algo = "blake3-256";
        identity.content.value = "abc123";
        identity.content.state = FingerprintState::kOk;
        identity.content.bytes_hashed = 109086208;
        identity.content.scope = "full";

        check(identity.has_content_hash(), "哈希回填后 has_content_hash");
        check(identity.key.str() == key_before, "哈希回填后 DiscoveryKey 逐字节相同（F-47 ①）");
        check(identity.trace_id() != trace_before, "trace_id 变化（追溯等级提升）");
        check(contains(identity.trace_id(), "blake3-256:abc123"), "trace_id 带算法与值");
    }

    // ---- same_file_as：路径+size+mtime 决定，来源标识不参与 ------------------
    {
        const DiscoveryKey a = make_discovery_key("projA", "C:/d/a.dxd", 10, 100);
        const DiscoveryKey b = make_discovery_key("projB", "C:/d/a.dxd", 10, 100);
        const DiscoveryKey c = make_discovery_key("projA", "C:/d/a.dxd", 11, 100);

        check(a.same_file_as(b), "同路径同 size 同 mtime → 同一文件（来源标识不同不影响）");
        check(!a.same_file_as(c), "size 变了 → 不同文件");
        check(!(a == b), "operator== 还要求来源标识一致（更严格，用于跨项目比较）");
    }

    // ---- 路径规范化：分隔符、重复斜杠、`.` 段、末尾斜杠 ---------------------
    {
        check(canonicalize_path("C:\\data\\\\a.dxd") == "C:/data/a.dxd", "反斜杠与重复斜杠统一");
        check(canonicalize_path("C:/data/./a.dxd") == "C:/data/a.dxd", "去掉 . 段");
        check(canonicalize_path("C:/data/") == "C:/data", "去掉末尾斜杠");
        check(canonicalize_path("\\\\server\\share\\a.dxd") == "//server/share/a.dxd",
              "UNC 前缀保留（不折叠成相对路径，否则与 server/share 共用去重键）");
    }

    // ---- 七态枚举的顺序是 ABI 级的：不许重排 --------------------------------
    {
        check(static_cast<int>(AdmissionStage::kDiscovered) == 0, "kDiscovered == 0");
        check(static_cast<int>(AdmissionStage::kRejected) == 3,
              "kRejected == 3（v2.3 新增，位置固定）");
        check(static_cast<int>(AdmissionStage::kAbandoned) == 6, "kAbandoned == 6（七态）");
    }

    evidence.set_failures(failures);
    if (failures == 0) {
        std::printf("\nP5_IDENTITY_PASSED\n");
        return 0;
    }
    std::printf("\nP5_IDENTITY_FAILED: %d\n", failures);
    return 1;
}
