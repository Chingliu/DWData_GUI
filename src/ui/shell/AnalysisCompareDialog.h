// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// "数据分析与对比"窗口（T-UI-022，设计 `docs/design/ONLINE-ANALYSIS-WINDOW-DESIGN.md`）。
//
// 复刻旧 WinForms `FormRTA` 的布局与内容（特征分析 2×2 四图 / 对比分析 两列各 3 图 /
// 取样数据整通道包络 + 通道/特征列表 + 数据长度/区间/对比方式），控件与风格用
// ElaWidgetTools / Qt。与旧窗的**有意差异**见设计 §0.3（实时监听线程/结果入库/
// 文件对比死代码不复刻）与 §8（spectrum.bode 替代 plotfft_f、fs 口径、试验时间显示"—"）。
//
// 数据锚定 `open_for` 传入的文件行（D2）：`load_file` 真解析一次，窗口内所有图都来自
// 这次解析；计算同步在 GUI 线程（离线 16 窗既有纪律，§8.4 登记异步化归口）。
// 绘图全部经 `ui::CurvePanelGrid`（shell 禁 qwt，GATE-P9-06 / forbidden 门）。

#pragma once

#include "OfflineWorkflow.h"

#include "dva/application/Feature.h"
#include "dva/application/ports/FileQuery.h"

#include <QDialog>
#include <QElapsedTimer>

#include <memory>
#include <vector>

class QLabel;
class QListWidget;
class QSpinBox;
class QDoubleSpinBox;
class QLineEdit;
class QComboBox;
class QRadioButton;
class QTabWidget;
class QWidget;
class QPushButton;
class QTimer;
class ElaProgressRing;

namespace dva {
namespace ui {
class CurvePanelGrid;
}
} // namespace dva

namespace dva {
namespace ui {
namespace shell {

class AnalysisCompareDialog final : public QDialog
{
    Q_OBJECT
public:
    explicit AnalysisCompareDialog(QWidget *parent = nullptr);
    ~AnalysisCompareDialog() override;

    /// 装载文件并计算首屏。**立即返回**（S1）：解析在 worker、引擎在调度器，
    /// 结果经 `on_file_ready` / `on_overview_ready` 回到 GUI 线程。
    ///
    /// `row` 用 `path / display_name / test_item_index / test_item_name`。
    /// 重复调用 = 换文件重装（旧的 gen 结果会被丢弃）。
    void open_for(const application::FileRow &row, IOfflineWorkflow *workflow);

    /// 复用调用方**已经载入并解析过**的文件（离线页「特征分析与对比」卡）。
    ///
    /// 与 `open_for` 的差别只在「文件从哪来」：这里不再解析第二次，也不会把工作流
    /// 重新绑定到查看态的 Run（查看态 Run 不带试验项目归属，同一页之后开别的算子
    /// 会丢项目上下文）。窗口本体、三页内容、计算与对比路径完全相同。
    void open_loaded(const FileInfo &info, IOfflineWorkflow *workflow);

    /// 两个入口共用的**唯一**显示路径：建/复用实例 → show → raise → 激活。
    /// `instance` 由调用页持有（同一页只建一次），`parent` 决定 Qt 所有权。
    static AnalysisCompareDialog *show_window(AnalysisCompareDialog *&instance, QWidget *parent);

    bool has_file() const { return workflow_ != nullptr && file_info_.ok; }

    /// 当前全部面板数（特征分析 + 对比分析两列 + 取样数据）。测试/探针用。
    int visible_plot_count() const;

    /// 当前选中的通道 id（测试/探针用；-1 = 未选中）。
    int current_channel() const;

    /// 底部状态行文字（测试/探针用：C5 靠它断言失败原因上屏）。
    QString status_text() const;

    /// 忙碌态是否正在显示（测试/探针用：验证"打开过程中有可见反馈"）。
    bool is_busy() const;

    /// 忙碌**遮罩**此刻是否可见（测试/探针用）。
    /// 与 `is_busy()`（阶段=事实）不同，这是"用户眼前那层黑遮罩"的表现：
    /// A23 靠它断言快速重算全程不闪遮罩。
    bool busy_overlay_visible() const;

