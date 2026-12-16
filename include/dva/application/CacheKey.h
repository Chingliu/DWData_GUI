// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果缓存键（S2，设计 `docs/design/ANALYSIS-OPEN-ASYNC-AND-RESULT-CACHE-DESIGN.md` §3.1）
//
// ## 为什么是规范化文本，不是哈希
//
// 键要**可读**：出问题时能直接在日志或 sqlite 里比对两行是不是"同一个请求"。
// 长度约 200 字符，做唯一索引没有负担。哈希则要求一个跨平台一致的算法
// （store 层是 Qt-free，拿不到 QCryptographicHash；引入 BLAKE3 是又一个依赖）。
//
// ## 三条规则，每条都有判据
//
// 1. **段序固定**、`|` 分隔。`identity_key` 自己含 `|`（`v1|path|size|mtime`），
//    所以它占**一整段**而不是一格——解析时按前缀取，不做 split。
// 2. **浮点用 `%.17g`**。JSON 序列化器的默认浮点是 6 位有效数字，会把
//    `100.0000001` 和 `100` 变成同一个键（判据 B-1 就是打这个）。
// 3. **参数按容器序遍历**。`ParameterSet` 是 `std::map`，遍历即字典序；
//    换成 `unordered_map` 必须先排序，否则同样的参数会得到不同的键。
//
// ## 键里必须有的东西（缺一条就会给出"看起来对但是旧的"图）
//
// `identity_key`（文件改了键就变）、`channel_id`、`op_id` + `op_version`
// （算子契约升级）、`engine_id` + `engine_version`（换引擎数值不同）、
// `start`/`count`（区间）、`parameters`（含 `l` 与 `feature_id`）。
//
// **不含**：时间、用户、`app_version`——升级程序不该让缓存失效（输出形状变了
// 靠读回时的形状校验兜底，见 `offline_workflow.cpp` 的命中路径）。

#pragma once

#include "dva/application/Types.h"

#include <cstdint>
#include <string>

namespace dva {
namespace application {

/// 建键的输入。全部字段都由**提交侧**填：store 不该反推（它看不到 `identity_key`
/// 之外的东西，也不知道 `l_used` 这种派生量）。
struct CacheKeyInput
{
    /// `DiscoveryKey::str()`：`v1|path|size|mtime_ns`。空 = 不缓存（无文件来源）。
    std::string identity_key;
    std::int64_t channel_id = 0;
    std::string op_id;
    std::string op_version;
    std::string engine_id;
    std::string engine_version;
    /// 换算后的区间（**不是**百分比，也不是用户输入的 `l`——守卫后的值才进键）。
    std::uint64_t start = 0;
    std::uint64_t count = 0;
    const ParameterSet *parameters = nullptr;
};

/// 返回规范化键；`identity_key` 或 `op_id` 为空时返回空串（= 这一路不参与缓存）。
std::string build_cache_key(const CacheKeyInput &in);

} // namespace application
} // namespace dva
