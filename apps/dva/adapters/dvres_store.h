// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `.dvres` 落盘结果库（P5-S2-07，对应 §8.7、§11.1.3 E2）
//
// ## 它为什么是"旁路文件"而不是数据库
//
// 持久化的正式形态归 P7（§8.1：SQLite）。S2 需要的只是一件更小的事：
// **证明 `IResultStore` 这个端口真的能落盘并被另一个进程读回来**。
// 如果 S2 直接上 SQLite，"能不能落盘"与"P7 的库设计对不对"就缠在一起，
// 失败时无法归因。所以这里是**一个文件一条结果**的最小格式。
//
// ## 格式（v1）
//
//   offset 0   8   magic "DVRES\0\0\0"
//   offset 8   4   version（小端 u32，当前 1）
//   offset 12  4   field_count
//   offset 16  12×field_count  字段表：{u32 id, u32 type, u64 length}
//   之后            各字段的载荷，**按字段表顺序**紧排
//   末尾       4   crc32（IEEE，覆盖从 offset 0 到载荷结束）
//
// ## 为什么要有字段表
//
// 固定偏移布局一旦加字段就必须升版本、且旧文件全部读不了。字段表让"读不认识
// 的字段"变成"跳过 length 字节"，于是**向前兼容是结构性的**，不靠纪律。
// 这也让"字段逐个 =="这条验收（E2 ③）能落地：读回来的是**按 id 对齐**的字典，
// 少一个必需字段就是 `incomplete_file`，而不是"恰好偏移对上了"。
//
// ## 为什么 CRC 在**末尾**
//
// 写完才知道 CRC。放在头部的写法要求"先写头、再写载荷、再回头改头"，
// 中途崩溃会留下一个 CRC 正确的**半个文件**（头部那 4 字节还没被改写，
// 而载荷已经变了）——那比没有 CRC 更糟：校验通过了，内容是错的。
//
// ## 为什么先写临时文件再改名
//
// `kill -9` 落在写入中途时，目标文件必须要么是**完整的旧版本**，要么是
// **完整的新版本**，不能是半个。改名在同一卷上是原子的。这不是过度设计：
// E2 的第 ② 步就是 kill 之后重启读回。

#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "dva/application/Result.h"
#include "dva/application/ports/ResultStore.h"

namespace dva {
namespace app {

/// 落盘格式的错误码（稳定短码，测试按码断言）。
namespace dvres_code {
inline constexpr const char *kOk = "ok";
inline constexpr const char *kIoError = "io_error";
inline constexpr const char *kBadMagic = "bad_magic";
inline constexpr const char *kBadVersion = "bad_version";
inline constexpr const char *kTruncated = "truncated";
inline constexpr const char *kCrcMismatch = "crc_mismatch";
inline constexpr const char *kIncompleteFile = "incomplete_file";
inline constexpr const char *kInvalidId = "invalid_id";
inline constexpr const char *kNotFound = "not_found";
} // namespace dvres_code

/// 一条结果 = 一个 `<id>.dvres` 文件。目录不存在时 `commit` 会尝试创建。
class DvresResultStore final : public application::IResultStore {
public:
    explicit DvresResultStore(std::string directory);

    bool commit(const application::AnalysisResult &result, std::string *err,
                application::ResultId *canonical = nullptr) override;
    /// 文件存储**没有索引**，按内容键查是 O(n) 且没有权威性——如实返回空（= 不缓存）。
    /// 这条路径只在结果库不可用时启用，本就不该指望缓存。
    std::optional<application::ResultId> find_by_cache_key(std::string_view key) override;
    bool query(application::ResultId id, application::AnalysisResult *out) override;
    /// 共享句柄（G1）。**文件存储做不到零拷贝**：这里必然读一次文件，
    /// 换来的只是"读完之后可以被多方共享"。真正的零拷贝要等 P7 换成内存/SQLite 缓存。
    std::shared_ptr<const application::AnalysisResult> acquire(application::ResultId id) override;
    bool erase(application::ResultId id, std::string *err) override;
    std::size_t size() const override;

    /// 单文件读（`query` 内部用它；测试与修复工具也直接用）。
    /// 成功时 `*err` 为 `"ok"`，失败时是上面某个稳定码 + 冒号后的细节。
    static bool read_file(const std::string &path, application::AnalysisResult *out,
                          std::string *err);

    std::string path_of(application::ResultId id) const;
    const std::string &directory() const { return dir_; }

private:
    std::string dir_;
    mutable std::mutex mu_;
};

} // namespace app
} // namespace dva
