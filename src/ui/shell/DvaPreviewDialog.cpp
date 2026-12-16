// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 离线分析窗口的实现。窗口形状由 `AnalysisWindowLayout.h` 的对照表驱动，
// 图仍由 P6 的 PlotSpec / IPlotHost 画——这里不碰 Qwt，也不重算信号。

#include "DvaPreviewDialog.h"

#include "AnalysisWindowLayout.h"
#include "DvaStatusPalette.h"
#include "DvaWidgets.h"
#include "ParamForm.h"
#include "Strings.h"

#include "ElaTheme.h"

#include "dva/api/params.h"
#include "dva/ui/CurvePanelGrid.h"
#include "dva/ui/PlotSpecBuilder.h"
#include "dva/ui/PlotTheme.h"

#include <QCryptographicHash>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QListWidgetItem>
#include <QSizePolicy>
#include <QSplitter>
#include <QStringList>
#include <QTabWidget>
#include <QVBoxLayout>
#include <QWidget>

#include <cstdint>
#include <map>
#include <utility>
#include <vector>

namespace dva {
namespace ui {
namespace shell {
namespace {

QColor theme_color(ElaThemeType::ThemeColor c)
{
    return eTheme->getThemeColor(eTheme->getThemeMode(), c);
}

QLabel *value_label(const QString &text, QWidget *parent)
{
    auto *label = new QLabel(text, parent);
    label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    label->setMinimumWidth(0);
    return label;
}

QGroupBox *info_group(const QString &title, QWidget *parent)
{
    auto *group = new QGroupBox(title, parent);
    group->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    return group;
}

QString detail_text_style()
{
    return QStringLiteral("color: %1; font-size: 11px;")
            .arg(theme_color(ElaThemeType::BasicDetailsText).name());
}

/// 旧 WinForms 离线窗口里**真实参与首算**的参数初值（或旧 `.m` 的兜底实参）。
///
/// 目录里这些都是「必填且无 default」：不预填，`form_ready()` 就拦住首次提交，
/// 窗口永远停在「正在分析…」。旧窗体在 Designer / 字段初始化 / 调用点里本来就带着
/// 这些值，一打开就能出图；这里照抄成**可编辑初值**，用户改完按回车
/// （`editingFinished → refresh()`）即用新值重算。
///
/// 纪律：**不往 `catalog.json` 加 default**（那会把「用户没填」变成「引擎替他填」，
/// 改动算子契约、批次必填校验与金样口径）；也不照抄会让横轴算错的旧演示常量
/// （`fs_speed=100000`、`rpm=1797`），转速类一律取文件事实。
/// 参数名无跨算子冲突；`ParamForm::set_value` 对表单里没有的字段是空操作，
/// 所以一张表可以覆盖全部窗口，模式切换重建表单时也会重新填回同样的初值。
struct LegacyParamSeed
{
    const char *name;
    double value;
};

constexpr LegacyParamSeed kLegacyParamSeeds[] = {
        { "o_target", 5.4 },        // 阶次追踪 CurrentOrder（FormOfflineOrderTrackPlot.cs:44）
        { "select_fs", 161.0 },     // 瀑布图 CurrentOrderFre（FormOfflineWaterPlot.cs:41）
        { "l", 200.0 },             // 特征分析 nud_L.Value（FormOfflineFeature.Designer.cs:786）
        { "feature_id", 1.0 },      // 特征分析 FeatureIndex（FormOfflineFeature.cs:89）
        { "alpha", 2500.0 },        // VMD 调用点写死的带宽约束（FormOfflineVmd.cs:304/312）
        { "k", 2.0 },               // VMD「层数」：旧窗 1.0，引擎要求 ≥2 → 取合法下界，见下
        { "nstd", 0.2 },            // EEMD 首算实参：旧 .m 兜底 0.5/500/2000，见下
        { "nr", 20.0 },             // EEMD 集合次数
        { "max_iter", 200.0 },      // EEMD sifting 上限
        { "se_length", 10.0 },      // 形态学 CurrentMode（FormOfflineInterative.cs:42）
        { "num_iterations", 5.0 },  // 形态学 CurrentOrder（FormOfflineInterative.cs:38）
        { "threshold", 200.0 },     // LTTB：旧窗 nud_Points=10 是百分比，见下
};

// 三处**有意偏离**旧字面值，理由必须写在这里，不藏在代码里：
// 1. VMD `k`：旧 Designer 的 `nud_Level.Value` 与字段 `CurrentLevel` 都是 1.0
//    （`FormOfflineVmd.Designer.cs:509`、`FormOfflineVmd.cs:43`），但 m2c 引擎
//    `read_int(..., "k", 2, 32, ...)`（`analysis.cpp:780`）拒 1。取引擎下界 2，
//    仍是旧控件范围 1..50 内的最小合法上移。
// 2. EEMD `nstd/nr/max_iter`：旧 Designer 没有这三个控件，旧调用点只传 4 个实参
//    （`FormOfflineEemd.cs:303`），由 `eemd_all_imf.m:17-28` 兜底 0.5/500/2000。
//    C++ 侧 `NR` 是**真的循环 500 次 EMD**（`eemd.cpp:142`），4096 点首算会
//    把窗口冻结很久。界面初值改取项目金样口径 0.2/20/200
//    （`tools/mcr_golden.py:93`），用户要复现旧 MATLAB 精度可自行改回 0.5/500/2000。
// 3. LTTB `threshold`：旧 `nud_Points = 10` 是**百分比**
//    （`FormOffineLTTB.Designer.cs:338-354`，`FormOffineLTTB.cs:294` 按 `N*points/100`
//    换算），而 Qt 目录 `threshold` 是**绝对点数**、必须 `3 ≤ threshold < N`
//    （`module_entry.cpp:600/604`）。取项目金样口径 200 点
//    （`tools/mcr_golden.py:90`；离线分析窗口默认 4096 点，约 5% 密度），
//    用户按需要的密度直接改点数即可。

const ChannelInfo *channel_by_id(const std::vector<ChannelInfo> &channels, int id)
{
    for (const ChannelInfo &ch : channels) {
        if (ch.id == id) {
            return &ch;
        }
    }
    return nullptr;
}

/// 把一段 double 序列（长度 + 内容）喂进 sha256。
///
/// 取样数据页的曲线指纹必须按**喂给 CurvePanelGrid 的那份 y** 算，不能用
/// `result_id` / `task_id`（每次运行都变，"换通道指纹变了" 恒真，什么也证明不了）。
void hash_samples(QCryptographicHash &hash, const std::vector<double> &values)
{
    const std::uint64_t n = static_cast<std::uint64_t>(values.size());
    hash.addData(reinterpret_cast<const char *>(&n), sizeof(n));
    if (n > 0) {
        hash.addData(reinterpret_cast<const char *>(values.data()),
                     static_cast<int>(n * sizeof(double)));
    }
}

} // namespace

DvaPreviewDialog::DvaPreviewDialog(QWidget *parent) : QDialog(parent)
{
    setMinimumSize(1080, 700);
    resize(1380, 820);
    setStyleSheet(QStringLiteral("QDialog { background: %1; }")
                          .arg(theme_color(ElaThemeType::DialogBase).name()));

    build_ui();

    for (auto &r : ui::make_builtin_renderers()) {
        registry_.add(std::move(r));
    }
}

DvaPreviewDialog::~DvaPreviewDialog() = default;

// ------------------------------------------------------------------ 建窗口

void DvaPreviewDialog::build_ui()
{
    body_ = new QVBoxLayout(this);
    body_->setContentsMargins(8, 8, 8, 6);
    body_->setSpacing(6);

    title_ = new QLabel(this);
    title_->setStyleSheet(QStringLiteral("font-size: 18px; font-weight: 600; color: %1;")
                                  .arg(theme_color(ElaThemeType::BasicText).name()));
    body_->addWidget(title_);
    desc_ = new QLabel(this);
    desc_->setWordWrap(true);
    desc_->setStyleSheet(QStringLiteral("font-size: 12px; color: %1;")
                                 .arg(theme_color(ElaThemeType::BasicDetailsText).name()));
    body_->addWidget(desc_);

    // ---- 顶部：试验信息（对应 WinForms groupBox1 = groupBox5 取样信息 + groupBox3 时间信息）
    experiment_info_row_ = new QWidget(this);
    auto *info_row = new QHBoxLayout(experiment_info_row_);
    info_row->setContentsMargins(0, 0, 0, 0);
    info_row->setSpacing(8);
    auto *sample_group = info_group(QStringLiteral("取样信息"), this);
    auto *sample_form = new QFormLayout(sample_group);
    sample_form->setContentsMargins(10, 8, 10, 8);
    sample_form->setHorizontalSpacing(14);
    sample_form->setVerticalSpacing(5);
    project_value_ = value_label(QStringLiteral("—"), sample_group);
    channel_count_value_ = value_label(QStringLiteral("—"), sample_group);
    sample_rate_value_ = value_label(QStringLiteral("—"), sample_group);
    sample_form->addRow(QStringLiteral("试验项目："), project_value_);
    sample_form->addRow(QStringLiteral("通道数："), channel_count_value_);
    sample_form->addRow(QStringLiteral("采样速率："), sample_rate_value_);
    info_row->addWidget(sample_group, 1);

    auto *time_group = info_group(QStringLiteral("时间信息"), this);
    auto *time_form = new QFormLayout(time_group);
    time_form->setContentsMargins(10, 8, 10, 8);
    time_form->setHorizontalSpacing(14);
    time_form->setVerticalSpacing(5);
    start_time_value_ = value_label(QStringLiteral("—"), time_group);
    storage_start_value_ = value_label(QStringLiteral("—"), time_group);
    storage_stop_value_ = value_label(QStringLiteral("—"), time_group);
    time_form->addRow(QStringLiteral("试验开始时间："), start_time_value_);
    time_form->addRow(QStringLiteral("存储开始时间："), storage_start_value_);
    time_form->addRow(QStringLiteral("存储停止时间："), storage_stop_value_);
    info_row->addWidget(time_group, 3);
    body_->addWidget(experiment_info_row_);

    // ---- 中间：左通道 / 中央图谱 / 右信号处理（WinForms groupBox2 的三段）
    auto *main_splitter = new QSplitter(Qt::Horizontal, this);
    main_splitter->setChildrenCollapsible(false);

    channel_panel_ = new QWidget(main_splitter);
    auto *channel_panel = channel_panel_;
    auto *channel_layout = new QVBoxLayout(channel_panel);
    channel_layout->setContentsMargins(4, 4, 4, 4);
    channel_layout->addWidget(new QLabel(QStringLiteral("通道选择"), channel_panel));
    channel_list_ = new QListWidget(channel_panel);
    channel_list_->setMinimumWidth(145);
    channel_list_->setMaximumWidth(240);
    channel_layout->addWidget(channel_list_, 1);
    channel_hint_ = new QLabel(QStringLiteral("切换通道会按该通道的数据重新分析。"), channel_panel);
    channel_hint_->setWordWrap(true);
    channel_hint_->setStyleSheet(detail_text_style());
    channel_layout->addWidget(channel_hint_);
    // 点一下就换通道 → 直接重新分析（不是只换选中项留着上一通道的曲线）。
    connect(channel_list_, &QListWidget::currentRowChanged, this, [this](int row) {
        if (suppress_channel_signal_ || row < 0) {
            return;
        }
        const int id = channel_at_row(row);
        if (id >= 0) {
            select_channel(id);
        }
    });
    main_splitter->addWidget(channel_panel);

    auto *center_panel = new QWidget(main_splitter);
    auto *center_layout = new QVBoxLayout(center_panel);
    center_layout->setContentsMargins(0, 0, 0, 0);
    center_layout->setSpacing(4);
    plot_tabs_ = new QTabWidget(center_panel);

    plot_tab_ = new QWidget(plot_tabs_);
    auto *plot_layout = new QVBoxLayout(plot_tab_);
    plot_layout->setContentsMargins(4, 4, 4, 4);
    plot_layout->setSpacing(4);
    plot_title_ = new QLabel(QStringLiteral("图谱"), plot_tab_);
    plot_title_->setAlignment(Qt::AlignCenter);
    plot_title_->setStyleSheet(QStringLiteral("font-size: 15px; font-weight: 600;"));
    plot_layout->addWidget(plot_title_);
    provenance_ = new QLabel(QString(), plot_tab_);
    provenance_->setAlignment(Qt::AlignCenter);
    provenance_->setWordWrap(true);
    provenance_->setStyleSheet(QStringLiteral("font-size: 11px; color: %1;")
                                       .arg(theme_color(ElaThemeType::BasicDetailsText).name()));
    provenance_->setVisible(false);
    plot_layout->addWidget(provenance_);
    plot_area_ = new QWidget(plot_tab_);
    plot_area_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    auto *plot_area_layout = new QVBoxLayout(plot_area_);
    plot_area_layout->setContentsMargins(0, 0, 0, 0);
    auto *plot_placeholder = new QLabel(QStringLiteral("正在分析…"), plot_area_);
    plot_placeholder->setAlignment(Qt::AlignCenter);
    plot_placeholder->setObjectName(QStringLiteral("plotPlaceholder"));
    plot_placeholder->setStyleSheet(
            QStringLiteral("color: %1;").arg(theme_color(ElaThemeType::BasicDetailsText).name()));
    plot_area_layout->addWidget(plot_placeholder);
    plot_layout->addWidget(plot_area_, 1);
    plot_tabs_->addTab(plot_tab_, QStringLiteral("图谱"));

    // ---- 第二页「取样数据」：旧 WinForms 的 groupBox6「原始数据」+ PlotSource
    //
    // 旧窗体在 `GetDataFromLocalFile` 之后、调分析算法**之前**就执行
    // `ShowSourceDataPlot(dewesoftFileDataC, ChannelId)`（如
    // `FormOfflineVmd.cs:206`），所以这一页不依赖分析结果是否成功。
    // DVA 用 `source_series()` 的整通道 min/max 包络（T-VIEW-010 显示采样），
    // 与「数据分析与对比」窗口的取样页同款 `CurvePanelGrid`（1×1）。
    sample_tab_ = new QWidget(plot_tabs_);
    // 测试用：A16 要数「分析结果的 Qwt 图有没有残留」，必须能把这页常驻的
    // 源波形图与结果面板区分开（按 objectName 排除，不是按"看起来像不像"）。
    sample_tab_->setObjectName(QStringLiteral("dvaSampleTab"));
    auto *sample_layout = new QVBoxLayout(sample_tab_);
    sample_layout->setContentsMargins(4, 4, 4, 4);
    sample_layout->setSpacing(4);
    sample_note_ = new QLabel(QString::fromUtf8(str::kNotAvailable), sample_tab_);
    sample_note_->setWordWrap(true);
    sample_note_->setStyleSheet(detail_text_style());
    sample_layout->addWidget(sample_note_);
    sample_grid_ = new ui::CurvePanelGrid(sample_tab_);
    sample_layout->addWidget(sample_grid_, 1);
    sample_grid_->set_theme(shell_plot_theme());
    sample_grid_->set_grid(1, 1);
    ui::CurvePanel blank;
    blank.title = QString::fromUtf8(str::kSampleGroupRaw);
    blank.empty_text = QString::fromUtf8(str::kNoFileSelected);
    sample_grid_->set_panel(0, 0, blank);
    plot_tabs_->addTab(sample_tab_, QString::fromUtf8(str::kSampleTab));
    center_layout->addWidget(plot_tabs_, 1);
    main_splitter->addWidget(center_panel);

    // ---- 右侧：信号处理（WinForms groupBox11 = uCSA + groupBox15 参数组）
    range_panel_ = new QWidget(main_splitter);
    auto *range_panel = range_panel_;
    range_panel->setMinimumWidth(210);
    range_panel->setMaximumWidth(300);
    auto *range_layout = new QVBoxLayout(range_panel);
    range_layout->setContentsMargins(4, 4, 4, 4);
    range_layout->setSpacing(6);

    range_group_ = info_group(QStringLiteral("信号处理"), range_panel);
    auto *range_form = new QFormLayout(range_group_);
    range_form->setContentsMargins(8, 10, 8, 10);
    range_form->setVerticalSpacing(8);
    file_value_ = value_label(QStringLiteral("—"), range_group_);
    file_value_->setWordWrap(true);
    data_length_value_ = value_label(QStringLiteral("—"), range_group_);
    range_form->addRow(QStringLiteral("当前文件："), file_value_);
    range_form->addRow(QStringLiteral("原始数据长度："), data_length_value_);

    start_percent_ = new QDoubleSpinBox(range_group_);
    start_percent_->setRange(0.0, 100.0);
    start_percent_->setDecimals(3);
    start_percent_->setValue(0.0);
    start_percent_->setSuffix(QStringLiteral(" %"));
    end_percent_ = new QDoubleSpinBox(range_group_);
    end_percent_->setRange(0.0, 100.0);
    end_percent_->setDecimals(3);
    end_percent_->setValue(100.0);
    end_percent_->setSuffix(QStringLiteral(" %"));
    // 当前 IOfflineWorkflow 没有样本区间参数；禁用输入，避免控件看似可用却不影响分析。
    start_percent_->setEnabled(false);
    end_percent_->setEnabled(false);
    range_form->addRow(QStringLiteral("起始："), start_percent_);
    range_form->addRow(QStringLiteral("终止："), end_percent_);

    start_index_edit_ = new QLineEdit(QStringLiteral("0"), range_group_);
    start_index_edit_->setReadOnly(true);
    end_index_edit_ = new QLineEdit(QStringLiteral("0"), range_group_);
    end_index_edit_->setReadOnly(true);
    range_form->addRow(QStringLiteral("起始索引："), start_index_edit_);
    range_form->addRow(QStringLiteral("终止索引："), end_index_edit_);
    range_layout->addWidget(range_group_);

    auto *range_note = new QLabel(
            QStringLiteral("样本区间尚未接入工作流；当前仅展示全量数据边界。"), range_panel);
    range_note->setWordWrap(true);
    range_note->setStyleSheet(detail_text_style());
    range_layout->addWidget(range_note);

    // 算子参数组：标题来自布局表（阶次 / 方法参数 / 降采样 …），控件由目录参数生成。
    param_group_ = info_group(QStringLiteral("参数"), range_panel);
    auto *param_layout = new QVBoxLayout(param_group_);
    param_layout->setContentsMargins(8, 8, 8, 8);
    param_layout->setSpacing(4);

    // ---- 「速度模式」行（只有登记过模式的窗口才显示）
    //
    // 旧窗体 `FormOfflineOrderPlot` 的 `cbb_VelMode` 在参数组**最上面**
    // （`Designer.cs:374-376`，`groupBox15` 的 `Controls` 顺序是 VelMode →
    // nud_Order → nud_RPM）。这里保持同一位置：先模式，再算子参数。
    //
    // 为什么不在 `ParamForm` 里做：它换的是**算子**（`jcp` ↔ `jcp_v`），
    // 不是给同一个算子传不同参数。塞进 `ParamForm` 会让"参数能换算子"，
    // 而 `ParamForm` 的契约是"由目录 params[] 生成控件"。
    mode_row_ = new QWidget(param_group_);
    auto *mode_layout = new QHBoxLayout(mode_row_);
    mode_layout->setContentsMargins(0, 0, 0, 0);
    mode_layout->setSpacing(6);
    auto *mode_label = new QLabel(QStringLiteral("速度模式："), mode_row_);
    mode_label->setStyleSheet(QStringLiteral("font-size: 13px; color: %1;")
                                      .arg(theme_color(ElaThemeType::BasicDetailsText).name()));
    mode_combo_ = new QComboBox(mode_row_);
    mode_combo_->setObjectName(QStringLiteral("speedModeCombo"));
    mode_layout->addWidget(mode_label);
    mode_layout->addWidget(mode_combo_, 1);
    mode_row_->setVisible(false); // 由 open_for 按窗口声明决定
    param_layout->addWidget(mode_row_);
    // 提示挂在参数组上而不是模式行上：`order.track` 这类**没有模式**但同样要
    // 转速序列的窗口也要能显示"转速取自哪个通道"。
    mode_hint_ = new QLabel(param_group_);
    mode_hint_->setWordWrap(true);
    mode_hint_->setStyleSheet(detail_text_style());
    mode_hint_->setVisible(false);
    param_layout->addWidget(mode_hint_);
    connect(mode_combo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int index) { apply_mode(index); });

