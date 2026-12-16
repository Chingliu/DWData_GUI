// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 已解析数据集仓库（P5-S2-04，对应 P5 详细设计 §10.5 的 `IRunRepository`）
//
// ## 它解决什么问题
//
// M5 的提交校验要回答"这个通道存不存在、有多长"，M10 要拿到样本，M11 要拿
// 采样率写轴。三处都需要"按 TestRunId 找到那个 `ParsedRun`"。
//
// ## 为什么仓库持有 `ParsedRun` 而不是 `TestRun`
//
// `TestRun` 不含样本（`TestRun.h` 开头那段）。只持有 `TestRun` 的话，M10
// 拿不到数据；只持有样本的话，通道元数据要另存一份——两份就必然漂移。
// `ParsedRun` 两者都在里面，是天然的仓库元素。
//
// ## 线程模型
//
// M5 在提交线程读，M10 在工作线程读，M1/M3 在解析线程写。所以：
//   * `add` 加写锁，`find*` 加读锁；
//   * **返回裸指针**，指针在 `remove` 之前有效。这不是偷懒：`ParsedRun` 里
//     有 176 MiB 的样本，按值返回会让每次查询复制一遍。代价是调用方必须
//     保证"查询结果不跨 `remove` 存活"——`remove` 只在引用归零后调用（§10.3
//     的所有权表），所以这条约束在架构上成立，不是口头约定。

#pragma once

#include "dva/application/Ingestion.h"
#include "dva/application/Types.h"
#include "dva/domain/TestRun.h"

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace dva {
namespace application {

struct IRunRepository
{
    virtual ~IRunRepository() = default;

    /// 元数据视图。找不到返回 nullptr。
    virtual const domain::TestRun *find(TestRunId id) const = 0;
    /// 完整视图（含样本）。找不到返回 nullptr。
    virtual const ParsedRun *find_parsed(TestRunId id) const = 0;
    /// 当前持有的数据集数。
    virtual std::size_t size() const = 0;

    /// 释放一个数据集（样本 + 元数据），返回是否真的删掉了。
    ///
    /// ## 为什么这个动作必须在端口上
    ///
    /// 在线流水线是**长驻**的：每分析完一个文件，那份 `ParsedRun` 就得放手。
    /// 一个 109 MB 的 `.dxd` 解析后约 184 MB 常驻，跑一天就是几十 GB。
    /// "什么时候放手"只有持有 `TestRunId` 的装配层知道（批次终态之后），
    /// 而端口是唯一能表达它的地方——让装配层去 `dynamic_cast` 具体实现，
    /// 就是把"仓库是内存实现"这个临时事实焊进调用方。
    ///
    /// 默认返回 false：只读实现（测试替身、将来的只读视图）不必支持。
    /// **不许**实现成"静默成功"——返回 true 必须真的不再持有样本，
    /// 否则调用方会以为内存已经还回去了。
    virtual bool release(TestRunId) { return false; }
};

class InMemoryRunRepository final : public IRunRepository
{
public:
    /// 转移所有权并返回 `run_id`（调用方已填或这里分配）。
    ///
    /// 入仓**成功之后**会回调 `set_on_added()` 注册的那个函数（如果设了）；
    /// 回调拿到的号一定已经能 `find_parsed()` 到。返回 0（同号覆盖被拒）时不回调。
    TestRunId add(ParsedRun run);
    bool remove(TestRunId id);

    /// 数据集入仓后的通知（装配层用，P7-A2.5-3）。
    ///
    /// ## 为什么这个钩子在 application 层，而它要干的事是写库
    ///
    /// `application` 不认识 `store`（依赖规则，`dependency-rules.json`）。所以这里
    /// 只发"某个号入仓了"，由装配层（`main.cpp`）把 `SqliteRunHistory::record()`
    /// 接上去。**端口上没有 `add`** 是故意的（`IRunRepository` 只有读 + `release`）：
    /// 造 run 行只允许走 `IngestionService` → `add` 这一条路，这个钩子复用的正是它，
    /// 而不是给持久层开第二个入口。
    ///
    /// ## 为什么给 `TestRunId` 而不是 `const ParsedRun &`
    ///
    /// `ParsedRun` 里可能有 176 MiB 样本。按引用递出去，回调就得活过仓库的锁
    /// （`runs_` 是 `std::map`，引用只在锁内有效），而回调里是毫秒级的磁盘 I/O——
    /// 那会把 M5 的提交校验和 M10 的取样本全堵在这把锁上。给号，回调自己
    /// `find_parsed()`：读锁、短、不跨 I/O。
    ///
    /// ## 两条约束（都是"用错就静默"的那种）
    ///
    /// 1. **必须在任何线程调 `add()` 之前设**（装配期）。本类不为它加锁：
    ///    加了锁反而让人以为可以随时换。
    /// 2. **回调里不许抛**。它在 `add()` 的返回路径上，抛出去等于"解析成功却让
    ///    产品崩"，而调用方连 `run_id` 都拿不到。
    void set_on_added(std::function<void(TestRunId)> on_added);

    const domain::TestRun *find(TestRunId id) const override;
    const ParsedRun *find_parsed(TestRunId id) const override;
    std::size_t size() const override;
    bool release(TestRunId id) override;

    std::vector<TestRunId> ids() const;

private:
    mutable std::mutex mu_;
    std::map<TestRunId, ParsedRun> runs_;
    TestRunId next_id_ = 1;
    std::function<void(TestRunId)> on_added_;
};

} // namespace application
} // namespace dva
