// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 进程内 id 源（P7-A2.5 / T-STORE-036）
//
// ## 它为什么存在，而不是"没有 id 源就不发号"
//
// `IRunIdSource` / `IResultIdSource` 的两个实现里，`SqliteIdSource` 要一个结果库；
// 而 D-3 明确允许"**结果目录未配置 → 不装配 SQLite store**"——那时结果只活在本次
// 会话（P9 五态第一态）。既然结果会随进程消失，id 也就可以随进程消失：
// 两者同生共死，语义是一致的。这个类是那条路径的**正当实现**，不是测试替身。
//
// ## 它为什么必须显式传，不能当默认参数
//
// 把 `ids = default_source()` 写进构造函数默认值，所有旧调用点就一行都不用改——
// 但那样"忘了注入"永远不会被编译器发现，于是产品里悄悄用回进程内计数器，
// 而症状（第二次启动结果全写不进去）要到用户那里才出现。
// **P7 的整条主线就是把"忘记"变成编译错误**：`IngestionService` 与
// `ResultAssembler` 的构造参数没有默认值，漏了就是编不过。
//
// ## 与 `next_run_id_ = 1` 的区别（别把这两个当成一回事）
//
// 旧成员是**实例状态**：同一个进程里造两个服务，各从 1 开始，必然撞号
// （`ResultAssembler.h` 的前置条件就是为它写的）。这里的计数器是**进程级**的
// （一个对象被共享），所以同进程内单调。跨重启仍会归零——这恰恰是它只能用于
// "结果本来就不跨重启"的场景的原因。

#pragma once

#include "dva/application/ports/IdSource.h"

namespace dva {
namespace application {

/// 进程内单调递增的 id 源。**只用于"结果不跨重启"的场景**（D-3 / 用例）。
class InMemoryIdSource final : public IRunIdSource, public IResultIdSource
{
public:
    TestRunId next_run() override { return ++run_; }
    ResultId next_result() override { return ++result_; }

private:
    TestRunId run_ = 0;
    ResultId result_ = 0;
};

} // namespace application
} // namespace dva