    form_ = new ParamForm(param_group_);
    param_layout->addWidget(form_);
    param_hint_ = new QLabel(QStringLiteral("修改参数后按回车重新计算。"), param_group_);
    param_hint_->setWordWrap(true);
    param_hint_->setStyleSheet(detail_text_style());
    param_layout->addWidget(param_hint_);
    range_layout->addWidget(param_group_);
    // 改参数回车/失焦 → 用当前通道重算（旧系统是 nud_*.ValueChanged）。
    connect(form_, &ParamForm::value_committed, this, [this]() { refresh(); });

    // ---- 双通道窗口（轴心轨迹）：**独立于 `param_group_`**，因为该窗口的
    //      `param_group` 是 nullptr，参数组整体隐藏，配对组不能被一起藏掉。
    pair_group_ = info_group(QStringLiteral("通道配对"), range_panel);
    auto *pair_form = new QFormLayout(pair_group_);
    pair_form->setContentsMargins(8, 10, 8, 10);
    pair_form->setVerticalSpacing(8);
    x_combo_ = new QComboBox(pair_group_);
    y_combo_ = new QComboBox(pair_group_);
    pair_form->addRow(QStringLiteral("X 水平："), x_combo_);
    pair_form->addRow(QStringLiteral("Y 垂直："), y_combo_);
    pair_hint_ = new QLabel(pair_group_);
    pair_hint_->setWordWrap(true);
    pair_hint_->setStyleSheet(detail_text_style());
    pair_form->addRow(pair_hint_);
    pair_group_->setVisible(false);
    range_layout->addWidget(pair_group_);
    // 两个下拉只列合法候选；改选走与"改参数回车"同一条清图重算路径。
    for (QComboBox *combo : { x_combo_, y_combo_ }) {
        connect(combo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
            if (!pair_mode_ || x_combo_ == nullptr || y_combo_ == nullptr) {
                return;
            }
            pair_x_ = x_combo_->currentData().toInt();
            pair_y_ = y_combo_->currentData().toInt();
            refresh();
        });
    }

