// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 离线分析窗口：按旧 WinForms 图谱窗口的骨架重制，图仍走 P6 的 PlotSpec/IPlotHost。
//
// ## 窗口骨架（16 个算子共用，见 `AnalysisWindowLayout.h`）
//
//   ┌ 标题 / 说明 ─────────────────────────────────────────────┐
//   │ 试验信息（取样信息 | 时间信息）                            │
//   ├────────┬──────────────────────────────┬──────────────────┤
//   │ 通道   │ 伯德图 | 取样数据             │ 信号处理          │
//   │ 选择   │   （IPlotHost 画的图）        │  当前文件/长度    │
//   │        │   （取样数据页 = 真实源波形）  │                   │
//   │        │                              │  起始/终止        │
//   │        │                              │  <算子参数组>     │
//   ├────────┴──────────────────────────────┴──────────────────┤
//   │ 当前文件        分析时间        解读时间                   │
//   └──────────────────────────────────────────────────────────┘
//
// 与旧窗口一样**没有「运行 / 关闭」按钮**：进入即算，改参数回车重算。
//
// ## 三条纪律
//
// 1. 窗口不重算信号，只调 `IOfflineWorkflow` 与 `build_plot_spec`；第二页的
//    源波形走 `source_series`（与 `AnalysisCompareDialog` 同一份契约）。
// 2. 显示的每个数字都来自解析结果或工作流；缺失显示「—」，不构造假值。
// 3. 换通道 / 改参数**先清图再算**——图必须对应屏幕上当前的通道与参数；
//    取样数据页同理，且分析失败时它仍应显示真实源波形（旧窗体就是先画源数据）。

#pragma once

#include "OfflineWorkflow.h"
#include "OrbitPair.h"

#include "dva/application/Result.h"
#include "dva/ui/CurvePanelGrid.h"
#include "dva/ui/IPlotRenderer.h"
#include "dva/ui/PlotBindingTable.h"
#include "dva/ui/PlotRendererRegistry.h"

#include <QDialog>
#include <QString>
#include <QVector>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

class QLabel;
class QVBoxLayout;
class QHBoxLayout;
class QTabWidget;
class QGroupBox;
class QLineEdit;
class QDoubleSpinBox;
class QComboBox;
class QListWidget;
class QWidget;

namespace dva {
namespace ui {
namespace shell {

class ParamForm;

class DvaPreviewDialog : public QDialog
{
    Q_OBJECT
public:
    explicit DvaPreviewDialog(QWidget *parent = nullptr);
    ~DvaPreviewDialog() override;

    /// 打开分析窗口。`file_info` 只用于展示已解析的真实文件事实。
    void open_for(const QString &title, const QString &desc, const std::string &op_id,
                  IOfflineWorkflow *workflow, const PlotBindingTable *table, double sample_rate_hz,
                  const FileInfo *file_info = nullptr);

    bool run();
    bool has_plot() const;
    /// 当前图上显示的数据来源文字（探针用）。
    QString plot_provenance() const;
    std::uint64_t plot_generation() const;
    int form_field_count() const;
    bool is_busy() const { return busy_; }
    QString last_status() const;

    /// 当前分析用的通道 id（`FileInfo::channels[i].id`，不是列表序号）。
    int current_channel() const { return current_channel_; }

    /// 切换到指定通道并**重新分析**（分析失败时不留上一通道的曲线）。
    /// 返回本次分析是否出图。切换不存在的通道返回 false 且不改当前通道。
    bool select_channel(int channel_id);

    /// 上一次成功绘图**画上去的数据**的指纹（空 = 还没有图）。
    /// 换通道后它必须变，且切回原通道必须回到原值。
    QString plot_fingerprint() const { return plot_fingerprint_; }

    /// 通道列表里的行数（= 真实通道条目数）。
    int channel_row_count() const;

    /// 「运行分析 / 关闭」按钮是否可见。分析窗口**恒为 false**（旧窗口也没有这两个按钮）。
    bool action_buttons_visible() const;

    /// 主图 tab 的标题（应等于布局表里该算子的 `plot_tab`）。
    QString plot_tab_text() const;

    // ---- 「取样数据」页探针 ------------------------------------------------
    //
    // 这一页不是静态占位符：它画 `IOfflineWorkflow::source_series` 返回的
    // 真实源波形。下面几个 getter 让测试能验「跟着通道走 / 失败不留旧曲线」，
    // 而不是只看一眼 tab 是否存在。

