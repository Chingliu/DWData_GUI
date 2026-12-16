// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果存储端口（P5-S1-08，对应 P5 详细设计 §A.7.8、§8.7）
//
// P5 只定契约，P7 实现 SQLite；测试用内存版（本文件）。
//
// **铁律（§8.7 规则 2 / F-29）：`commit` 失败不得回写终态。**
// 持久化是独立维度——`Succeeded` 说的是"结果已进入可查询集合"，不是"已落盘"。
// 把 commit 失败改成 `Failed` 会同时破坏 I-01（终态唯一）与"结果可查询"这个
// 已经对外成立的承诺。

#pragma once

#include "dva/application/Result.h"

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace dva {
namespace application {

struct IResultStore
{
    virtual ~IResultStore() = default;

    /// 幂等键 = `ResultId`。重复 commit 同一 id 视为成功（幂等），不覆盖。
    ///
    /// `canonical`（可空）：非空时回填**实际落库**的 `ResultId`。`cache_key` 撞上
    /// 已有行时它可能 ≠ `result.result_id`——调用方**必须**用它，否则随后
    /// `acquire(result.result_id)` 查不到（那行根本没写进去），症状是"分析成功
    /// 但结果取不回来"。没有冲突时回填 `result.result_id`（或不改）。
    virtual bool commit(const AnalysisResult &result, std::string *err,
                        ResultId *canonical = nullptr) = 0;

    /// 按内容键找一条**可复用**的结果（S2，schema v5）。空键或没有命中返回 `nullopt`。
    ///
    /// 只认"成功 + 载荷齐"的行：载荷缺失的行看起来命中，但 `acquire` 会拿到空图，
    /// 那比 miss 糟得多。
    virtual std::optional<ResultId> find_by_cache_key(std::string_view key) = 0;

    /// 查询：`out` 只在返回 true 时被写。**这就是 §8.7 的"可查询集合"**。
    ///
    /// 注意它是**按值拷出**——92 MB 的结果拷一次就是这个量级。P6 的图谱要
    /// 长期持有载荷，不能靠它（见 `acquire`）。
    virtual bool query(ResultId id, AnalysisResult *out) = 0;

    /// 取**共享句柄**（G1，P6 的 S2 前置）。不存在返回空指针。
    ///
    /// 与 `query` 的区别不是"省一次拷贝"，而是**所有权形态**：
    /// - `query` 交出的是一份拷贝，调用方释放后就没关系了；
    /// - `acquire` 交出共享所有权，**句柄比 `erase` 活得长**——这正是 P6 需要的
    ///   "缩放时源数据还在"：结果被从可查询集合里摘掉之后，已经画在图上的
    ///   那份载荷仍然有效，直到最后一个持有者释放。
    ///
    /// 为什么返回 `shared_ptr<const AnalysisResult>` 而不是裸指针或引用：
    /// 裸指针无法表达"我还活着"，而 `erase` 之后裸指针立刻悬空。
    virtual std::shared_ptr<const AnalysisResult> acquire(ResultId id) = 0;

    /// 删除（仅供测试清理与引用归零后的安全点回收）。
    virtual bool erase(ResultId id, std::string *err) = 0;

    /// 当前持有的结果数（诊断用）。
    virtual std::size_t size() const = 0;
};

/// 内存实现：S1 的发布目标。`fail_next_commit()` 用于注入 F-12/F-29 的
/// "发布失败"——端口自带注入点，比在测试里写一个专门的失败类更不容易漏。
class InMemoryResultStore final : public IResultStore
{
public:
    bool commit(const AnalysisResult &result, std::string *err,
                ResultId *canonical = nullptr) override;
    std::optional<ResultId> find_by_cache_key(std::string_view key) override;
    bool query(ResultId id, AnalysisResult *out) override;
    std::shared_ptr<const AnalysisResult> acquire(ResultId id) override;
    bool erase(ResultId id, std::string *err) override;
    std::size_t size() const override;

    /// 让下一次 `commit` 返回 false（`err = "store_full"`）。计数式，避免"永远失败"
    /// 把后续正常路径也一起打红。
    void fail_next_commit(int times = 1);

private:
    mutable std::mutex mu_;
    /// **存共享指针而不是值**（G1）。换成 `shared_ptr` 是容器契约变更：
    /// `query` 变成兼容包装（`*out = *ptr`），`erase` 的语义变成"摘掉 map 里的
    /// 引用"——已发出的句柄仍然有效。这一条同时解决了"P6 缩放时源数据还在"。
    std::map<ResultId, std::shared_ptr<const AnalysisResult>> results_;
    /// 缓存键 → result_id（S2）。内存版也要有索引，否则"命中"这条路径在单测里
    /// 只能靠 SQLite 才测得到，而绝大多数用例跑的是内存版。
    std::map<std::string, ResultId, std::less<>> cache_keys_;
    int fail_commits_ = 0;
};

} // namespace application
} // namespace dva
