// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 前进性看门狗（P5-S1，对应 P5 详细设计 §6.5 / I-10、F-24）
//
// ## 为什么需要它
//
// m2c 算子 28/28 不可取消：一个算子如果内部死循环或卡在 FFTW 计划上，
// `TaskManager` 看到的永远是 `Running`——它没有任何办法区分"在算"和"卡住"。
// 结果是 UI 上一个永远 37% 的进度条，和一个永远不会结束的关闭流程。
//
// 判据只能是**时间**：距最后一次心跳超过阈值就是 stalled。而"心跳"必须来自
// 真实进展（`progress()` 回调或阶段切换），不能来自"线程还活着"——线程活着
// 但什么都不做，正是要抓的形态。
//
// ## 三条设计约束（对应 F-24 的三条断言）
//
// 1. **只报不改**：看门狗不取消、不杀线程、不改任务状态。它唯一的产出是
//    "这个 id 卡了" + 一条 error 级诊断。不可取消的任务杀不掉，假装能杀
//    只会让关闭流程误判为"已排空"。
// 2. **正常长任务不得误报**（F-24 ③）：所以阈值比的是"距最后一次心跳"，
//    不是"总运行时长"。一个跑 10 分钟但每 200 ms 报一次进度的任务不算卡。
// 3. **同一个卡顿只报一次**：反复报同一条会淹没日志，也会让"卡了几个"这个
//    计数失去意义。心跳恢复后再次卡住才算新的一次。
//
// ## 为什么它不是线程
//
// 看门狗由外部 `scan(now)` 驱动（S1 的调度器 tick 或 UI 定时器）。自带线程会
// 引入第二个时间源与第二个生命周期，而它要做的只是"比较两个整数"。
// 纯函数化的另一个好处是：阈值边界可以用 `ManualClock` 精确断言，不用 sleep。

#pragma once

#include "dva/application/Types.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DiagnosticsSink.h"

#include <cstdint>
#include <map>
#include <mutex>
#include <vector>

namespace dva {
namespace application {

class ProgressWatchdog
{
public:
    struct Config
    {
        /// 距最后一次心跳超过它就算 stalled。默认 5 s：m2c 单个阶段的最长
        /// 观测耗时是 2.1 s（`realdata_baseline` 的 `decomp.emd.all`），
        /// 留一倍余量；再小会把正常的慢算子当成卡死。
        std::int64_t stall_threshold_ms = 5000;
    };

    /// `clock` / `diag` 可为空：纯逻辑单测不需要它们（`scan` 的 `now` 由调用方给）。
    ///
    /// 两个重载而不是 `Config config = Config{}`：`Config` 带 NSDMI，GCC 9.3 拒绝在
    /// 类内默认实参里构造它（MSVC 放行）。麒麟是目标平台，写成可移植形式。
    ProgressWatchdog(IClock *clock = nullptr, IDiagnosticsSink *diag = nullptr);
    ProgressWatchdog(IClock *clock, IDiagnosticsSink *diag, const Config &config);

    /// 任务进入 `Running`。**必须**在派发成功之后调，否则"排队等了两分钟"
    /// 会被算成"跑了两分钟没进展"。
    void watch(TaskId tid, std::int64_t now_ms);

    /// 收到一次真实进展（`progress()` 回调 / 阶段切换）。刷新计时并清除"已报过"。
    void beat(TaskId tid, std::int64_t now_ms);

    /// 任务终局（任何终态）。不再跟踪。
    void forget(TaskId tid);

    /// 判定并返回**本次新发现**的 stalled 任务。已报过的不重复返回。
    /// 每个新发现都记一条 error 级诊断（`subject` = "t-<id>"，`code` = "task_stalled"）。
    std::vector<TaskId> scan(std::int64_t now_ms);

    /// 某任务当前是否处于 stalled（含已报过的）。不推进任何状态。
    bool is_stalled(TaskId tid, std::int64_t now_ms) const;

    std::size_t watching() const;
    /// 累计报过几次（不是"当前有几个卡着"）。
    std::uint64_t stall_reports() const;

private:
    struct Record
    {
        std::int64_t last_beat_ms = 0;
        bool reported = false;
    };

    mutable std::mutex mu_;
    IClock *clock_ = nullptr;
    IDiagnosticsSink *diag_ = nullptr;
    Config config_;
    std::map<TaskId, Record> records_;
    std::uint64_t reports_ = 0;
};

} // namespace application
} // namespace dva