    /// 第二页的标题。`display.lttb` 的主图 tab 也叫「取样数据」，为避免两个
    /// 同名 tab，该窗口第二页叫「原始数据（源信号）」。
    QString sample_tab_text() const;
    /// 当前是否画了真实源序列（false 时必须能给出非空空态文案）。
    bool sample_series_ok() const { return sample_series_ok_; }
    /// 画上去的源序列条数（单通道 1 / 双通道 2 / 没有数据 0）。
    int sample_series_count() const { return sample_series_count_; }
    /// 源序列 y 值的指纹（换通道必须变，切回必须回到原值）。
    QString sample_series_fingerprint() const { return sample_series_fingerprint_; }
    /// 源点数（未降采样的真实点数，来自 `SourceSeries::sample_count`）。
    std::uint64_t sample_source_points() const { return sample_source_points_; }
    /// 空态 / 错误文案（成功时为空）。
    QString sample_status() const { return sample_status_; }
    /// 非等间隔通道的横轴说明（空 = 等间隔时间轴）。
    QString sample_axis_note() const { return sample_axis_note_; }
    /// 刷新次数（每次真的向工作流取过源序列才 +1）。测试用它挡住
    /// "窗口复用了上一个算子的旧取样页" 这种假绿。
    int sample_refresh_count() const { return sample_refresh_count_; }

    /// 右栏算子参数组的标题（空 = 该算子没有参数组）。
    QString param_group_title() const;

    /// 某个参数标签的上屏文本（如 "转速（r/min）"）。测试用它验中文标签。
    QString param_label_text(const std::string &name) const;

    /// 某个参数输入框**当前显示的文字**（空 = 没有这个字段）。
    /// 测试用它验"预填进来的默认值用户看得见"，而不只是"内部某个变量等于它"。
    QString param_text(const std::string &name) const;

    /// 填一个参数并**立即重算**（等价于用户填完按回车）。
    /// 返回本次是否出图；参数不存在时返回 false 且不改动。
    bool set_param(const std::string &name, double value);

    /// 双通道窗口（`kOrthogonalXY`）的探针：`which` 为 "x" / "y"，返回下拉框
    /// 当前上屏文字；非双通道窗口返回空串。
    QString pair_text(const std::string &which) const;
    /// 「通道配对」组里的状态行文字（推断来源 / 硬错误原因）。
    QString pair_hint_text() const;
    bool pair_visible() const;
    /// 指定一对通道并**立即重算**（等价于用户在下拉里改选；也用于测试注入
    /// 非法组合验证硬错误）。返回本次是否出图。
    bool set_pair(int x_id, int y_id);

    /// 「速度模式」下拉框的条目数（0 = 该窗口没有模式）。
    int mode_count() const;
    /// 当前选中的模式序号（-1 = 没有下拉框或未初始化）。
    int current_mode() const;
    /// 下拉框当前是否可见（= 该窗口有模式）。
    bool mode_selector_visible() const;
    /// 选一个模式并**立即重算**（等价于用户换下拉项）。
    /// 越界 / 该窗口没有模式时返回 false 且不改动。
    bool set_mode(int index);
    /// 当前实际在跑的算子（模式切换会改它，窗口形状不变）。
    std::string current_op_id() const { return op_id_; }

private:
    void build_ui();
    void clear_plot();
    void set_message(const QString &text, bool error = false);
    /// 按文件事实填 X/Y 下拉并预选默认对；只在 `kOrthogonalXY` 窗口调用。
    void setup_pair_controls(const PairSuggestion &suggestion);
    /// 提交前的硬错误校验（界面层）；不过关时写状态行并返回 false。
    bool pair_ready(QString *why) const;
    /// 刷新配对状态行（合法事实 + 推断来源，或硬错误原因）。
    void refresh_pair_hint();
    bool plot_result(const application::AnalysisResult &result);
    void populate_experiment_info(const FileInfo *info, double sample_rate_hz);
    void populate_channel_list(const FileInfo *info);
    void apply_window_spec(const std::string &op_id);
    void update_range_indices();
    void update_plot_title();
    /// 重画「取样数据」页：向工作流取当前通道（双通道窗口取 X/Y 两路）的
    /// 整通道 min/max 包络。与 `run()` 相互独立——分析失败也照常画源数据。
    void refresh_sample_series();
    /// 通道在界面上的名字（"通道 N · 名称（单位）"），用于取样页脚注。
    QString channel_caption(int channel_id) const;
    /// 参数变了：清图 + 用当前通道重算（等价旧系统 `nud_*.ValueChanged`）。
    void refresh();
    /// 预填参数：文件事实（采样率 / 转速 / 转速采样率）+ 旧窗体里看得见、
    /// 可编辑的初值（目标阶次 / 切面频率 / 分段长度 / 特征编号）。
    /// 必填项不预填就进不了首次计算。`open_for` 与模式切换共用——两条路必须填同样的默认值。
    void fill_param_defaults();
    /// 切换模式：换 `op_id_` → 重建表单 → 重填默认值 → 重算。
    void apply_mode(int index);
    /// 模式提示（采样转速模式下说明转速取自哪个通道）。
    void update_mode_hint();
    /// 转速通道在 `channels_` 里的行号（-1 = 没有）。
    int speed_channel_row() const;
    /// 表单是否填全（能通过形态校验）。不填全时不提交，只提示缺哪一项。
    bool form_ready(QString *why) const;
    /// 当前图上各 series 的 y 值指纹（sha256）。见实现里的注释。
    QString series_fingerprint(const ui::PlotSpec &spec) const;
    /// 当前通道的样本数（没有通道信息时为 0）。
    std::int64_t current_sample_count() const;
    /// 列表选中项 → 通道 id（没有选中项时为 -1）。
    int channel_at_row(int row) const;
    int row_of_channel(int channel_id) const;

