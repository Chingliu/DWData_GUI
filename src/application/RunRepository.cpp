// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 已解析数据集仓库实现（P5-S2-04）。

#include "dva/application/RunRepository.h"

#include <utility>

namespace dva {
namespace application {

TestRunId InMemoryRunRepository::add(ParsedRun run)
{
    TestRunId id = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        // `ParsedRun.run_id` 为 0 时由仓库分配；非 0 时**尊重调用方**（S2-08 的
        // 端到端用例要按已知 id 查询）。分配时跳过已占用的号，避免覆盖。
        id = run.run_id;
        if (id == 0) {
            while (runs_.count(next_id_) > 0) {
                ++next_id_;
            }
            id = next_id_++;
        }
        run.run_id = id;
        if (runs_.count(id) > 0) {
            // 同号覆盖是缺陷，不是特性：两次解析同一个文件会得到两个不同的
            // `ParsedRun`（内容可能不同），覆盖会让"某个任务引用的 run"在
            // 中途变成另一个对象。返回 0 让调用方知道没写进去。
            return 0;
        }
        runs_.emplace(id, std::move(run));
    }
    // 回调在**锁外**：它要写库（毫秒级 I/O），攥着 `mu_` 做会让 M5/M10 的读
    // 全部排队（见 `set_on_added` 的头注释）。
    if (on_added_) {
        on_added_(id);
    }
    return id;
}

void InMemoryRunRepository::set_on_added(std::function<void(TestRunId)> on_added)
{
    // 不取锁：装配期调用，且 `add()` 在锁外读它——取锁会造成"设的时候锁、
    // 读的时候不锁"的假象，比不加锁更误导。约束写在头文件里。
    on_added_ = std::move(on_added);
}

bool InMemoryRunRepository::remove(TestRunId id)
{
    std::lock_guard<std::mutex> lock(mu_);
    return runs_.erase(id) > 0;
}

bool InMemoryRunRepository::release(TestRunId id)
{
    // 端口上的 `release` 与具体的 `remove` 是同一件事：内存实现里"放手"
    // 就是"从 map 里删掉"，样本随之析构。保留两个名字是为了让端口的方法
    // 语义（放手）与实现的方法语义（删记录）各自可读。
    return remove(id);
}

const domain::TestRun *InMemoryRunRepository::find(TestRunId id) const
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = runs_.find(id);
    return it == runs_.end() ? nullptr : &it->second.run;
}

const ParsedRun *InMemoryRunRepository::find_parsed(TestRunId id) const
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = runs_.find(id);
    return it == runs_.end() ? nullptr : &it->second;
}

std::size_t InMemoryRunRepository::size() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return runs_.size();
}

std::vector<TestRunId> InMemoryRunRepository::ids() const
{
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<TestRunId> out;
    out.reserve(runs_.size());
    for (const auto &kv : runs_) {
        out.push_back(kv.first);
    }
    return out;
}

} // namespace application
} // namespace dva
