// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 源数据页看到的**窄接口**（S1）。实现放在 `apps/dva/pipeline_view.*`。
//
// 为什么不让页面直接拿 `PipelineHost`：`ui` 层不认识 `apps`（依赖方向是
// apps → ui）。`OfflineWorkflow` 用的是同一个套路——页面只认接口，实现由
// 装配层提供。
//
// 为什么状态是**轮询**而不是回调：回调要把 application 线程的事件搬到 GUI
// 线程，而"页面先销毁、事件后到"是这类代码最经典的崩溃来源（P9 §7.5）。
// 500 ms 拉一个 POD，代价可以忽略，生命周期问题不存在。

#pragma once

#include "dva/application/ports/FileQuery.h"
#include "dva/ui/ChannelCurvesView.h"

#include <QString>

#include <cstdint>
#include <vector>

namespace dva {
namespace ui {
namespace shell {

/// 页面要显示的运行状态。**只装事实**，不装判断（判断在页面里做）。
struct PipelineStatus
{
    bool assembled = false; ///< 服务是否装配（未装配 → 页面显示"服务未装配"）
    bool running = false;
    /// 会话**曾经启动过**（`SessionState != kIdle`）。按钮文案靠它区分
    /// "启动监控"与"恢复监控"——两者都不是 running，但对用户是两件事：
    /// 一个是从没开始过，一个是暂停了。
    bool session_started = false;
    QString session_state; ///< 会话状态的中文名
    std::uint64_t rounds = 0;
    std::uint64_t enumerated = 0;
    std::uint64_t pushed = 0;
    std::uint64_t skipped_processed = 0;
    std::uint64_t abandoned = 0;
    std::size_t queue_depth = 0;
    std::size_t queue_capacity = 0;
    std::uint64_t archived = 0;
    std::uint64_t parsed = 0;
    std::uint64_t parse_failed = 0;
    std::uint64_t archive_failed = 0;
    /// 在线批量分析是否装配（缺特征配置时为 false——页面据此说"未装配"而不是"0 批"）。
    bool analysis_ready = false;
    std::uint64_t batches_started = 0;
    std::uint64_t batch_failed = 0;
    /// 当前驻留在内存里的数据集数（长驻进程的"内存有没有涨"只看这一个数）。
    std::size_t runs_resident = 0;
    /// 通道曲线快照代数（T-UI-021）。0 = 本会话尚无解析完成的文件。页面只在
    /// 它变化时才调 `channel_curves()`——500ms 轮询不该每拍都拷贝显示序列。
    std::uint64_t curves_generation = 0;
    QString directory;
    QString last_error_code;
    QString last_error_detail;
    /// 本次启动登记的基线文件数（`kOnlyNew` + 启动前已存在 → 本会话不处理）。
    /// 页面在"监控启动"提示里报出来：否则用户看到"监控中"却不知道目录里
    /// 既有文件被排除了（2026-11-06 事故）。
    std::uint64_t baseline = 0;
};

/// 四张统计卡的数据。**文件数口径**，与 `PipelineStatus::pushed`（尝试次数）分开。
struct DailyStatsView
{
    enum class Scope {
        kUnavailable = 0, ///< 没有可查的来源（未启动/库没打开）→ 页面显示 `—`
        kSession, ///< 只有本次运行的数据（持久域不可用时的降级）
        kToday, ///< 按自然日查询（重启后仍然成立）
    };

    Scope scope = Scope::kUnavailable;
    std::uint64_t discovered = 0; ///< 进入流水线的**文件数**（按身份去重）
    std::uint64_t parsed = 0; ///< 解析成功的文件数
    std::uint64_t attention = 0; ///< 需要关注：解析失败 + 放弃 + 归档失败
    /// 统计范围的脚注（"今日 00:00 起" / "本次运行" / 不可用原因）。
    /// 由实现方给出**已经翻译好**的中文——页面不解释稳定码。
    QString scope_note;
};

class IPipeline
{
public:
    virtual ~IPipeline() = default;

    virtual PipelineStatus status() const = 0;

    /// 启动。失败时 `err` 是稳定码（`not_configured` / `directory_unreadable` …）。
    virtual bool start(QString *err) = 0;

    /// 选择试验项目（设计 D-1/D-2）。**监控进行中**拒绝（`test_item_locked`）；
    /// 暂停态允许——实现方会结束旧会话（会话行标 `stopped`）再接受新项目，
    /// 在途文件没处理完则拒绝（`test_item_busy`，D-16 的归属边界）。
    /// 启动前的最后一次成功选择决定本次会话的项目快照。
    virtual bool select_test_item(int test_item_index, QString *err) = 0;

    /// 当前生效的项目（Start 时冻结）。`index < 0` = 尚未启动或目录缺失。
    virtual int active_test_item_index() const = 0;
    /// 暂停 = 停止接收新文件（不等于停止正在跑的解析）。
    virtual void pause() = 0;
    virtual bool resume(QString *err) = 0;
    /// 手动扫一次（"刷新状态"）。返回 `(扫到, 入队)`；未启动时返回 `(-1, 0)`。
    virtual std::pair<int, int> scan_once() = 0;

    /// 文件清单（分页）。`error.code` 非空时页面显示原因，而不是"没有文件"。
    virtual application::FileQueryPage files(const application::FileFilter &filter,
                                             application::FileSortKey sort,
                                             const std::string &cursor, std::size_t limit) = 0;

    /// 最近文件表的数据（源数据页）。与 `files()` 的差别只有**范围**：
    /// 生产实现返回"今日 00:00 起"的持久域明细（`page.scope == kPersistent`），
    /// 表头据此写"今日"；没有持久域时退回本次运行（`kSession`）。
    ///
    /// 默认实现退回 `files()`：脚本化 `IPipeline`（用例）不必实现它，
    /// 行为与加这个方法之前完全一致（表头写"仅本次运行"）。
    virtual application::FileQueryPage recent_files(std::size_t limit)
    {
        return files(application::FileFilter{}, application::FileSortKey::kDiscoveredAtDesc, "",
                     limit);
    }

    /// 最新解析完成文件的通道曲线快照（T-UI-021，`ui::ChannelCurveSnapshot`）。
    /// 实现方锁内值拷贝；页面按 `status().curves_generation` 变化才调用。
    /// 快照在解析完成当场捕获（`ParsedRun` 驻留短命，轮询去仓库取必然落空——
    /// 设计 §1.3），所以**没有加载态**：要么 generation == 0，要么内容完整。
    virtual ChannelCurveSnapshot channel_curves() const = 0;

    /// 四张统计卡的数据（**文件数**口径，不是入队尝试次数）。
    ///
    /// 三条纪律：
    ///   * `discovered` 是去重后的文件数——同一文件被稳定性门拒一次再重推，
    ///     只能算一个（2026-11-06 现场："只分析 1 个，卡片显示 2"）；
    ///   * `scope == kUnavailable` 时页面必须显示 `—`（P9 §8.2：未启动不是 0）；
    ///   * 默认实现返回 `kUnavailable`：脚本化 `IPipeline`（用例）不必实现它。
    virtual DailyStatsView daily_stats() const { return DailyStatsView{}; }
};

} // namespace shell
} // namespace ui
} // namespace dva
