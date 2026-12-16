// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 线程探针端口（P5-S1-08，对应 P5 详细设计 §A.6、N-01）
//
// N-01 要防的是旧系统最直观的那个缺陷：`FormOffline.cs:457` 在 `CellClick` 里
// 同步解析 `.dxd`，界面直接卡死。判据不是"代码看起来在后台"，而是**每次跨插件
// 调用都记录调用线程**，然后断言"没有一次发生在 UI 线程上"。
//
// 端口而不是全局变量的理由：全局变量在测试里无法隔离（两个用例并行跑就串），
// 而且"生产里关掉、测试里打开"必然写成 `#ifdef`。

#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace dva {
namespace application {

struct IThreadProbe
{
    virtual ~IThreadProbe() = default;

    /// 每次跨插件调用（`engine.invoke` / `io.read_samples`）前调用。
    /// `what` 是稳定短码（"engine.invoke:decomp.emd.all"），用于定位违规点。
    virtual void on_cross_plugin_call(const char *what) = 0;

    /// 全部调用都发生在非 UI 线程 → true。**没有任何调用时返回 true**
    /// （"没做过"不是违规；判"做过且做错了"才是本端口的事）。
    virtual bool all_calls_off_ui_thread() const = 0;
};

/// 记录型实现：保存每次调用的线程 id 与判定，供测试逐条断言。
///
/// `ui_thread_id` 由装配方注入（`apps/dva` 传主线程 id）。S1 没有 UI，测试里
/// 传当前线程 id 即可构造"在 UI 线程上调了插件"这个违规样本。
class RecordingThreadProbe final : public IThreadProbe
{
public:
    explicit RecordingThreadProbe(std::uint64_t ui_thread_id = 0);

    void on_cross_plugin_call(const char *what) override;
    bool all_calls_off_ui_thread() const override;

    struct Call
    {
        std::string what;
        std::uint64_t thread_id = 0;
        bool on_ui_thread = false;
    };

    std::vector<Call> calls() const;
    std::size_t violation_count() const;

    /// 把当前线程登记为 UI 线程（装配时调一次）。
    static std::uint64_t current_thread_id();

private:
    mutable std::mutex mu_;
    std::uint64_t ui_thread_id_ = 0;
    std::vector<Call> calls_;
};

} // namespace application
} // namespace dva