    /// 忙碌层中央的取消按钮（探针用：A-6 断言它可见且几何居中）。
    QPushButton *busy_cancel_button() const { return busy_cancel_; }

    /// 忙碌层的阶段文案（探针用）。
    QString busy_text() const;

    /// 主区 tab 数 / 各 tab 标题（探针用：离线入口必须开的是同一扇三页窗口）。
    int tab_count() const;
    QString tab_text(int index) const;

protected:
    void resizeEvent(QResizeEvent *event) override;

private:
    /// 忙碌态的三个阶段。`kIdle` = 不显示遮罩。
    ///
    /// 为什么分阶段而不是一个 bool：解析阶段能取消（`StopToken`）、计算阶段取消
    /// 要经 `request_cancel`（可能被后端拒绝），两者文案与后果都不同；一把遮罩
    /// 盖到底等于让用户不知道卡在哪一步。
    enum class Phase {
        kIdle = 0,
        kParsing = 1,
        kComputing = 2,
    };

    void build_ui();
    void build_busy_overlay();
    /// 切阶段并刷新遮罩。`kIdle` 时整层隐藏。
    void set_phase(Phase phase, const QString &text = QString());
    /// 把忙碌遮罩真正亮起来（设置文案按钮、抬 z 序、禁页签）。
    /// `set_phase` 不直接 show：`kComputing` 要先过延迟（见 `busy_delay_timer_`）。
    void show_busy_overlay();
    /// 两个 open_* 入口共用的重置：作废在飞作业、清窗口状态、递增三代序号。
    void reset_jobs();
    /// 文件事实到齐后的统一收尾：日志 → 状态行 → 列表 → 首屏计算。
    /// `reuse` = 复用已解析文件（本次没有解码，`load_ms` 为 0）。
    void adopt_file(const FileInfo &info, qint64 load_ms, bool reuse);
    /// 试验项目上屏：显示名快照，不拿旧索引反推项目名（设计 D-7）。
    void set_project_label();
    /// 状态行里「文件是怎么来的」：复用已载入文件 / 实际解码耗时。
    QString load_note() const;
    void fill_lists();
    /// **发起**首屏计算（异步）。旧名保留：四个信号槽都调它。
    void recompute();
    /// 首屏结果到达：组装四张面板 + 取样 + 状态行 + 日志。
    void render_overview(const ui::shell::OverviewSeries &series);
    void run_compare();
    /// 一列的渲染（对比分析两列共用）。数据由 `request_column` 异步取回。
    void render_column(ui::CurvePanelGrid *target, const SourceSeries &src,
                       const FeatureAnalysisSeries &fa);
    void set_status(const QString &text);
    /// 注册表全集（`visible_features` 为空时的回退——不猜项目子集）。
    std::vector<FeatureInfo> full_feature_list() const;
    void apply_theme_to_grids();

    // ---- 异步回调（都带 gen 守卫：旧 gen 直接丢弃，不改任何 UI）----
    //
    // 用**窗口自己的** gen 而不是作业句柄 token：替身实现（测试）可能在
    // `open_async` 内部同步回调，那时句柄还没赋给成员，用句柄比对会把自己丢掉。
    // gen 在调用前就自增并捕获，同步/异步两种时序都成立。
    void on_file_ready(quint64 gen, const FileInfo &info);
    void on_overview_ready(quint64 gen, const OverviewSeries &series);
    void on_column_ready(quint64 gen, int slot, const SourceSeries &src,
                         const FeatureAnalysisSeries &fa);
    void on_progress(quint64 gen, double ratio);
    void on_cancel_clicked();

    IOfflineWorkflow *workflow_ = nullptr; ///< 不拥有（ShellContext 持有）
    application::FileRow row_{};
    ui::shell::FileInfo file_info_;
    std::vector<int> row_channels_; ///< 列表行 → 通道 id
    std::vector<int> row_features_; ///< 列表行 → FeatureId
    int current_channel_ = -1;
    int current_feature_id_ = 0;

