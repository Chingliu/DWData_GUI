// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 数据读取工厂端口（P5-S2-01，对应 P5 详细设计 §2.5、§10.3、F-05）
//
// ## 为什么需要一个"工厂"端口，而不是直接 new 一个 reader
//
// §10.3 的伪代码第一行就是 `reader = factory.create()`，并且明确规定
// **一文件一实例**：`ITestDataReader` 的实现内部持有 SDK 的 reader 槽位
// （`IO-DATA-PLANE-CONTRACT.md` §7.1，全局只有 8 个），跨文件复用同一个实例
// 会让"哪个槽位属于哪个文件"变成运行期猜谜。工厂是唯一知道"这个实例绑定哪个
// 文件"的地方，所以实例化必须经它。
//
// ## 为什么计数器在端口上，而不是测试里自己数
//
// F-05 的判据是"打开/关闭计数在每个用例结束时相等"。旧系统的缺陷形态
// （附录 B 表 B-7）是**异常路径不关文件**：`DataAnalyse.cs:332-337` 只覆盖
// 正常路径，于是解析失败一次就泄漏一个 SDK 槽位，第 8 次之后全部打不开。
//
// 这种缺陷**只有计数能发现**：泄漏时程序照常返回结果，日志里没有一行异常，
// 用例逐条断言也全绿——因为泄漏是"多了一个没人关的句柄"，不是"少了一个结果"。
// 所以计数必须由**生产方**（适配器）维护：如果让测试自己数，测试只能数到自己
// 主动调的那几次，漏掉的恰好是"以为不用关"的那条路径。
//
// 计数器是进程级的、原子的、只增不减的：`opened - closed` 就是当前泄漏数。

#pragma once

#include "dva/domain/Ports.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

namespace dva {
namespace application {

/// 进程级 reader 生命周期计数（F-05 的唯一事实源）。
///
/// `opened` 在 `open()` **成功**后加一，`closed` 在 `close()` 真正执行后加一。
/// 失败的 `open()` 不计入 `opened`——否则"打开失败"会被算成"泄漏一个"，
/// 计数器就失去了分辨能力（无法区分"没打开"与"打开了没关"）。
struct ReaderLifecycleCounters
{
    std::atomic<std::uint64_t> opened{ 0 };
    std::atomic<std::uint64_t> closed{ 0 };
    /// `close()` 被调用但实例从未成功打开的次数。正常路径恒为 0；
    /// 非零说明有人在没打开的情况下调了 close（幂等允许，但值得看见）。
    std::atomic<std::uint64_t> close_without_open{ 0 };

    std::uint64_t leak() const noexcept
    {
        const std::uint64_t o = opened.load(std::memory_order_acquire);
        const std::uint64_t c = closed.load(std::memory_order_acquire);
        return o > c ? o - c : 0;
    }

    void reset() noexcept
    {
        opened.store(0, std::memory_order_release);
        closed.store(0, std::memory_order_release);
        close_without_open.store(0, std::memory_order_release);
    }
};

/// 进程级计数器。**故意是自由函数而不是单例类**：单例会让测试之间互相污染
/// （前一个用例的泄漏变成后一个用例的红灯，定位成本高），而"进程级"本来
/// 就是这里想要的粒度——F-05 断言的是"整个用例结束后没有泄漏"。
ReaderLifecycleCounters &reader_lifecycle_counters() noexcept;

/// 创建 reader 的工厂。实现方在 `apps/dva/adapters`（那里可以 include bridge）。
///
/// 返回的实例**必须**已经绑定 `path`（但尚未打开——打开是 `ITestDataReader::open`），
/// 且析构时必须自行 `close()`（RAII，§10.3 的 `guard on_exit`）。
struct IReaderFactory
{
    virtual ~IReaderFactory() = default;

    /// 一文件一实例。`path` 只用于诊断与绑定，不在这里打开。
    virtual std::unique_ptr<domain::ITestDataReader> create(const std::string &path) = 0;

    /// 工厂自身的可用性（例如 SDK 未加载时返回 false + 原因）。
    /// **不是**"文件能不能读"——那是 `probe()` 的事。
    virtual bool available(std::string *reason) const = 0;
};

} // namespace application
} // namespace dva