    range_layout->addStretch(1);
    main_splitter->addWidget(range_panel);
    main_splitter->setStretchFactor(0, 0);
    main_splitter->setStretchFactor(1, 1);
    main_splitter->setStretchFactor(2, 0);
    main_splitter->setSizes(QList<int>() << 175 << 900 << 275);
    body_->addWidget(main_splitter, 1);

    // ---- 提示行 + 底部状态栏（WinForms statusStrip1）
    message_ = new QLabel(this);
    message_->setWordWrap(true);
    message_->setStyleSheet(QStringLiteral("font-size: 12px; color: %1;")
                                    .arg(theme_color(ElaThemeType::BasicDetailsText).name()));
    body_->addWidget(message_);

    auto *status_row = new QHBoxLayout();
    status_row->setContentsMargins(2, 0, 2, 0);
    auto *status_file = new QLabel(QStringLiteral("当前文件：—"), this);
    status_file->setObjectName(QStringLiteral("statusFileLabel"));
    analysis_time_value_ = value_label(QStringLiteral("分析时间：—"), this);
    decode_time_value_ = value_label(QStringLiteral("解读时间：—"), this);
    status_row->addWidget(status_file, 1);
    status_row->addWidget(analysis_time_value_);
    status_row->addWidget(decode_time_value_);
    body_->addLayout(status_row);

    footnote_ = new QLabel(QString::fromUtf8(str::kPreviewSessionOnly), this);
    footnote_->setVisible(false);
    body_->addWidget(footnote_);