    QVBoxLayout *body_ = nullptr;
    QLabel *title_ = nullptr;
    QLabel *desc_ = nullptr;
    QLabel *message_ = nullptr;
    QLabel *footnote_ = nullptr;
    QLabel *project_value_ = nullptr;
    QLabel *channel_count_value_ = nullptr;
    QLabel *sample_rate_value_ = nullptr;
    QLabel *start_time_value_ = nullptr;
    QLabel *storage_start_value_ = nullptr;
    QLabel *storage_stop_value_ = nullptr;
    QLabel *file_value_ = nullptr;
    QLabel *data_length_value_ = nullptr;
    QLabel *analysis_time_value_ = nullptr;
    QLabel *decode_time_value_ = nullptr;
    /// 「取样数据」页顶部的文件/通道/点数事实行。
    QLabel *sample_note_ = nullptr;
    QLabel *plot_title_ = nullptr;
    /// 数据来源（引擎名 + 版本 + 输出路数 + 曲线指纹）。
    /// 图上必须能看出"这张图是谁算的"——否则切了引擎数值变了，用户无法判断。
    QLabel *provenance_ = nullptr;
    QLabel *channel_hint_ = nullptr;
    QLabel *param_hint_ = nullptr;
    QWidget *experiment_info_row_ = nullptr;
    QWidget *channel_panel_ = nullptr;
    QWidget *range_panel_ = nullptr;
    QGroupBox *range_group_ = nullptr;
    QGroupBox *param_group_ = nullptr;
    /// 双通道窗口专用，独立于 `param_group_`（后者在该窗口是隐藏的）。
    QGroupBox *pair_group_ = nullptr;
    QComboBox *x_combo_ = nullptr;
    QComboBox *y_combo_ = nullptr;
    QLabel *pair_hint_ = nullptr;
    /// 「速度模式」行（标签 + 下拉框 + 提示）。窗口没有模式时整行隐藏。
    QWidget *mode_row_ = nullptr;
    QComboBox *mode_combo_ = nullptr;
    QLabel *mode_hint_ = nullptr;
    ParamForm *form_ = nullptr;
    QTabWidget *plot_tabs_ = nullptr;
    QWidget *plot_tab_ = nullptr;
    QWidget *sample_tab_ = nullptr;
    /// 1×1 源波形面板（与「数据分析与对比」窗口取样页同一个 ui 层控件）。
    ui::CurvePanelGrid *sample_grid_ = nullptr;
    QListWidget *channel_list_ = nullptr;
    QDoubleSpinBox *start_percent_ = nullptr;
    QDoubleSpinBox *end_percent_ = nullptr;
    QLineEdit *start_index_edit_ = nullptr;
    QLineEdit *end_index_edit_ = nullptr;
    QWidget *plot_area_ = nullptr;
    PlotRendererRegistry registry_;
    std::unique_ptr<IPlotHost> host_;
    QWidget *host_widget_ = nullptr;

    std::string op_id_;
    /// 窗口形状所依据的算子（方法卡的 `op_id`，**不随模式变化**）。
    /// 标题 / 主图 tab 名 / 参数组标题都查它；`op_id_` 只决定跑哪个算子。
    std::string window_op_id_;
    IOfflineWorkflow *workflow_ = nullptr;
    const PlotBindingTable *table_ = nullptr;
    /// 打开时的文件事实，供模式切换重填（切换会 `rebuild` 表单，默认值会丢）。
    double fs_hz_ = 0.0;
    double rpm_hint_ = 0.0;
    double speed_rate_hz_ = 0.0;
    std::int64_t sample_count_ = 0;
    int channel_count_ = 0;
    QString file_path_;
    QString plot_fingerprint_;
    /// 通道列表里每一项对应的通道 id（与行号一一对应）。
    QVector<int> row_channels_;
    /// 解析器给的通道事实（与 `row_channels_` 同序）。
    std::vector<ChannelInfo> channels_;
    int current_channel_ = 0;
    /// 当前通道有可用样本（否则自动分析必然失败，不该去撞）。
    bool current_channel_ok_ = false;
    /// 该窗口按 `kOrthogonalXY` 跑两路；`pair_x_/pair_y_` 是 `ChannelInfo::id`。
    bool pair_mode_ = false;
    int pair_x_ = -1;
    int pair_y_ = -1;
    /// 程序化改选中项时不触发分析（否则自动选中会跑两次）。
    bool suppress_channel_signal_ = false;
    bool busy_ = false;

    // ---- 「取样数据」页当前状态（探针读的就是这几个字段） ----
    bool sample_series_ok_ = false;
    int sample_series_count_ = 0;
    int sample_refresh_count_ = 0;
    std::uint64_t sample_source_points_ = 0;
    QString sample_series_fingerprint_;
    QString sample_status_;
    QString sample_axis_note_;
};

} // namespace shell
} // namespace ui
} // namespace dva