    QListWidget *channel_list_ = nullptr;
    QListWidget *feature_list_ = nullptr;
    QSpinBox *l_spin_ = nullptr;
    QDoubleSpinBox *start_pct_ = nullptr;
    QDoubleSpinBox *stop_pct_ = nullptr;
    QLineEdit *start_index_ = nullptr;
    QLineEdit *stop_index_ = nullptr;
    QLabel *total_points_ = nullptr;
    QRadioButton *channel_mode_ = nullptr;
    QRadioButton *time_mode_ = nullptr;
    QComboBox *cmp_channel_ = nullptr;
    QDoubleSpinBox *cmp_start_pct_ = nullptr;
    QDoubleSpinBox *cmp_stop_pct_ = nullptr;
    QTabWidget *tabs_ = nullptr;
    ui::CurvePanelGrid *feature_grid_ = nullptr; ///< 特征分析 2×2
    ui::CurvePanelGrid *compare_source_ = nullptr; ///< 对比分析·原信号 3×1
    ui::CurvePanelGrid *compare_target_ = nullptr; ///< 对比分析·对比信号 3×1
    ui::CurvePanelGrid *sample_grid_ = nullptr; ///< 取样数据 1×1
    QLabel *info_project_ = nullptr;
    QLabel *info_channels_ = nullptr;
    QLabel *info_sample_rate_ = nullptr;
    QLabel *info_start_time_ = nullptr;
    QLabel *info_store_start_ = nullptr;
    QLabel *info_store_stop_ = nullptr;
    QLabel *status_ = nullptr;
    qint64 status_load_ms_ = 0; ///< 最近一次 load_file 耗时（状态行回显）
    bool reuse_ = false; ///< 本次打开复用了已载入文件（没有解码，不报「解读时间 0 ms」）
    bool suppress_signals_ = false; ///< 填列表/回填参数时挂起联动（DvaPreviewDialog 同款）

    QWidget *busy_overlay_ = nullptr; ///< 覆盖整窗的半透明忙碌层（默认隐藏）
    ElaProgressRing *busy_ring_ = nullptr;
    QLabel *busy_label_ = nullptr;
    /// 取消按钮：**必须在忙碌层中央**（环形进度下方、文案上方）。
    /// 忙碌时用户唯一想找的就是"怎么停下"，藏在状态行右侧等于没有。
    QPushButton *busy_cancel_ = nullptr;
    /// **慢计算才亮遮罩**的延迟定时器。`kComputing` 进入时不 show，先起它；
    /// 超时仍没算完才亮。为什么必须有：结果回调永远异步排队（OfflineWorkflow
    /// 契约 2），旧实现即使 1 ms 算完，遮罩也至少可见一帧——切通道/切特征时
    /// 整窗"闪一下"正是它（2026-11-12 用户上报）。解析阶段不受此延迟管
    /// （`open_for` 直接 show，解析本来就是秒级）。
    QTimer *busy_delay_timer_ = nullptr;

    // ---- 异步作业身份（S1）----
    Phase phase_ = Phase::kIdle;
    /// 当前作业句柄。**只用于 `cancel`**，不用于回调判别（见 `on_file_ready` 的注释）。
    JobHandle current_job_{};
    /// 三代序号：打开 / 首屏计算 / 对比两列。回调只认自己那一代。
    quint64 open_gen_ = 0;
    quint64 compute_gen_ = 0;
    quint64 column_gen_ = 0;
    /// 对比分析两列各自的作业句柄（0 = 没有在飞）。
    JobHandle column_jobs_[2]{};
    /// 还在等的列数（0 = 两列都到齐，状态行可以回 idle）。
    int column_pending_ = 0;
    /// 用户按过取消。用于把"取消后到达的结果"丢弃，并把状态行写成"已取消"。
    bool cancel_requested_ = false;
    /// 解析耗时（状态行"解读时间"）。异步后不能再用局部计时器。
    QElapsedTimer open_timer_;
    /// 一次首屏计算的耗时（状态行"分析时间"）。
    QElapsedTimer compute_timer_;
};

} // namespace shell
} // namespace ui
} // namespace dva