    // Ela 主题切换 → 取样数据页的 Qwt 图面跟着换肤（与「数据分析与对比」
    // 窗口 `apply_theme_to_grids()` 同一通路；`set_theme` 会重画已有格子）。
    connect(eTheme, &ElaTheme::themeModeChanged, this, [this](ElaThemeType::ThemeMode) {
        if (sample_grid_ != nullptr) {
            sample_grid_->set_theme(shell_plot_theme());
        }
    });
}

/// 按对照表把窗口调成该算子的样子。表里没有的算子保持通用外观。
void DvaPreviewDialog::apply_window_spec(const std::string &op_id)
{
    const AnalysisWindowSpec *spec = find_window_spec(op_id);

    // `display.lttb` 的**主图** tab 逐字取自旧窗体：就叫「取样数据」
    // （`FormOffineLTTB.Designer.cs:256`，那一页里 groupBox6「原始数据」+
    // groupBox7「LTTB 降采样」是页内两块）。第二页再叫同名会分不清哪页是哪页，
    // 所以这一张卡的第二页如实改叫「原始数据（源信号）」——只有名字变，内容不变。
    const bool duplicate_tab_name =
            spec != nullptr && std::string(spec->plot_tab) == str::kSampleTab;
    plot_tabs_->setTabText(1, duplicate_tab_name ? QString::fromUtf8(str::kSampleTabLttb)
                                                 : QString::fromUtf8(str::kSampleTab));

    pair_mode_ = spec != nullptr && spec->input_policy == WindowInputPolicy::kOrthogonalXY;
    pair_group_->setVisible(pair_mode_);
    if (pair_mode_) {
        // 两路输入由右栏配对组决定：左侧单选列表不参与，也不能看起来能改。
        channel_list_->setEnabled(false);
        channel_hint_->setText(
                QStringLiteral("该窗口需要两路输入，请在右栏「通道配对」中选择。"));
    }
    if (spec == nullptr) {
        setWindowTitle(title_->text());
        plot_tabs_->setTabText(0, QStringLiteral("分析结果"));
        plot_title_->setText(QStringLiteral("分析结果"));
        param_group_->setVisible(false);
        return;
    }
    setWindowTitle(QString::fromUtf8(spec->window_title));
    plot_tabs_->setTabText(0, QString::fromUtf8(spec->plot_tab));

    const bool has_params = spec->param_group != nullptr && form_->field_count() > 0;
    param_group_->setTitle(spec->param_group != nullptr ? QString::fromUtf8(spec->param_group)
                                                        : QStringLiteral("参数"));
    param_group_->setVisible(has_params);
    param_hint_->setText(has_params ? QStringLiteral("修改参数后按回车重新计算。")
                                    : QStringLiteral("该算子没有可调参数。"));
    update_plot_title();
}

// ------------------------------------------------------------------ 事实填充

void DvaPreviewDialog::populate_experiment_info(const FileInfo *info, double sample_rate_hz)
{
    project_value_->setText(info != nullptr && !info->display_name.isEmpty() ? info->display_name
                                                                             : QStringLiteral("—"));
    channel_count_ = info != nullptr ? info->channel_count : 0;
    sample_count_ = info != nullptr ? info->sample_count : 0;
    file_path_ = info != nullptr ? info->path : QString();
    channel_count_value_->setText(channel_count_ > 0 ? QString::number(channel_count_)
                                                     : QStringLiteral("—"));
    const double fs =
            sample_rate_hz > 0.0 ? sample_rate_hz : (info != nullptr ? info->sample_rate_hz : 0.0);
    sample_rate_value_->setText(fs > 0.0 ? QStringLiteral("%1 Hz").arg(fs, 0, 'f', 3)
                                         : QStringLiteral("—"));
    // 当前 FileInfo 没有时间戳字段，明确显示缺失，不推算试验时间。
    start_time_value_->setText(QStringLiteral("—"));
    storage_start_value_->setText(QStringLiteral("—"));
    storage_stop_value_->setText(QStringLiteral("—"));
    file_value_->setText(info != nullptr && !info->display_name.isEmpty() ? info->display_name
                                                                          : QStringLiteral("—"));
    update_range_indices();
    auto *status_file = findChild<QLabel *>(QStringLiteral("statusFileLabel"));
    if (status_file != nullptr) {
        status_file->setText(QStringLiteral("当前文件：%1")
                                     .arg(info != nullptr && !info->path.isEmpty()
                                                  ? info->path
                                                  : QStringLiteral("—")));
    }
}

void DvaPreviewDialog::populate_channel_list(const FileInfo *info)
{
    suppress_channel_signal_ = true;
    channel_list_->clear();
    row_channels_.clear();
    channels_.clear();
    current_channel_ = 0;

    const std::size_t count = info != nullptr ? info->channels.size() : 0;
    if (info != nullptr) {
        channels_ = info->channels;
    }
    for (std::size_t i = 0; i < count; ++i) {
        const ChannelInfo &ch = info->channels[i];
        // 列表里的"通道 N"是**序号**（1 基，跟旧界面一致）；提交分析用的是 ch.id。
        QString text = QStringLiteral("通道 %1").arg(static_cast<int>(i) + 1);
        if (!ch.name.isEmpty()) {
            text += QStringLiteral(" · %1").arg(ch.name);
        }
        if (!ch.unit.isEmpty()) {
            text += QStringLiteral("（%1）").arg(ch.unit);
        }
        auto *item = new QListWidgetItem(text, channel_list_);
        item->setData(Qt::UserRole, ch.id);
        item->setToolTip(QStringLiteral("通道 id = %1 · %2 点")
                                 .arg(ch.id)
                                 .arg(static_cast<qlonglong>(ch.sample_count)));
        if (!ch.analysable) {
            // 没有样本的通道留在列表里（不静默隐藏），但点不动——
            // 让它可选再报错，等于把"数据缺失"说成"分析失败"。
            item->setFlags(item->flags() & ~Qt::ItemIsEnabled);
            item->setText(text + QStringLiteral(" · 无可用样本"));
        }
        row_channels_.push_back(ch.id);
    }

    // 自动选中第一个**可分析**的通道（旧界面的默认通道就是第一个）。
    int default_row = -1;
    for (std::size_t i = 0; i < count; ++i) {
        if (info->channels[i].analysable) {
            default_row = static_cast<int>(i);
            break;
        }
    }
    if (default_row < 0 && count > 0) {
        default_row = 0;
    }
    current_channel_ok_ = false;
    if (default_row >= 0) {
        channel_list_->setCurrentRow(default_row);
        current_channel_ = row_channels_[default_row];
        current_channel_ok_ = info->channels[static_cast<std::size_t>(default_row)].analysable;
    }
    suppress_channel_signal_ = false;

    // 只有能真的换通道时列表才可用；一个通道的文件不必给可点的列表。
    const bool can_switch = count > 1 && workflow_ != nullptr;
    channel_list_->setEnabled(can_switch);
    if (channel_hint_ != nullptr) {
        channel_hint_->setText(count > 1 ? QStringLiteral("切换通道会按该通道的数据重新分析。")
                                         : QStringLiteral("本次数据集只有 %1 个通道，无需切换。")
                                                   .arg(static_cast<int>(count)));
    }
    // 右侧「原始数据长度 / 终止索引」跟着当前通道走。
    update_range_indices();
}

// ------------------------------------------------------------------ 小工具

int DvaPreviewDialog::channel_at_row(int row) const
{
    if (row < 0 || row >= row_channels_.size()) {
        return -1;
    }
    return row_channels_.at(row);
}

int DvaPreviewDialog::row_of_channel(int channel_id) const
{
    for (int i = 0; i < row_channels_.size(); ++i) {
        if (row_channels_.at(i) == channel_id) {
            return i;
        }
    }
    return -1;
}

std::int64_t DvaPreviewDialog::current_sample_count() const
{
    const int row = row_of_channel(current_channel_);
    if (row >= 0 && static_cast<std::size_t>(row) < channels_.size()) {
        return channels_[static_cast<std::size_t>(row)].sample_count;
    }
    return sample_count_;
}

QString DvaPreviewDialog::series_fingerprint(const ui::PlotSpec &spec) const
{
    // 画上去的那几组 y 的 sha256。**不能用 spec_digest 代替**：digest 含
    // `result_id` / `task_id`，每次运行都变——"换通道 → digest 变" 恒真，
    // 什么也证明不了。也不能用 `trace.input_fingerprint`：当前装配里它是
    // 常量 "nohash"（内容级哈希留给 P5-S2）。只有曲线数据本身能回答
    // "这张图是不是这个通道算出来的"。
    QCryptographicHash hash(QCryptographicHash::Sha256);
    for (const domain::SeriesData &s : spec.payload.series) {
        if (s.y == nullptr || s.count == 0) {
            continue;
        }
        const std::uint64_t n = static_cast<std::uint64_t>(s.count);
        hash.addData(reinterpret_cast<const char *>(&n), sizeof(n));
        hash.addData(reinterpret_cast<const char *>(s.y),
                     static_cast<int>(s.count * sizeof(double)));
    }
    return QString::fromLatin1(hash.result().toHex());
}

void DvaPreviewDialog::update_plot_title()
{
    const int row = row_of_channel(current_channel_);
    QString suffix;
    if (row >= 0) {
        suffix = QStringLiteral(" · 通道 %1").arg(row + 1);
    }
    const AnalysisWindowSpec *spec = find_window_spec(window_op_id_);
    const QString base =
            spec != nullptr ? QString::fromUtf8(spec->plot_tab) : QStringLiteral("分析结果");
    plot_title_->setText(base + suffix);
}

void DvaPreviewDialog::update_range_indices()
{
    // 当前区间输入禁用，始终表示全量数据；索引采用 [0, sample_count)。
    // 长度跟着**当前通道**走：转速通道（列表里的"通道 4"）只有 1,567 点，
    // 沿用振动通道的长度是错的。
    const std::int64_t count = current_sample_count();
    start_index_edit_->setText(QStringLiteral("0"));
    end_index_edit_->setText(count > 0 ? QString::number(static_cast<qlonglong>(count))
                                       : QStringLiteral("—"));
    data_length_value_->setText(count > 0 ? QString::number(static_cast<qlonglong>(count))
                                          : QStringLiteral("—"));
}

// ------------------------------------------------------------------ 取样数据页

QString DvaPreviewDialog::channel_caption(int channel_id) const
{
    const int row = row_of_channel(channel_id);
    if (row < 0) {
        return QStringLiteral("通道 id=%1").arg(channel_id);
    }
    const ChannelInfo &ch = channels_[static_cast<std::size_t>(row)];
    QString text = QStringLiteral("通道 %1").arg(row + 1);
    if (!ch.name.isEmpty()) {
        text += QStringLiteral(" · %1").arg(ch.name);
    }
    if (!ch.unit.isEmpty()) {
        text += QStringLiteral("（%1）").arg(ch.unit);
    }
    return text;
}

void DvaPreviewDialog::refresh_sample_series()
{
    ++sample_refresh_count_;
    // 先把上次的状态清干净：失败时绝不能留着上一通道的曲线，也不能留着
    // 上一次成功的指纹——那会让人以为"这个通道的取样数据就是这个样子"。
    sample_series_ok_ = false;
    sample_series_count_ = 0;
    sample_source_points_ = 0;
    sample_series_fingerprint_.clear();
    sample_status_.clear();
    sample_axis_note_.clear();

    if (sample_grid_ == nullptr || sample_note_ == nullptr) {
        return;
    }

    ui::CurvePanel panel;
    panel.title = QString::fromUtf8(str::kSampleGroupRaw);
    panel.x_label = QString::fromUtf8(str::kSampleAxisTime);

    // 双通道窗口（轴心轨迹）画 X/Y 两路，单通道窗口画当前通道。
    const std::vector<int> ids = pair_mode_ ? std::vector<int>{ pair_x_, pair_y_ }
                                            : std::vector<int>{ current_channel_ };
    QStringList captions;
    QStringList axis_notes;
    QCryptographicHash hash(QCryptographicHash::Sha256);
    std::uint64_t source_points = 0;
    std::size_t display_points = 0;
    QString unit;

    if (workflow_ == nullptr) {
        sample_status_ = QString::fromUtf8(str::kServiceNotAssembled);
    } else if (pair_mode_ && (pair_x_ < 0 || pair_y_ < 0)) {
        sample_status_ = QString::fromUtf8(str::kSampleEmptyNoPair);
    } else {
        for (int id : ids) {
            const SourceSeries src = workflow_->source_series(id, kSourcePreviewPoints);
            if (!src.ok) {
                sample_status_ = src.error.isEmpty()
                        ? QString::fromUtf8(str::kSampleEmptyNoSeries)
                        : src.error;
                break;
            }
            // `CurvePanelGrid` 按 x.size() 取 raw samples 并同时遍历 y，
            // 长度不齐会越界读——这种数据必须当作"没有可展示序列"处理。
            if (src.x_s.empty() || src.x_s.size() != src.y.size()) {
                sample_status_ = QString::fromUtf8(str::kSampleEmptyShape);
                break;
            }
            ui::CurveSeries series;
            series.x = src.x_s;
            series.y = src.y;
            panel.series.push_back(std::move(series));
            captions << channel_caption(id);
            if (!src.axis_note.isEmpty()) {
                axis_notes << src.axis_note;
            }
            const std::uint64_t id_tag = static_cast<std::uint64_t>(id);
            hash.addData(reinterpret_cast<const char *>(&id_tag), sizeof(id_tag));
            hash_samples(hash, src.y);
            source_points += src.sample_count;
            display_points += src.y.size();
            const int row = row_of_channel(id);
            if (row >= 0 && unit.isEmpty()) {
                unit = channels_[static_cast<std::size_t>(row)].unit;
            }
        }
    }

    // 有一路失败就整页降级：只画 X 不画 Y 会让人以为 Y 没有数据。
    if (!sample_status_.isEmpty()) {
        panel.series.clear();
        panel.empty_text = sample_status_;
    } else if (panel.series.empty()) {
        sample_status_ = QString::fromUtf8(str::kSampleEmptyNoChannel);
        panel.empty_text = sample_status_;
    }

    if (sample_status_.isEmpty()) {
        sample_series_ok_ = true;
        sample_series_count_ = static_cast<int>(panel.series.size());
        sample_source_points_ = source_points;
        sample_series_fingerprint_ = QString::fromLatin1(hash.result().toHex());
        sample_axis_note_ = axis_notes.join(QStringLiteral("；"));

        panel.title = QStringLiteral("%1（源 %2 点 · 显示 %3 点）")
                              .arg(QString::fromUtf8(str::kSampleGroupRaw))
                              .arg(static_cast<qlonglong>(source_points))
                              .arg(static_cast<qlonglong>(display_points));
        // 非等间隔通道（如异步转速）没有时间轴，`source_series` 给的是点号。
        // 轴标必须跟着走，否则"点号"会被读成秒。
        panel.x_label = sample_axis_note_.isEmpty()
                ? QString::fromUtf8(str::kSampleAxisTime)
                : QString::fromUtf8(str::kSampleAxisIndex);
        panel.y_label = unit.isEmpty() ? QStringLiteral("值") : QStringLiteral("值 %1").arg(unit);

        const QString file = file_path_.isEmpty()
                ? QString::fromUtf8(str::kNotAvailable)
                : QFileInfo(file_path_).fileName();
        QString note = QStringLiteral("当前文件：%1 · %2 · 源 %3 点 · 显示 %4 点（min/max 桶）")
                               .arg(file, captions.join(QStringLiteral(" / ")))
                               .arg(static_cast<qlonglong>(source_points))
                               .arg(static_cast<qlonglong>(display_points));
        if (!sample_axis_note_.isEmpty()) {
            note += QStringLiteral(" · %1").arg(sample_axis_note_);
        }
        sample_note_->setText(note);
    } else {
        sample_note_->setText(QString::fromUtf8(str::kSampleUnavailable) + sample_status_);
    }
    sample_grid_->set_panel(0, 0, panel);
}

QString DvaPreviewDialog::plot_tab_text() const
{
    return plot_tabs_ != nullptr ? plot_tabs_->tabText(0) : QString();
}

QString DvaPreviewDialog::sample_tab_text() const
{
    return plot_tabs_ != nullptr ? plot_tabs_->tabText(1) : QString();
}

QString DvaPreviewDialog::param_group_title() const
{
    return param_group_ != nullptr && !param_group_->isHidden() ? param_group_->title() : QString();
}

QString DvaPreviewDialog::param_label_text(const std::string &name) const
{
    return form_ != nullptr ? form_->field_label(name) : QString();
}

QString DvaPreviewDialog::param_text(const std::string &name) const
{
    return form_ != nullptr ? form_->field_text(name) : QString();
}

bool DvaPreviewDialog::set_param(const std::string &name, double value)
{
    if (form_ == nullptr || form_->field_label(name).isEmpty()) {
        return false;
    }
    form_->set_value(name, value);
    // 走和"用户回车"同一条路：清图 + 重算。直接调 run() 会让旧图留着。
    refresh();
    return has_plot();
}

QString DvaPreviewDialog::pair_text(const std::string &which) const
{
    if (!pair_mode_) {
        return QString();
    }
    QComboBox *combo = which == "x" ? x_combo_ : (which == "y" ? y_combo_ : nullptr);
    return combo != nullptr ? combo->currentText() : QString();
}

QString DvaPreviewDialog::pair_hint_text() const
{
    return pair_hint_ != nullptr ? pair_hint_->text() : QString();
}

bool DvaPreviewDialog::pair_visible() const
{
    return pair_mode_;
}

bool DvaPreviewDialog::set_pair(int x_id, int y_id)
{
    if (!pair_mode_ || x_combo_ == nullptr || y_combo_ == nullptr) {
        return false;
    }
    // 测试探针可注入非法组合（模拟"手动指定"）：候选里没有的通道临时加进下拉，
    // 保证"界面上看得见的"和"提交给引擎的"是同一对，不是两个状态。
    const auto select = [this](QComboBox *combo, int id) {
        int index = combo->findData(id);
        if (index < 0) {
            const ChannelInfo *ch = channel_by_id(channels_, id);
            if (ch == nullptr) {
                return;
            }
            combo->addItem(channel_option_text(*ch), id);
            index = combo->count() - 1;
        }
        combo->setCurrentIndex(index);
    };
    {
        const QSignalBlocker block_x(x_combo_);
        const QSignalBlocker block_y(y_combo_);
        select(x_combo_, x_id);
        select(y_combo_, y_id);
    }
    pair_x_ = x_id;
    pair_y_ = y_id;
    refresh();
    return has_plot();
}

// ------------------------------------------------------------------ 打开 / 运行

void DvaPreviewDialog::open_for(const QString &title, const QString &desc, const std::string &op_id,
                                IOfflineWorkflow *workflow, const PlotBindingTable *table,
                                double sample_rate_hz, const FileInfo *file_info)
{
    clear_plot();
    // 窗口形状由**卡片的**算子决定，模式只换实际运行的算子（见 `apply_mode`）。
    window_op_id_ = op_id;
    op_id_ = op_id;
    workflow_ = workflow;
    table_ = table;
    title_->setText(title);
    desc_->setText(desc);

    // 文件事实留存一份：模式切换会 `rebuild` 表单，默认值必须能重新填回去。
    fs_hz_ = sample_rate_hz > 0.0 ? sample_rate_hz
                                  : (file_info != nullptr ? file_info->sample_rate_hz : 0.0);
    rpm_hint_ = file_info != nullptr ? file_info->rpm_hint : 0.0;
    speed_rate_hz_ = file_info != nullptr ? file_info->speed_rate_hz : 0.0;

    if (workflow_ != nullptr) {
        std::vector<ParamSpec> specs = workflow_->params_of(op_id);
        // 中文标签属界面层（§5.4 文案集中）：目录只给参数名，这里补上屏文案。
        for (ParamSpec &s : specs) {
            s.label = param_label(op_id, s.name);
            s.unit = param_unit(op_id, s.name);
        }
        form_->rebuild(specs);
        fill_param_defaults();
    } else {
        form_->rebuild({});
    }

    // 模式下拉框：条目来自布局表的模式表，默认选第 0 项（旧窗 `Load` 里
    // `cbb_VelMode.SelectedIndex = 0`，`FormOfflineOrderPlot.cs:86`）。
    int mode_total = 0;
    const WindowMode *modes = window_modes(window_op_id_, &mode_total);
    {
        const QSignalBlocker blocker(mode_combo_);
        mode_combo_->clear();
        for (int i = 0; i < mode_total; ++i) {
            mode_combo_->addItem(QString::fromUtf8(modes[i].label));
        }
        int current = 0;
        for (int i = 0; i < mode_total; ++i) {
            if (op_id_ == modes[i].op_id) {
                current = i;
            }
        }
        mode_combo_->setCurrentIndex(current);
    }
    mode_row_->setVisible(mode_total > 0);

    populate_experiment_info(file_info, sample_rate_hz);
    populate_channel_list(file_info);
    apply_window_spec(window_op_id_);
    if (pair_mode_) {
        // 按文件事实预选 X/Y 对（方向来自通道名推断，状态行如实标注）。
        setup_pair_controls(suggest_orbit_pair(channels_));
    }
    update_plot_title();
    update_mode_hint();
    // 取样数据页**不进下面这些提前 return**：参数没填全、配对没推断出来、
    // 引擎如实拒算时，旧窗体照样已经把源波形画出来了。它只依赖工作流拿到样本。
    refresh_sample_series();
    set_message(QString());

    // 旧窗口没有"运行"按钮：进入即算。表单/通道对不齐时只提示缺哪一项，不提交。
    if (workflow_ == nullptr || (!pair_mode_ && !current_channel_ok_)) {
        return;
    }
    QString why;
    if (pair_mode_ && !pair_ready(&why)) {
        refresh_pair_hint();
        set_message(why, true);
        return;
    }
    if (!form_ready(&why)) {
        set_message(QStringLiteral("请填写参数后按回车计算：%1").arg(why));
        return;
    }
    refresh_pair_hint();
    run();
}

/// 按文件事实预填参数。`open_for` 与 `apply_mode` 共用——两条路必须填同样的默认值，
/// 否则"切回定转速"之后 `rpm` 会变成空框，用户会以为数据丢了。
void DvaPreviewDialog::fill_param_defaults()
{
    if (workflow_ == nullptr || form_ == nullptr) {
        return;
    }
    // 采样率来自文件事实，不是猜的。
    if (fs_hz_ > 0.0) {
        form_->set_value("fs", fs_hz_);
    }
    // 阶次类算子的 `rpm` 预填成**转速通道的均值**——这是文件里的事实。
    // 没有转速通道时不填，让用户自己给，不猜 1797 之类的旧演示值。
    if (rpm_hint_ > 0.0) {
        form_->set_value("rpm", rpm_hint_);
    }
    // `fs_speed`（转速采样率）：**只填文件里的事实，拿不到就留空**。
    //
    // 旧系统四个阶次窗口各有一份写死的 `double fs_speed = 100000`
    // （`FormOfflineOrderTrackPlot.cs:307`、`FormOfflineOrderPlot.cs:280`、
    // `FormOfflineOrderVelPlot .cs:299`、`FormOfflineFreVelPlot.cs:302`），
    // 那是跑演示数据留下的常量。本数据集转速通道是异步的，真实速率约 5.2 Hz
    // ——照抄 100000 会让角度重采样的时间轴错 1.9 万倍，图上"看着像"但横轴全错。
    // 所以这里**不回退**：拿不到就留空，由 `form_ready` 如实提示
    // "转速采样率 不能为空"，用户按自己的采集设置填。
    // 对没有 `fs_speed` 字段的算子 `set_value` 是空操作。
    if (speed_rate_hz_ > 0.0) {
        form_->set_value("fs_speed", speed_rate_hz_);
    }

    // 旧窗首算实参 / 文件事实之外的静态初值，出处与三处偏离都写在
    // `kLegacyParamSeeds` 上方。只填界面层，`catalog.json` 不动。
    for (const LegacyParamSeed &seed : kLegacyParamSeeds) {
        form_->set_value(seed.name, seed.value);
    }
}

// ------------------------------------------------------------------ 通道配对

void DvaPreviewDialog::setup_pair_controls(const PairSuggestion &suggestion)
{
    if (x_combo_ == nullptr || y_combo_ == nullptr) {
        return;
    }
    const QSignalBlocker block_x(x_combo_);
    const QSignalBlocker block_y(y_combo_);
    x_combo_->clear();
    y_combo_->clear();
    pair_x_ = -1;
    pair_y_ = -1;

    // C 级：推不出合法对就**不预选、不出图**，如实说明原因。绝不静默拿
    // 前两个振动通道凑数——那会让"能出图"掩盖"方向根本没识别出来"。
    if (suggestion.confidence == PairConfidence::kNone) {
        pair_hint_->setText(suggestion.note);
        return;
    }

    // 下拉里只放合法候选：错误组合在主路径上不可达，而不是等提交再报错。
    for (int id : orbit_x_candidates(channels_)) {
        const ChannelInfo *ch = channel_by_id(channels_, id);
        if (ch != nullptr) {
            x_combo_->addItem(channel_option_text(*ch), id);
        }
    }
    int x_index = suggestion.x_id >= 0 ? x_combo_->findData(suggestion.x_id) : -1;
    if (x_index < 0 && x_combo_->count() > 0) {
        x_index = 0;
    }
    if (x_index >= 0) {
        x_combo_->setCurrentIndex(x_index);
        pair_x_ = x_combo_->currentData().toInt();
    }

    for (int id : orbit_y_candidates(channels_, pair_x_)) {
        const ChannelInfo *ch = channel_by_id(channels_, id);
        if (ch != nullptr) {
            y_combo_->addItem(channel_option_text(*ch), id);
        }
    }
    int y_index = suggestion.y_id >= 0 ? y_combo_->findData(suggestion.y_id) : -1;
    if (y_index < 0 && y_combo_->count() > 0) {
        y_index = 0;
    }
    if (y_index >= 0) {
        y_combo_->setCurrentIndex(y_index);
        pair_y_ = y_combo_->currentData().toInt();
    }
}

bool DvaPreviewDialog::pair_ready(QString *why) const
{
    if (!pair_mode_) {
        return true;
    }
    if (pair_x_ < 0 || pair_y_ < 0) {
        if (why != nullptr) {
            *why = suggest_orbit_pair(channels_).note;
        }
        return false;
    }
    const PairVerdict verdict = evaluate_orbit_pair(channels_, pair_x_, pair_y_);
    if (!verdict.ok) {
        if (why != nullptr) {
            *why = verdict.message_zh;
        }
        return false;
    }
    return true;
}

void DvaPreviewDialog::refresh_pair_hint()
{
    if (!pair_mode_ || pair_hint_ == nullptr) {
        return;
    }
    if (pair_x_ < 0 || pair_y_ < 0) {
        pair_hint_->setText(suggest_orbit_pair(channels_).note);
        return;
    }
    const PairVerdict verdict = evaluate_orbit_pair(channels_, pair_x_, pair_y_);
    if (!verdict.ok) {
        pair_hint_->setText(verdict.message_zh);
        return;
    }
    const ChannelInfo *x = channel_by_id(channels_, pair_x_);
    const ChannelInfo *y = channel_by_id(channels_, pair_y_);
    if (x == nullptr || y == nullptr) {
        return;
    }
    QString text = QStringLiteral("已配对：X「%1」/ Y「%2」· 同为 %3 · %4 Hz · 各 %5 点。")
                           .arg(x->name, y->name,
                                x->unit.isEmpty() ? QStringLiteral("无量纲") : x->unit)
                           .arg(x->sample_rate_hz)
                           .arg(static_cast<qlonglong>(x->sample_count));
    const PairSuggestion suggested = suggest_orbit_pair(channels_);
    if (suggested.confidence == PairConfidence::kInferred && suggested.x_id == pair_x_
        && suggested.y_id == pair_y_) {
        text += QStringLiteral("\n%1").arg(suggested.note);
    } else {
        text += QStringLiteral("\n当前为手动指定的通道对，已通过硬校验；方向语义请自行确认。");
    }
    pair_hint_->setText(text);
}

int DvaPreviewDialog::speed_channel_row() const
{
    for (int i = 0; i < channels_.size(); ++i) {
        const ChannelInfo &ci = channels_.at(static_cast<std::size_t>(i));
        // 与 `OfflineWorkflow::find_speed_channel()` 同一条判据：单位 rpm + 有样本。
        if (ci.analysable && ci.unit.compare(QStringLiteral("rpm"), Qt::CaseInsensitive) == 0) {
            return i;
        }
    }
    return -1;
}

void DvaPreviewDialog::update_mode_hint()
{
    if (mode_hint_ == nullptr) {
        return;
    }
    // 只有"要转速序列"的算子才需要这行说明（表单里有 `fs_speed` 即属此类）。
    if (form_ == nullptr || form_->field_label("fs_speed").isEmpty()) {
        mode_hint_->clear();
        mode_hint_->setVisible(false);
        return;
    }
    const int row = speed_channel_row();
    if (row < 0) {
        mode_hint_->setText(QStringLiteral("本数据集没有转速通道（单位 rpm），该模式无法分析。"));
    } else {
        const ChannelInfo &ci = channels_.at(static_cast<std::size_t>(row));
        const QString name = ci.name.isEmpty() ? QString() : QStringLiteral(" · %1").arg(ci.name);
        // 旧窗要求用户手动选第 2 路当转速；dva 按单位自动认定，但必须**说出来**，
        // 否则用户无从判断"它到底用了哪一路"。
        mode_hint_->setText(QStringLiteral("转速取自通道 %1%2。").arg(row + 1).arg(name));
    }
    mode_hint_->setVisible(true);
}

void DvaPreviewDialog::apply_mode(int index)
{
    int total = 0;
    const WindowMode *modes = window_modes(window_op_id_, &total);
    if (modes == nullptr || index < 0 || index >= total) {
        return;
    }
    const std::string target = modes[index].op_id;
    if (target == op_id_) {
        return; // 没换算子就不重算（打开窗口时 `setCurrentIndex` 会走这里）
    }
    op_id_ = target;

    if (workflow_ != nullptr) {
        std::vector<ParamSpec> specs = workflow_->params_of(op_id_);
        for (ParamSpec &s : specs) {
            s.label = param_label(op_id_, s.name);
            s.unit = param_unit(op_id_, s.name);
        }
        form_->rebuild(specs);
        fill_param_defaults();
    } else {
        form_->rebuild({});
    }
    update_mode_hint();

    // 变转速模式要"振动 + 转速"两路：当前选中的若是转速通道，工作流会如实拒绝
    // （"需要振动通道"）。这里直接切到第一个可分析的振动通道，省掉一次必然失败；
    // 选择结果在左侧列表里**看得见**，不是偷偷换的。
    if (!form_->field_label("fs_speed").isEmpty()) {
        const int speed_row = speed_channel_row();
        if (speed_row >= 0
            && current_channel_ == channels_.at(static_cast<std::size_t>(speed_row)).id) {
            for (int i = 0; i < channels_.size(); ++i) {
                const ChannelInfo &ci = channels_.at(static_cast<std::size_t>(i));
                if (ci.analysable && i != speed_row) {
                    const QSignalBlocker guard(channel_list_);
                    channel_list_->setCurrentRow(i);
                    current_channel_ = ci.id;
                    current_channel_ok_ = true;
                    break;
                }
            }
        }
    }
    update_range_indices();
    // 变转速模式可能把当前通道从转速换到振动，取样页要跟着换。
    refresh_sample_series();

    // 与"改参数回车"同一条路：先清图，再算；填不全只提示不提交。
    clear_plot();
    if (workflow_ == nullptr || !current_channel_ok_) {
        return;
    }
    QString why;
    if (!form_ready(&why)) {
        set_message(QStringLiteral("请填写参数后按回车计算：%1").arg(why));
        return;
    }
    run();
}

int DvaPreviewDialog::mode_count() const
{
    int total = 0;
    window_modes(window_op_id_, &total);
    return total;
}

int DvaPreviewDialog::current_mode() const
{
    return mode_combo_ != nullptr ? mode_combo_->currentIndex() : -1;
}

bool DvaPreviewDialog::mode_selector_visible() const
{
    return mode_row_ != nullptr && !mode_row_->isHidden();
}

bool DvaPreviewDialog::set_mode(int index)
{
    if (mode_combo_ == nullptr || index < 0 || index >= mode_count()) {
        return false;
    }
    // 走和用户点下拉项**同一条**信号路（`currentIndexChanged → apply_mode`）。
    mode_combo_->setCurrentIndex(index);
    return has_plot();
}

bool DvaPreviewDialog::form_ready(QString *why) const
{
    std::map<std::string, double> probe;
    QString err;
    if (!form_->values(&probe, &err)) {
        if (why != nullptr) {
            *why = err;
        }
        return false;
    }
    return true;
}

void DvaPreviewDialog::refresh()
{
    // 参数 / 配对变化不会改源波形，但走同一条刷新路径能保证"屏幕上看到的
    // 通道/配对" 与 "取样页画的那几路" 永远一致（含工作流变坏的情形）。
    refresh_sample_series();
    if (workflow_ == nullptr) {
        return;
    }
    // 参数变了：先把旧图清掉，图必须对应屏幕上的参数。
    clear_plot();
    QString why;
    if (pair_mode_ && !pair_ready(&why)) {
        refresh_pair_hint();
        set_message(why, true);
        return;
    }
    if (!form_ready(&why)) {
        set_message(QStringLiteral("参数不完整：%1").arg(why));
        return;
    }
    if (pair_mode_) {
        refresh_pair_hint();
    }
    run();
}

bool DvaPreviewDialog::select_channel(int channel_id)
{
    if (pair_mode_) {
        return false; // 双通道窗口的两路由右栏配对组决定，左侧列表已禁用
    }
    const int row = row_of_channel(channel_id);
    if (row < 0) {
        return false;
    }
    const bool same = (channel_id == current_channel_);
    current_channel_ = channel_id;
    if (channel_list_->currentRow() != row) {
        // 程序化同步选中项，避免和用户点击互相触发（否则会跑两次）。
        suppress_channel_signal_ = true;
        channel_list_->setCurrentRow(row);
        suppress_channel_signal_ = false;
    }
    update_plot_title();
    update_range_indices();
    // 取样页与主图同样跟着通道走；且它不依赖后续 run() 是否成功。
    refresh_sample_series();
    if (same && has_plot()) {
        return true;
    }
    // **先清图再分析**：分析失败时不能留着上一个通道的曲线，
    // 那会让人以为"这个通道算出来就是这个样子"。
    clear_plot();
    if (workflow_ == nullptr) {
        set_message(QString::fromUtf8(str::kServiceNotAssembled), true);
        return false;
    }
    QString why;
    if (!form_ready(&why)) {
        set_message(QStringLiteral("请填写参数后按回车计算：%1").arg(why));
        return false;
    }
    return run();
}

bool DvaPreviewDialog::run()
{
    if (busy_) {
        // 同步接口：忙态里重入会把上一次的提交叠在一起。
        return false;
    }
    if (workflow_ == nullptr) {
        set_message(QString::fromUtf8(str::kServiceNotAssembled), true);
        return false;
    }

    std::map<std::string, double> params;
    QString error;
    if (!form_->values(&params, &error)) {
        set_message(error, true);
        return false;
    }

    QElapsedTimer timer;
    timer.start();
    busy_ = true;
    set_message(QString::fromUtf8(str::kBusyRunning));

    const RunOutcome outcome =
            pair_mode_ ? workflow_->run_pair(op_id_, params, pair_x_, pair_y_)
                       : workflow_->run(op_id_, params, current_channel_);

    const qint64 elapsed_ms = timer.elapsed();
    busy_ = false;
    analysis_time_value_->setText(QStringLiteral("分析时间：%1 ms").arg(elapsed_ms));

    if (!outcome.ok) {
        set_message(outcome.error, true);
        return false;
    }
    if (!outcome.result) {
        set_message(QString::fromUtf8(str::kPreviewNoResult), true);
        return false;
    }
    const bool plotted = plot_result(*outcome.result);
    if (plotted) {
        set_message(QString());
        decode_time_value_->setText(QStringLiteral("解读时间：—"));
    }
    return plotted;
}

void DvaPreviewDialog::set_message(const QString &text, bool error)
{
    message_->setText(text);
    message_->setStyleSheet(
            QStringLiteral("font-size: 12px; color: %1;")
                    .arg(error ? status_colors(StatusKind::kDanger,
                                               eTheme->getThemeMode() == ElaThemeType::Dark)
                                         .fg.name()
                               : theme_color(ElaThemeType::BasicDetailsText).name()));
}

QString DvaPreviewDialog::last_status() const
{
    return message_ != nullptr ? message_->text() : QString();
}

// ------------------------------------------------------------------ 画图

void DvaPreviewDialog::clear_plot()
{
    plot_fingerprint_.clear();
    if (host_widget_ != nullptr) {
        auto *layout = plot_area_ != nullptr ? plot_area_->layout() : nullptr;
        if (layout != nullptr) {
            layout->removeWidget(host_widget_);
        }
        // IPlotHost owns the widget. Destroy host first; do not delete widget independently.
        host_.reset();
        host_widget_ = nullptr;
    } else {
        host_.reset();
    }
    if (plot_area_ != nullptr) {
        auto *layout = plot_area_->layout();
        if (layout != nullptr) {
            QLayoutItem *item = nullptr;
            while ((item = layout->takeAt(0)) != nullptr) {
                if (item->widget() != nullptr) {
                    item->widget()->deleteLater();
                }
                delete item;
            }
        }
        auto *placeholder = new QLabel(QStringLiteral("正在分析…"), plot_area_);
        placeholder->setAlignment(Qt::AlignCenter);
        placeholder->setObjectName(QStringLiteral("plotPlaceholder"));
        placeholder->setStyleSheet(
                QStringLiteral("color: %1;")
                        .arg(theme_color(ElaThemeType::BasicDetailsText).name()));
        plot_area_->layout()->addWidget(placeholder);
    }
}

bool DvaPreviewDialog::plot_result(const application::AnalysisResult &result)
{
    clear_plot();
    const ui::PlotBinding *binding = table_ != nullptr ? table_->find(op_id_) : nullptr;
    if (binding == nullptr) {
        set_message(table_ == nullptr ? QString::fromUtf8(str::kPreviewNoBindingTable)
                                      : QString::fromUtf8(str::kPreviewNoBinding),
                    true);
        return false;
    }

    auto shared = std::make_shared<const application::AnalysisResult>(result);
    const ui::BuildResult built = ui::build_plot_spec(shared, *binding);
    if (!built.ok) {
        const QString code = built.diagnostics.empty()
                ? QStringLiteral("unknown")
                : QString::fromStdString(built.diagnostics.front().code);
        set_message(QStringLiteral("PlotSpec 构建失败：%1").arg(code), true);
        return false;
    }

    ui::IPlotRenderer *renderer = registry_.find(built.spec.header.form);
    if (renderer == nullptr) {
        set_message(QStringLiteral("没有对应形态的渲染器"), true);
        return false;
    }
    host_ = renderer->create_host(nullptr);
    if (!host_) {
        set_message(QStringLiteral("渲染器创建宿主失败"), true);
        return false;
    }
    const ui::PlotUpdateResult updated = host_->set_spec(built.spec, 1);
    if (updated.status != ui::UpdateStatus::kApplied) {
        const QString code = updated.diagnostics.empty()
                ? QStringLiteral("unknown")
                : QString::fromStdString(updated.diagnostics.front().code);
        set_message(QStringLiteral("set_spec 失败：%1").arg(code), true);
        host_.reset();
        return false;
    }
    // 3D 瀑布的「切面」要落在右栏「切面频率」上（旧窗 `CurrentOrderFre = 161.0`，
    // `FormOfflineWaterPlot.cs:41`）。**不能靠图里猜**：矩阵 bin 步长 6.26 Hz，
    // 161 Hz 不在 bin 上，"能量最大的那一行"会跑到 12300 Hz 的噪声上去。
    // 其它形态的宿主对这个调用是空实现。
    if (form_ != nullptr) {
        bool slice_ok = false;
        const double slice_value =
                form_->field_text(dva::api::params::kSelectFs).toDouble(&slice_ok);
        if (slice_ok) {
            host_->set_slice_hint(slice_value);
        }
    }
    host_widget_ = host_->widget();
    if (host_widget_ != nullptr) {
        plot_fingerprint_ = series_fingerprint(built.spec);
        // 数据来源：**图上直接标出来**。三个字段都是结果里的既有事实
        // （`engine_id`/`engine_version` 由 `ValidationContext` 写入，指纹是画上去的
        // 那几组 y 的 sha256），没有一个是为了显示而编的。
        if (provenance_ != nullptr) {
            const QString engine = QString::fromStdString(result.engine_id);
            QString engine_text;
            if (engine == QLatin1String("org.dva.engine.matlab")) {
                engine_text = QStringLiteral("MCR（MATLAB Runtime）");
            } else if (engine == QLatin1String("org.dva.engine.m2c")) {
                engine_text = QStringLiteral("m2c 内置引擎");
            } else {
                engine_text = engine.isEmpty() ? QStringLiteral("未知引擎") : engine;
            }
            QString version = QString::fromStdString(result.engine_version);
            if (version.isEmpty() || version == QLatin1String("unknown")) {
                version = QStringLiteral("版本未知");
            }
            provenance_->setText(QStringLiteral("数据来源：%1 · %2 · 输出 %3 路 · 曲线指纹 %4")
                                         .arg(engine_text, version)
                                         .arg(result.outputs.size())
                                         .arg(plot_fingerprint_.left(12)));
            provenance_->setVisible(true);
        }
        auto *layout = plot_area_->layout();
        if (layout != nullptr) {
            QLayoutItem *item = nullptr;
            while ((item = layout->takeAt(0)) != nullptr) {
                if (item->widget() != nullptr) {
                    item->widget()->deleteLater();
                }
                delete item;
            }
            layout->addWidget(host_widget_);
        }
    }
    return host_widget_ != nullptr;
}

bool DvaPreviewDialog::has_plot() const
{
    return host_ != nullptr && host_widget_ != nullptr;
}

QString DvaPreviewDialog::plot_provenance() const
{
    return provenance_ != nullptr ? provenance_->text() : QString();
}

std::uint64_t DvaPreviewDialog::plot_generation() const
{
    return host_ ? host_->generation() : 0;
}

int DvaPreviewDialog::form_field_count() const
{
    return form_ != nullptr ? form_->field_count() : 0;
}

int DvaPreviewDialog::channel_row_count() const
{
    return channel_list_ != nullptr ? channel_list_->count() : 0;
}

bool DvaPreviewDialog::action_buttons_visible() const
{
    // 分析窗口没有「运行分析 / 关闭」按钮（旧 WinForms 窗口也没有）：
    // 进入即算、改参数回车重算、关闭用窗口自身的关闭按钮。
    return false;
}

} // namespace shell
} // namespace ui
} // namespace dva
