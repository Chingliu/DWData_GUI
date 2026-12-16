// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu

#include "AnalysisCompareDialog.h"

#include "DvaWidgets.h"
#include "Strings.h"

#include "dva/platform/Log.h"
#include "dva/ui/CurvePanelGrid.h"

#include "ElaTheme.h"

#include "ElaProgressRing.h"
#include "ElaPushButton.h"

#include <QComboBox>
#include <QByteArray>
#include <QDateTime>
#include <QElapsedTimer>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QRadioButton>
#include <QResizeEvent>
#include <QSpinBox>
#include <QTabWidget>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace dva {
namespace ui {
namespace shell {
namespace {

/// 源波形（时域图 / 取样数据页）的显示预算见 `OfflineWorkflow.h` 的
/// `kSourcePreviewPoints`——异步路径由工作流自己用它，界面不再各存一份。

/// 单点数上限的上屏脚注（与 `IOfflineWorkflow` 的 5 万点截断同源语义）。
constexpr std::uint64_t kAnalysisCapPoints = 50000;

/// 忙碌遮罩的显示延迟。业界惯例的"忙碌反馈阈值"：低于它人眼把操作感知为
/// 即时完成，此时弹遮罩不是反馈，是闪屏。切通道/切特征的快速重算必须
/// 全程无遮罩（A23），慢计算（真跑引擎、解析）超过它才亮。
constexpr int kBusyOverlayDelayMs = 250;

QGroupBox *titled_group(const QString &title, QWidget *parent)
{
    auto *group = new QGroupBox(title, parent);
    group->setStyleSheet(QStringLiteral("QGroupBox { font-weight: 600; }"));
    return group;
}

QString channel_text(int ordinal, const ChannelInfo &ch)
{
    QString text = QStringLiteral("通道 %1").arg(ordinal);
    if (!ch.name.isEmpty()) {
        text += QStringLiteral(" · %1").arg(ch.name);
    }
    if (!ch.unit.isEmpty()) {
        text += QStringLiteral("（%1）").arg(ch.unit);
    }
    return text;
}

/// 一张面板曲线的显示事实（`analysis.window.curve` 的全部 kv 来源）。
/// 只含统计量、形状与声明值，不含任何样本值（`Log.h` 隐私规则）。
struct CurveEventFacts
{
    const char *panel = "";
    const char *op_id = "";
    int feature_id = 0;
    const std::vector<double> *x = nullptr;
    const std::vector<double> *y = nullptr;
    std::uint64_t n = 0;
    double fs_hz = 0.0;
    double start_ratio = 0.0;
    double stop_ratio = 0.0;
    QString ordinate_unit;
    const char *ordinate_transform = "";
    const char *declared_baseline_op = "n/a";
    std::string file;
    qint64 elapsed_ms = 0;
};

/// 把「这张图是怎么画出来的」写成事后可查的事实。
///
/// **kv 必须内联在 `log::write` 的调用表达式里**：S1 门禁只对调用体内可证明的
/// 字面量键做 `required_kv` 校验，外部定义的 `const log::kv kvs[]` 数组会被判
/// 「无法证明」而变红。`std::array` 临时对象活到完整表达式结束，覆盖 `write()`，
/// 且 `kv.text` 是 `const char*` 借用（L-D09），所以 `unit` 必须在其之前声明。
void emit_curve_event(const CurveEventFacts &f)
{
    double x_min = 0.0;
    double x_max = 0.0;
    double y_min = 0.0;
    double y_max = 0.0;
    std::size_t points = 0;
    if (f.x != nullptr && f.y != nullptr && !f.x->empty() && !f.y->empty()) {
        const auto x_range = std::minmax_element(f.x->begin(), f.x->end());
        const auto y_range = std::minmax_element(f.y->begin(), f.y->end());
        x_min = *x_range.first;
        x_max = *x_range.second;
        y_min = *y_range.first;
        y_max = *y_range.second;
        points = std::min(f.x->size(), f.y->size());
    }
    const QByteArray unit = f.ordinate_unit.toUtf8();
    // 每条曲线事件带自己的算子名；module 由外层 recompute/open_for 的 scope 提供。
    // ContextScope 同线程构造析构、只覆盖 next 中非空字段（Log.cpp §4.2）。
    dva::log::context panel_ctx;
    panel_ctx.op = f.op_id;
    const dva::log::ContextScope panel_scope(panel_ctx);
    dva::log::write(
            dva::log::level::info, "ui", "analysis.window.curve", "面板曲线已生成",
            std::array<dva::log::kv, 17>{
                    {
                            dva::log::kv_text("panel", f.panel),
                            dva::log::kv_text("op_id", f.op_id),
                            dva::log::kv_int("feature_id", f.feature_id),
                            dva::log::kv_int("n", static_cast<std::int64_t>(f.n)),
                            dva::log::kv_real("fs_hz", f.fs_hz),
                            dva::log::kv_real("start_ratio", f.start_ratio),
                            dva::log::kv_real("stop_ratio", f.stop_ratio),
                            dva::log::kv_text("ordinate_unit", unit.constData()),
                            dva::log::kv_text("ordinate_transform", f.ordinate_transform),
                            dva::log::kv_text("declared_baseline_op", f.declared_baseline_op),
                            dva::log::kv_real("y_min", y_min),
                            dva::log::kv_real("y_max", y_max),
                            dva::log::kv_real("x_min", x_min),
                            dva::log::kv_real("x_max", x_max),
                            dva::log::kv_int("points_rendered", static_cast<std::int64_t>(points)),
                            dva::log::kv_int("elapsed_ms", f.elapsed_ms),
                            dva::log::kv_text("file", dva::log::scrub_path(f.file.c_str())),
                    } }
                    .data(),
            17);
}

} // namespace

AnalysisCompareDialog::AnalysisCompareDialog(QWidget *parent) : QDialog(parent)
{
    // 标题不能带入口色彩：这扇窗同时由「源数据·详情」和「离线·特征分析与对比」
    // 打开，写「在线分析」会让离线用户以为进错了页面。
    setWindowTitle(QString::fromUtf8(str::kAnalysisWindowGroup));
    resize(1680, 820);
    build_ui();
}

AnalysisCompareDialog::~AnalysisCompareDialog() = default;

AnalysisCompareDialog *AnalysisCompareDialog::show_window(AnalysisCompareDialog *&instance,
                                                          QWidget *parent)
{
    if (instance == nullptr) {
        // 裸 new + parent：Qt 所有权模型，页面析构时带走（R-604 / R-605）。
        instance = new AnalysisCompareDialog(parent);
    }
    // **先 show 再装数据**：`open_for` 的异步解析会立刻盖一层忙碌遮罩，窗口还没
    // 上屏时那层遮罩画不出来，用户看到的就是一段空白。
    instance->show();
    instance->raise();
    instance->activateWindow();
    return instance;
}

int AnalysisCompareDialog::tab_count() const
{
    return tabs_ != nullptr ? tabs_->count() : 0;
}

QString AnalysisCompareDialog::tab_text(int index) const
{
    return tabs_ != nullptr ? tabs_->tabText(index) : QString();
}

void AnalysisCompareDialog::apply_theme_to_grids()
{
    const ui::PlotTheme theme = shell_plot_theme();
    feature_grid_->set_theme(theme);
    compare_source_->set_theme(theme);
    compare_target_->set_theme(theme);
    sample_grid_->set_theme(theme);
}

void AnalysisCompareDialog::build_ui()
{
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(16, 12, 16, 10);
    root->setSpacing(10);

    // ---- 试验信息（只读事实，D3：实时监听线程不复刻）----
    auto *info = titled_group(QStringLiteral("试验信息"), this);
    auto *info_row = new QHBoxLayout(info);
    info_row->setSpacing(18);
    const auto add_fact = [&](const QString &label) {
        auto *l = new QLabel(label, info);
        info_row->addWidget(l);
        return l;
    };
    info_project_ = add_fact(QStringLiteral("项目：—"));
    info_channels_ = add_fact(QStringLiteral("通道数：—"));
    info_sample_rate_ = add_fact(QStringLiteral("采样速率：—"));
    info_start_time_ = add_fact(QStringLiteral("试验开始时间：—"));
    info_store_start_ = add_fact(QStringLiteral("存储开始时间：—"));
    info_store_stop_ = add_fact(QStringLiteral("存储停止时间：—"));
    info_row->addStretch(1);
    root->addWidget(info);

    // ---- 主体：左列表 / 中三页 / 右参数（旧 groupBox6 的三段）----
    auto *main_row = new QHBoxLayout();
    main_row->setSpacing(12);
    root->addLayout(main_row, 1);

    auto *left = new QVBoxLayout();
    left->setSpacing(8);
    auto *channel_group = titled_group(QStringLiteral("通道选择"), this);
    auto *channel_layout = new QVBoxLayout(channel_group);
    channel_list_ = new QListWidget(channel_group);
    channel_list_->setMaximumWidth(240);
    channel_layout->addWidget(channel_list_);
    left->addWidget(channel_group);
    auto *feature_group = titled_group(QStringLiteral("特征参数"), this);
    auto *feature_layout = new QVBoxLayout(feature_group);
    feature_list_ = new QListWidget(feature_group);
    feature_list_->setMaximumWidth(240);
    feature_layout->addWidget(feature_list_);
    left->addWidget(feature_group, 1);
    main_row->addLayout(left);

    tabs_ = new QTabWidget(this);
    feature_grid_ = new ui::CurvePanelGrid(tabs_);
    tabs_->addTab(feature_grid_, QStringLiteral("特征分析"));
    auto *compare_page = new QWidget(tabs_);
    auto *compare_row = new QHBoxLayout(compare_page);
    compare_row->setContentsMargins(4, 4, 4, 4);
    auto *source_group = titled_group(QString::fromUtf8(str::kGroupSourceSignal), compare_page);
    auto *source_layout = new QVBoxLayout(source_group);
    compare_source_ = new ui::CurvePanelGrid(source_group);
    source_layout->addWidget(compare_source_);
    auto *target_group = titled_group(QString::fromUtf8(str::kGroupCompareSignal), compare_page);
    auto *target_layout = new QVBoxLayout(target_group);
    compare_target_ = new ui::CurvePanelGrid(target_group);
    target_layout->addWidget(compare_target_);
    compare_row->addWidget(source_group, 1);
    compare_row->addWidget(target_group, 1);
    tabs_->addTab(compare_page, QStringLiteral("对比分析"));
    sample_grid_ = new ui::CurvePanelGrid(tabs_);
    tabs_->addTab(sample_grid_, QStringLiteral("取样数据"));
    main_row->addWidget(tabs_, 1);

    auto *right = titled_group(QStringLiteral("信号处理"), this);
    auto *right_layout = new QVBoxLayout(right);
    right_layout->setSpacing(8);
    auto *length_group = titled_group(QString::fromUtf8(str::kGroupFeatureLength), right);
    auto *length_form = new QFormLayout(length_group);
    l_spin_ = new QSpinBox(length_group);
    // objectName 供测试唯一定位（探针触发 recompute 用），不是样式锚点。
    l_spin_->setObjectName(QStringLiteral("dvaCompareSegmentLength"));
    l_spin_->setRange(100, 10000); // 旧 nud_L（FormRTA.Designer.cs:803-821）
    l_spin_->setValue(100);
    length_form->addRow(QStringLiteral("数据长度："), l_spin_);
    right_layout->addWidget(length_group);

    auto *range_group = titled_group(QStringLiteral("信号处理"), right);
    auto *range_form = new QFormLayout(range_group);
    total_points_ = new QLabel(QStringLiteral("源数据长度(N)：—"), range_group);
    range_form->addRow(total_points_);
    start_pct_ = new QDoubleSpinBox(range_group);
    start_pct_->setRange(0.0, 100.0);
    start_pct_->setDecimals(3);
    stop_pct_ = new QDoubleSpinBox(range_group);
    stop_pct_->setRange(0.0, 100.0);
    stop_pct_->setDecimals(3);
    stop_pct_->setValue(100.0);
    range_form->addRow(QStringLiteral("起始（%）："), start_pct_);
    start_index_ = new QLineEdit(QStringLiteral("0"), range_group);
    start_index_->setReadOnly(true);
    range_form->addRow(QStringLiteral("起始索引："), start_index_);
    range_form->addRow(QStringLiteral("终止（%）："), stop_pct_);
    stop_index_ = new QLineEdit(QStringLiteral("0"), range_group);
    stop_index_->setReadOnly(true);
    range_form->addRow(QStringLiteral("终止索引："), stop_index_);
    right_layout->addWidget(range_group);

    auto *mode_group = titled_group(QString::fromUtf8(str::kGroupCompareMode), right);
    auto *mode_layout = new QVBoxLayout(mode_group);
    channel_mode_ = new QRadioButton(QString::fromUtf8(str::kCompareChannelMode), mode_group);
    channel_mode_->setChecked(true);
    time_mode_ = new QRadioButton(QString::fromUtf8(str::kCompareTimeMode), mode_group);
    auto *compare_btn = new ElaPushButton(QString::fromUtf8(str::kBtnCompare), mode_group);
    mode_layout->addWidget(channel_mode_);
    mode_layout->addWidget(time_mode_);
    mode_layout->addWidget(compare_btn);
    right_layout->addWidget(mode_group);

    auto *cmp_group = titled_group(QString::fromUtf8(str::kGroupCompareChannels), right);
    auto *cmp_form = new QFormLayout(cmp_group);
    cmp_channel_ = new QComboBox(cmp_group);
    cmp_form->addRow(QStringLiteral("对比通道："), cmp_channel_);
    right_layout->addWidget(cmp_group);

    auto *time_group = titled_group(QString::fromUtf8(str::kGroupCompareTime), right);
    auto *time_form = new QFormLayout(time_group);
    cmp_start_pct_ = new QDoubleSpinBox(time_group);
    cmp_start_pct_->setRange(0.0, 100.0);
    cmp_start_pct_->setDecimals(3);
    cmp_stop_pct_ = new QDoubleSpinBox(time_group);
    cmp_stop_pct_->setRange(0.0, 100.0);
    cmp_stop_pct_->setDecimals(3);
    cmp_stop_pct_->setValue(100.0);
    time_form->addRow(QStringLiteral("起始（%）："), cmp_start_pct_);
    time_form->addRow(QStringLiteral("终止（%）："), cmp_stop_pct_);
    right_layout->addWidget(time_group);
    time_group->setVisible(false);
    right_layout->addStretch(1);
    main_row->addWidget(right);
    root->addLayout(main_row);

    status_ = new QLabel(this);
    status_->setWordWrap(true);
    root->addWidget(status_);

    // ---- 联动 ----
    connect(channel_list_, &QListWidget::currentRowChanged, this, [this](int row) {
        if (suppress_signals_ || row < 0 || row >= static_cast<int>(row_channels_.size())) {
            return;
        }
        current_channel_ = row_channels_[static_cast<std::size_t>(row)];
        recompute();
    });
    connect(feature_list_, &QListWidget::currentRowChanged, this, [this](int row) {
        if (suppress_signals_ || row < 0 || row >= static_cast<int>(row_features_.size())) {
            return;
        }
        current_feature_id_ = row_features_[static_cast<std::size_t>(row)];
        recompute();
    });
    connect(l_spin_, qOverload<int>(&QSpinBox::valueChanged), this, [this](int) {
        if (!suppress_signals_) {
            recompute();
        }
    });
    const auto range_changed = [this](double) {
        if (!suppress_signals_ && file_info_.ok) {
            const int ch = current_channel_;
            const ChannelInfo *info = nullptr;
            for (const ChannelInfo &ci : file_info_.channels) {
                if (ci.id == ch) {
                    info = &ci;
                    break;
                }
            }
            if (info != nullptr && info->sample_count > 0) {
                const auto total = static_cast<double>(info->sample_count);
                start_index_->setText(QString::number(
                        static_cast<qlonglong>(total * start_pct_->value() / 100.0)));
                stop_index_->setText(QString::number(
                        static_cast<qlonglong>(total * stop_pct_->value() / 100.0)));
            }
            recompute();
        }
    };
    connect(start_pct_, qOverload<double>(&QDoubleSpinBox::valueChanged), this, range_changed);
    connect(stop_pct_, qOverload<double>(&QDoubleSpinBox::valueChanged), this, range_changed);
    const auto mode_changed = [this, cmp_group, time_group]() {
        cmp_group->setVisible(channel_mode_->isChecked());
        time_group->setVisible(time_mode_->isChecked());
    };
    connect(channel_mode_, &QRadioButton::toggled, this, mode_changed);
    connect(time_mode_, &QRadioButton::toggled, this, mode_changed);
    connect(compare_btn, &ElaPushButton::clicked, this, [this]() { run_compare(); });

    apply_theme_to_grids();

    // 忙碌层最后建：它要盖在所有内容之上（`raise()` 在 `set_phase` 里再做一次，
    // 因为 `build_ui` 之后还有主题切换会动子控件的 z 序）。
    build_busy_overlay();

    // Ela 主题切换 → 全部网格跟换（与源数据页通道曲线卡同一通路）。
    connect(eTheme, &ElaTheme::themeModeChanged, this,
            [this](ElaThemeType::ThemeMode) { apply_theme_to_grids(); });
}

void AnalysisCompareDialog::build_busy_overlay()
{
    busy_overlay_ = new QWidget(this);
    busy_overlay_->setObjectName(QStringLiteral("dvaAnalysisBusy"));
    // 半透明黑：浅色/深色主题下都能把下面的内容压下去，且不用跟着主题换色。
    busy_overlay_->setStyleSheet(
            QStringLiteral("#dvaAnalysisBusy { background-color: rgba(0, 0, 0, 96); }"));

    auto *lay = new QVBoxLayout(busy_overlay_);
    lay->setContentsMargins(24, 24, 24, 24);
    lay->setSpacing(14);
    lay->setAlignment(Qt::AlignCenter);

    busy_ring_ = new ElaProgressRing(busy_overlay_);
    busy_ring_->setFixedSize(64, 64);
    busy_ring_->setIsTransparent(true);
    lay->addWidget(busy_ring_, 0, Qt::AlignCenter);

    // 取消按钮：**居中**，夹在环形进度与文案之间。
    //
    // 位置是产品决定（2026-11-10）：忙碌时用户唯一想找的就是"怎么停下"，
    // 放到状态行右侧等于让他先找到状态行。宽度固定，避免长文案把它撑成横幅。
    busy_cancel_ = new QPushButton(QStringLiteral("取消计算"), busy_overlay_);
    busy_cancel_->setObjectName(QStringLiteral("dvaAnalysisBusyCancel"));
    busy_cancel_->setFixedSize(96, 30);
    busy_cancel_->setCursor(Qt::PointingHandCursor);
    busy_cancel_->setStyleSheet(
            QStringLiteral("QPushButton { color: #FFFFFF; background: rgba(255,255,255,0.14);"
                           " border: 1px solid rgba(255,255,255,0.45); border-radius: 4px; }"
                           "QPushButton:hover { background: rgba(255,255,255,0.24); }"
                           "QPushButton:disabled { color: rgba(255,255,255,0.45);"
                           " border-color: rgba(255,255,255,0.2); background: transparent; }"));
    connect(busy_cancel_, &QPushButton::clicked, this, [this]() { on_cancel_clicked(); });
    lay->addWidget(busy_cancel_, 0, Qt::AlignCenter);

    busy_label_ = new QLabel(busy_overlay_);
    busy_label_->setAlignment(Qt::AlignCenter);
    busy_label_->setStyleSheet(
            QStringLiteral("font-size: 14px; color: #FFFFFF; background: transparent;"));
    lay->addWidget(busy_label_, 0, Qt::AlignCenter);

    busy_overlay_->hide();

    // 慢计算才亮遮罩（A23）：`kComputing` 进入时不 show，先起这个单发定时器；
    // 到期还在算才真正亮。快速重算（切通道/切特征）在到期前就回到 kIdle 并
    // stop 了它——遮罩全程不出现，"闪一下"就根治在这。
    busy_delay_timer_ = new QTimer(this);
    busy_delay_timer_->setSingleShot(true);
    busy_delay_timer_->setInterval(kBusyOverlayDelayMs);
    connect(busy_delay_timer_, &QTimer::timeout, this, [this]() {
        if (phase_ == Phase::kComputing && busy_overlay_ != nullptr
            && !busy_overlay_->isVisible()) {
            show_busy_overlay();
        }
    });
}

void AnalysisCompareDialog::set_phase(Phase phase, const QString &text)
{
    phase_ = phase;
    if (busy_overlay_ == nullptr) {
        return;
    }
    if (phase == Phase::kParsing) {
        // 解析本来就是秒级，遮罩立刻上，不吃延迟。
        if (busy_delay_timer_ != nullptr) {
            busy_delay_timer_->stop();
        }
        if (!text.isEmpty()) {
            busy_label_->setText(text);
        }
        show_busy_overlay();
    } else if (phase == Phase::kComputing) {
        // **延迟亮遮罩**（A23，2026-11-12 用户上报）：结果回调永远异步排队，
        // 旧实现在这里立即 show，即使 1 ms 算完遮罩也至少可见一帧——每次
        // 切通道/切特征整窗"闪一下"。现在先让计算跑，超过 kBusyOverlayDelayMs
        // 还没完（定时器回调）才亮。上一轮计算未完（遮罩已在）时保持可见。
        if (!text.isEmpty()) {
            busy_label_->setText(text);
        }
        // 按钮文案跟着**阶段**走，不跟遮罩走：解析→计算的过渡里遮罩还亮着，
        // 「停止解析」必须立刻换成「取消计算」（C15 判据），不能等延迟到期。
        busy_cancel_->setText(QStringLiteral("取消计算"));
        if (!busy_overlay_->isVisible() && busy_delay_timer_ != nullptr) {
            busy_delay_timer_->start();
        } else if (busy_overlay_->isVisible()) {
            busy_cancel_->setEnabled(!cancel_requested_);
        }
    } else {
        // kIdle：无论遮罩亮没亮（快速路径根本没亮过），收干净。
        if (busy_delay_timer_ != nullptr) {
            busy_delay_timer_->stop();
        }
        busy_ring_->setIsBusying(false);
        busy_overlay_->hide();
        // 忙碌期间禁掉的页签放开。
        if (tabs_ != nullptr) {
            tabs_->setEnabled(true);
        }
    }
}

void AnalysisCompareDialog::show_busy_overlay()
{
    // 解析阶段可以真正停下（`StopToken`），计算阶段只能"请求取消"——
    // 不可取消的算子会被后端拒绝，所以文案要区分。
    busy_cancel_->setText(phase_ == Phase::kParsing ? QStringLiteral("停止解析")
                                                    : QStringLiteral("取消计算"));
    busy_cancel_->setEnabled(!cancel_requested_);
    busy_overlay_->setGeometry(rect());
    busy_overlay_->raise();
    busy_overlay_->show();
    busy_ring_->setIsBusying(true);
    // 遮罩亮起的期间禁掉页签：计算是异步的，但切页签会让用户以为"这一页在算"。
    // 快速重算（遮罩没亮）页签保持可点——gen 守卫会把过期结果丢掉。
    if (tabs_ != nullptr) {
        tabs_->setEnabled(false);
    }
}

bool AnalysisCompareDialog::is_busy() const
{
    // 以阶段为准而不是遮罩可见性：遮罩是**表现**，阶段是**事实**。
    // 两者在过渡帧里会短暂不一致（show() 之后才真正可见）。
    return phase_ != Phase::kIdle;
}

bool AnalysisCompareDialog::busy_overlay_visible() const
{
    return busy_overlay_ != nullptr && busy_overlay_->isVisible();
}

QString AnalysisCompareDialog::busy_text() const
{
    return busy_label_ != nullptr ? busy_label_->text() : QString();
}

void AnalysisCompareDialog::resizeEvent(QResizeEvent *event)
{
    QDialog::resizeEvent(event);
    if (busy_overlay_ != nullptr) {
        busy_overlay_->setGeometry(rect());
    }
}

void AnalysisCompareDialog::reset_jobs()
{
    // 换文件 / 换入口 / 重复打开：先把上一组作业作废。不取消的话旧结果会画到
    // 新文件上——那比"慢"严重得多，用户会拿着 A 文件的图看 B 文件。
    if (workflow_ != nullptr) {
        workflow_->cancel(current_job_);
        for (JobHandle &handle : column_jobs_) {
            workflow_->cancel(handle);
            handle = JobHandle{};
        }
    }
    current_job_ = JobHandle{};
    column_pending_ = 0;
    cancel_requested_ = false;

    // 三代序号一律在这里递增：解析 / 首屏 / 对比两列的在飞回调全部作废。
    // 回调只认自己那一代，同步替身与真异步两种时序都成立。
    ++open_gen_;
    ++compute_gen_;
    ++column_gen_;

    file_info_ = ui::shell::FileInfo{};
    current_channel_ = -1;
    current_feature_id_ = 0;
    suppress_signals_ = true;
    reuse_ = false;
    status_load_ms_ = 0;
}

void AnalysisCompareDialog::set_project_label()
{
    // 显示名快照，不拿旧索引反推项目名（设计 D-7）。`test_item_name` 为空时
    // 如实显示「—」——以前这里上屏的是索引数字（"项目：0"），用户看不懂。
    const QString name = row_.test_item_name.empty() ? QStringLiteral("—")
                                                     : QString::fromStdString(row_.test_item_name);
    info_project_->setText(QStringLiteral("项目：%1").arg(name));
}

QString AnalysisCompareDialog::load_note() const
{
    return reuse_ ? QStringLiteral("复用已载入文件")
                  : QStringLiteral("解读时间 %1 ms").arg(status_load_ms_);
}

void AnalysisCompareDialog::open_for(const application::FileRow &row, IOfflineWorkflow *workflow)
{
    dva::log::context scope_ctx;
    scope_ctx.module = "ui.analysis_window";
    scope_ctx.op = "open_for";
    const dva::log::ContextScope open_scope(scope_ctx);

    reset_jobs();
    row_ = row;
    workflow_ = workflow;
    set_project_label();

    if (workflow_ == nullptr) {
        set_phase(Phase::kIdle);
        set_status(QStringLiteral("%1（%2）")
                           .arg(QString::fromUtf8(str::kAnalysisLoadFailed),
                                QStringLiteral("工作流未装配")));
        fill_lists();
        suppress_signals_ = false;
        return;
    }

    // ---- 异步打开（S1）----
    //
    // 以前这里同步解析 0.5–1.7 s，只在三个阶段边界 `processEvents` 一次，于是
    // 环形进度**只跳三帧**——用户反馈的"Loading 是卡的"就是这个。现在解析在
    // worker 线程、引擎在调度器，本函数立即返回，事件循环全程活着。
    dva::log::write(
            dva::log::level::info, "ui", "analysis.open.async.start", "异步打开分析窗口",
            std::array<dva::log::kv, 1>{
                    { dva::log::kv_text("file", dva::log::scrub_path(row_.display_name.c_str())) } }
                    .data(),
            1);
    set_phase(Phase::kParsing, QStringLiteral("正在解析源文件…"));
    open_timer_.start();
    const quint64 gen = open_gen_;
    current_job_ = workflow_->open_async(
            QString::fromStdString(row_.path), row_.test_item_index, this,
            [this, gen](JobHandle, FileInfo info) { on_file_ready(gen, info); },
            [this, gen](JobHandle, double ratio) { on_progress(gen, ratio); });
}

void AnalysisCompareDialog::open_loaded(const FileInfo &info, IOfflineWorkflow *workflow)
{
    dva::log::context scope_ctx;
    scope_ctx.module = "ui.analysis_window";
    scope_ctx.op = "open_loaded";
    const dva::log::ContextScope open_scope(scope_ctx);

    reset_jobs();
    row_ = {};
    row_.display_name = info.display_name.toStdString();
    row_.path = info.path.toStdString();
    row_.test_item_index = info.test_item_index;
    row_.test_item_name = info.test_item_name.toStdString();
    row_.parse_state = application::FileParseState::kParsed;
    workflow_ = workflow;
    set_phase(Phase::kIdle); // 没有解析阶段：文件已在内存里
    set_project_label();

    if (workflow_ == nullptr) {
        set_status(QStringLiteral("%1（%2）")
                           .arg(QString::fromUtf8(str::kAnalysisLoadFailed),
                                QStringLiteral("工作流未装配")));
        fill_lists();
        suppress_signals_ = false;
        return;
    }
    adopt_file(info, 0, true);
}

void AnalysisCompareDialog::on_progress(quint64 gen, double ratio)
{
    if (gen != open_gen_ || phase_ != Phase::kParsing) {
        return;
    }
    const int percent = static_cast<int>(ratio * 100.0 + 0.5);
    set_phase(Phase::kParsing,
              QStringLiteral("正在解析源文件…（%1%）").arg(qBound(0, percent, 100)));
}

void AnalysisCompareDialog::on_file_ready(quint64 gen, const FileInfo &info)
{
    if (gen != open_gen_) {
        return; // 旧 gen：丢弃，不改任何 UI
    }
    if (cancel_requested_) {
        // 用户已经按过取消。真实实现在取消时就把作业摘掉了（不会回调），
        // 但替身/竞态下仍可能到——**必须在这里也挡住**，否则遮罩会自己弹回来。
        cancel_requested_ = false;
        return;
    }
    adopt_file(info, open_timer_.elapsed(), false);
}

void AnalysisCompareDialog::adopt_file(const FileInfo &info, qint64 load_ms, bool reuse)
{
    file_info_ = info;
    status_load_ms_ = load_ms;
    reuse_ = reuse;

    // `run` 不写：`FileRow` / `FileInfo` 都没有 run 号，窗口层拿不到。
    // 同会话的 `offline.file.viewed` 已带 `run`，靠 session + file 关联即可，不编造。
    // `source` 区分两条入口：详情走只读解析，离线卡复用已导入的那份数据集。
    dva::log::write(
            dva::log::level::info, "ui", "analysis.window.opened", "数据分析与对比窗口已装载",
            std::array<dva::log::kv, 4>{
                    {
                            dva::log::kv_text("file",
                                              dva::log::scrub_path(row_.display_name.c_str())),
                            dva::log::kv_int("load_ms", load_ms),
                            dva::log::kv_int("item", row_.test_item_index),
                            dva::log::kv_text("source", reuse ? "offline_loaded" : "recent_detail"),
                    } }
                    .data(),
            4);

    if (!file_info_.ok) {
        set_phase(Phase::kIdle);
        set_status(QStringLiteral("%1：%2").arg(QString::fromUtf8(str::kAnalysisLoadFailed),
                                                file_info_.error));
        fill_lists();
        suppress_signals_ = false;
        return;
    }

    // 复用路径没有解码：`load_note()` 会写「复用已载入文件」，不编一个
    // 「解读时间 0 ms」上去假装量过。
    set_status(QStringLiteral("%1 · %2").arg(QString::fromUtf8(str::kAnalysisStatusIdle),
                                             load_note()));
    fill_lists();
    suppress_signals_ = false;

    // 首屏默认选通道 0 / 第一个可见特征并立即发起计算。行选择用 blockSignals
    // 静默设置，计算显式发起一次（避免双跑）。
    if (!row_channels_.empty()) {
        current_channel_ = row_channels_.front();
        if (channel_list_ != nullptr) {
            channel_list_->blockSignals(true);
            channel_list_->setCurrentRow(0);
            channel_list_->blockSignals(false);
        }
    }
    if (!row_features_.empty()) {
        current_feature_id_ = row_features_.front();
        if (feature_list_ != nullptr) {
            feature_list_->blockSignals(true);
            feature_list_->setCurrentRow(0);
            feature_list_->blockSignals(false);
        }
    }
    recompute();
}

void AnalysisCompareDialog::on_cancel_clicked()
{
    if (phase_ == Phase::kIdle || workflow_ == nullptr || cancel_requested_) {
        return;
    }
    cancel_requested_ = true;
    if (busy_cancel_ != nullptr) {
        busy_cancel_->setEnabled(false);
    }
    workflow_->cancel(current_job_);
    // 取消是"请求"不是"完成"：不可取消的算子会被后端拒绝。但窗口不能一直挂着
    // 遮罩等一个可能永远不来的终态——作业已被摘掉，**不会再有回调**，所以这里
    // 直接收遮罩并把状态写清楚。
    set_phase(Phase::kIdle);
    set_status(QStringLiteral("已取消"));
    // 解析被取消时 `on_file_ready` 不会来，`suppress_signals_` 必须在这里放开，
    // 否则列表从此点不动（联动被自己挂起的标志吃掉）。
    suppress_signals_ = false;
    dva::log::write(dva::log::level::info, "ui", "analysis.window.cancelled",
                    "用户取消了正在进行的分析", nullptr, 0);
}

void AnalysisCompareDialog::fill_lists()
{
    channel_list_->clear();
    feature_list_->clear();
    cmp_channel_->clear();
    row_channels_.clear();
    row_features_.clear();

    for (std::size_t i = 0; i < file_info_.channels.size(); ++i) {
        const ChannelInfo &ch = file_info_.channels[i];
        auto *item = new QListWidgetItem(channel_text(static_cast<int>(i) + 1, ch), channel_list_);
        item->setData(Qt::UserRole, ch.id);
        if (!ch.analysable) {
            // 没有样本的通道留在列表里但点不动（DvaPreviewDialog 同款：
            // 让它可选再报错，等于把"数据缺失"说成"分析失败"）。
            item->setFlags(item->flags() & ~Qt::ItemIsEnabled);
            item->setText(channel_text(static_cast<int>(i) + 1, ch)
                          + QStringLiteral(" · 无可用样本"));
        }
        row_channels_.push_back(ch.id);
        cmp_channel_->addItem(channel_text(static_cast<int>(i) + 1, ch), ch.id);
    }
    info_channels_->setText(QStringLiteral("通道数：%1").arg(file_info_.channel_count));
    if (!file_info_.channels.empty()) {
        info_sample_rate_->setText(
                QStringLiteral("采样速率：%1 Hz").arg(file_info_.channels.front().sample_rate_hz));
    }

    // 特征列表：项目可见子集优先；拿不到（未带项目号 / 目录缺失）回退注册表全集，
    // 并在列表顶部如实说明（不静默装成"这就是该项目的子集"）。
    std::vector<FeatureInfo> features = file_info_.visible_features;
    if (features.empty()) {
        features = full_feature_list();
        if (!features.empty()) {
            auto *note = new QListWidgetItem(QString::fromUtf8(str::kFeatureListFallback),
                                             feature_list_);
            note->setFlags(note->flags() & ~Qt::ItemIsEnabled);
        }
    }
    for (const FeatureInfo &f : features) {
        auto *item = new QListWidgetItem(f.label_zh, feature_list_);
        item->setData(Qt::UserRole, f.id);
        if (!f.unit.isEmpty()) {
            item->setToolTip(QStringLiteral("单位：%1").arg(f.unit));
        }
        row_features_.push_back(f.id);
    }
    cmp_channel_->setCurrentIndex(row_channels_.size() > 1 ? 1 : 0);
}

std::vector<FeatureInfo> AnalysisCompareDialog::full_feature_list() const
{
    std::vector<FeatureInfo> out;
    for (const application::FeatureMeta &meta : application::feature_registry()) {
        FeatureInfo f;
        f.id = static_cast<int>(meta.id.value);
        f.label_zh = QString::fromStdString(meta.display_label_zh);
        f.unit = QString::fromStdString(meta.unit);
        out.push_back(std::move(f));
    }
    return out;
}

QString AnalysisCompareDialog::status_text() const
{
    return status_ != nullptr ? status_->text() : QString();
}

int AnalysisCompareDialog::visible_plot_count() const
{
    int n = 0;
    if (feature_grid_ != nullptr) {
        n += feature_grid_->panel_count();
    }
    if (compare_source_ != nullptr) {
        n += compare_source_->panel_count();
    }
    if (compare_target_ != nullptr) {
        n += compare_target_->panel_count();
    }
    if (sample_grid_ != nullptr) {
        n += sample_grid_->panel_count();
    }
    return n;
}

int AnalysisCompareDialog::current_channel() const
{
    return current_channel_;
}

void AnalysisCompareDialog::recompute()
{
    // recompute 也会被信号槽直接调用（切通道/切特征），不能只靠 open_for 的 scope。
    dva::log::context scope_ctx;
    scope_ctx.module = "ui.analysis_window";
    scope_ctx.op = "recompute";
    const dva::log::ContextScope recompute_scope(scope_ctx);
    if (!has_file() || current_channel_ < 0 || current_feature_id_ <= 0) {
        return;
    }

    const ChannelInfo *info = nullptr;
    for (const ChannelInfo &ci : file_info_.channels) {
        if (ci.id == current_channel_) {
            info = &ci;
            break;
        }
    }
    if (info == nullptr || !info->analysable || info->sample_count <= 0) {
        const QString empty = QStringLiteral("%1（%2）")
                                      .arg(QString::fromUtf8(str::kAnalysisNoSamples))
                                      .arg(current_channel_);
        ui::CurvePanel blank;
        blank.title = QStringLiteral("时域图");
        blank.empty_text = empty;
        feature_grid_->set_grid(2, 2);
        feature_grid_->set_panel(0, 0, blank);
        sample_grid_->set_grid(1, 1);
        blank.title = QStringLiteral("原始数据");
        sample_grid_->set_panel(0, 0, blank);
        set_status(empty);
        return;
    }

    // 索引回显（起始/终止 % ↔ 点数；与旧 UCSourceArea 的换算同式）。
    // 这一步不依赖引擎，先画出来——用户拖滑块时立刻能看到点数变化。
    const auto total = static_cast<double>(info->sample_count);
    start_index_->setText(
            QString::number(static_cast<qlonglong>(total * start_pct_->value() / 100.0)));
    stop_index_->setText(
            QString::number(static_cast<qlonglong>(total * stop_pct_->value() / 100.0)));
    total_points_->setText(QStringLiteral("源数据长度(N)：%1").arg(info->sample_count));

    // ---- 发起异步计算（S1）----
    //
    // 同一份数据喂三块面板：源序列 + 特征四序列 + 频谱。工作流内部把两路引擎
    // 一起提交、等两个终态到齐才回调，所以这里不会出现"四张图先后闪"。
    if (workflow_ == nullptr) {
        return;
    }
    workflow_->cancel(current_job_);
    cancel_requested_ = false;
    set_phase(Phase::kComputing, QStringLiteral("正在计算特征与频谱…"));
    set_status(QString::fromUtf8(str::kAnalysisStatusComputing));
    compute_timer_.start();
    const quint64 gen = ++compute_gen_;
    current_job_ = workflow_->request_overview(
            current_channel_, l_spin_->value(), current_feature_id_, start_pct_->value(),
            stop_pct_->value(), this,
            [this, gen](JobHandle, OverviewSeries series) { on_overview_ready(gen, series); });
}

void AnalysisCompareDialog::on_overview_ready(quint64 gen, const OverviewSeries &series)
{
    if (gen != compute_gen_) {
        return; // 旧 gen：切通道/连点产生的过期结果，丢弃
    }
    set_phase(Phase::kIdle);
    if (cancel_requested_) {
        cancel_requested_ = false;
        return; // 用户已经按过取消，不画迟到的结果
    }
    render_overview(series);
}

void AnalysisCompareDialog::render_overview(const OverviewSeries &series)
{
    dva::log::context scope_ctx;
    scope_ctx.module = "ui.analysis_window";
    scope_ctx.op = "recompute";
    const dva::log::ContextScope recompute_scope(scope_ctx);

    const ChannelInfo *info = nullptr;
    for (const ChannelInfo &ci : file_info_.channels) {
        if (ci.id == current_channel_) {
            info = &ci;
            break;
        }
    }
    const QString unit = info != nullptr ? info->unit : QString();
    const ui::shell::SourceSeries &src = series.source;
    const ui::shell::FeatureAnalysisSeries &fa = series.feature;
    const ui::shell::SpectrumSeries &sp = series.spectrum;

    const QString feature_label = [&]() {
        const int row = feature_list_->currentRow();
        if (row >= 0 && row < static_cast<int>(row_features_.size())) {
            return feature_list_->item(row)->text();
        }
        return QStringLiteral("特征 %1").arg(current_feature_id_);
    }();

    ui::CurvePanel time_panel;
    time_panel.title = QStringLiteral("时域图");
    time_panel.x_label = QStringLiteral("时间(S)");
    time_panel.y_label =
            unit.isEmpty() ? QStringLiteral("幅值(Y)") : QStringLiteral("值 %1").arg(unit);
    if (src.ok) {
        ui::CurveSeries s;
        s.x = src.x_s;
        s.y = src.y;
        time_panel.series.push_back(std::move(s));
    } else {
        time_panel.empty_text = src.error;
    }

    ui::CurvePanel freq_panel;
    // 旧 WinForm 也标「幅值(dB)」（`FormRTA.cs:1473`），只写这四个字分不清
    // 「dB re 1 g」与「L2 归一化后的无量纲值」。基准随通道单位走：g / m/s^2 / mm/s，
    // 无量纲通道退成 1。详见 T-UI-023 证据与 `ADR-LOG-003` 的取证动机。
    const QString db_ref = unit.isEmpty() ? QStringLiteral("1") : unit;
    freq_panel.title = QStringLiteral("频域图（单边幅值谱）");
    freq_panel.x_label = QStringLiteral("频率(Hz)");
    freq_panel.y_label = QStringLiteral("幅值 dB（0 dB = 1 %1）").arg(db_ref);
    if (sp.ok) {
        ui::CurveSeries s;
        s.x = sp.freq_hz;
        s.y = sp.mag_db;
        freq_panel.series.push_back(std::move(s));
    } else {
        freq_panel.empty_text = sp.error;
    }

    ui::CurvePanel feature_panel;
    feature_panel.title = QStringLiteral("特征参数");
    feature_panel.x_label = QStringLiteral("时间(s)");
    feature_panel.y_label = QStringLiteral("值(Y)");
    if (fa.ok) {
        ui::CurveSeries s;
        s.x = fa.time_series;
        s.y = fa.feature;
        feature_panel.series.push_back(std::move(s));
    } else {
        feature_panel.empty_text = fa.error;
    }

    ui::CurvePanel trend_panel;
    trend_panel.title = QStringLiteral("特征参数预测");
    trend_panel.x_label = QStringLiteral("时间(s)");
    trend_panel.y_label = QStringLiteral("值(Y)");
    if (fa.ok) {
        ui::CurveSeries s;
        s.x = fa.time_trends;
        s.y = fa.feature_trends;
        trend_panel.series.push_back(std::move(s));
    } else {
        trend_panel.empty_text = fa.error;
    }

    feature_grid_->set_grid(2, 2);
    feature_grid_->set_panel(0, 0, time_panel);
    feature_grid_->set_panel(0, 1, freq_panel);
    feature_grid_->set_panel(1, 0, feature_panel);
    feature_grid_->set_panel(1, 1, trend_panel);

    // ---- 四张面板各写一条「这张图怎么画出来的」事实 ----
    // 2026-11-10 频域图差异调查缺的就是这一层：只有 event 名，事后还原不出
    // 纵坐标口径、取数点数与范围。`feature_id` 取注册表 id（不是列表行号），
    // `ordinate_unit` 取 `FeatureMeta::unit`（35 项分 5 类），均不硬编码。
    const qint64 analysis_ms = compute_timer_.elapsed();
    const application::FeatureMeta *meta = application::find_feature(
            application::FeatureId(static_cast<std::uint32_t>(current_feature_id_)));
    const QString feature_unit =
            meta != nullptr ? QString::fromStdString(meta->unit) : QStringLiteral("unknown");
    CurveEventFacts facts;
    facts.n = fa.n;
    facts.fs_hz = info->sample_rate_hz;
    facts.start_ratio = start_pct_->value();
    facts.stop_ratio = stop_pct_->value();
    facts.file = row_.display_name;
    facts.elapsed_ms = analysis_ms;

    // 只在特征计算成功时写曲线事件。失败路径的 `compute_failed` 在下方早退，
    // 若这里照常发「面板曲线已生成」，日志会声称一张空面板被画出来了（D-11）。
    if (fa.ok) {
        facts.panel = "time";
        // 时域图是**整通道** min/max 包络，不是前 5 万点。这里若沿用 fa.n 会把
        // 「时域图只用了 5 万点」写成事实，正是 2026-11-10 调查里最该避免的口径含糊。
        // 与 `offline.source_series` 的 `source_points` 同值，两条日志可互相印证。
        facts.n = src.sample_count;
        facts.op_id = "source.series";
        facts.feature_id = 0;
        facts.ordinate_unit = unit.isEmpty() ? QStringLiteral("1") : unit;
        facts.ordinate_transform = "raw-minmax-envelope";
        facts.declared_baseline_op = "n/a";
        facts.x = time_panel.series.empty() ? nullptr : &time_panel.series.front().x;
        facts.y = time_panel.series.empty() ? nullptr : &time_panel.series.front().y;
        emit_curve_event(facts);

        facts.panel = "freq";
        facts.n = fa.n; // 频谱/特征/趋势三面板都用区间切片后的分析点数（<= 50000）
        facts.op_id = "spectrum.bode";
        facts.ordinate_unit = QStringLiteral("dB");
        facts.ordinate_transform = "20log10(2|FFT|/N)";
        facts.declared_baseline_op = "m2c::plotfft_f";
        facts.x = freq_panel.series.empty() ? nullptr : &freq_panel.series.front().x;
        facts.y = freq_panel.series.empty() ? nullptr : &freq_panel.series.front().y;
        emit_curve_event(facts);

        facts.panel = "feature";
        facts.op_id = "feature.analysis";
        facts.feature_id = current_feature_id_;
        facts.ordinate_unit = feature_unit;
        facts.ordinate_transform = "feature.analysis";
        facts.declared_baseline_op = "n/a";
        facts.x = feature_panel.series.empty() ? nullptr : &feature_panel.series.front().x;
        facts.y = feature_panel.series.empty() ? nullptr : &feature_panel.series.front().y;
        emit_curve_event(facts);

        facts.panel = "trend";
        facts.ordinate_transform = "feature.trends";
        facts.x = trend_panel.series.empty() ? nullptr : &trend_panel.series.front().x;
        facts.y = trend_panel.series.empty() ? nullptr : &trend_panel.series.front().y;
        emit_curve_event(facts);
    }

    ui::CurvePanel sample_panel;
    sample_panel.title = QStringLiteral("原始数据（约 %1 点）").arg(src.sample_count);
    sample_panel.x_label = QStringLiteral("时间(S)");
    sample_panel.y_label =
            unit.isEmpty() ? QStringLiteral("值") : QStringLiteral("值 %1").arg(unit);
    if (src.ok) {
        ui::CurveSeries s;
        s.x = src.x_s;
        s.y = src.y;
        sample_panel.series.push_back(std::move(s));
    } else {
        sample_panel.empty_text = src.error;
    }
    sample_grid_->set_grid(1, 1);
    sample_grid_->set_panel(0, 0, sample_panel);

    // 对比分析页同步刷新原信号列（对比信号列等"对比"按钮）。
    //
    // **直接复用刚算出来的三件套**，不再发第二次请求：这一列要的就是
    // "当前通道 × 当前区间 × 当前特征"，与首屏完全同参——重算一遍既慢，
    // 又可能因为引擎两次结果不完全一致而出现"同一个通道两张图不一样"。
    render_column(compare_source_, src, fa);
    compare_target_->set_grid(3, 1);
    ui::CurvePanel blank;
    blank.title = QStringLiteral("时域图");
    blank.empty_text = QStringLiteral("点「%1」开始对比").arg(QString::fromUtf8(str::kBtnCompare));
    compare_target_->set_panel(0, 0, blank);
    blank.title = QStringLiteral("特征参数");
    compare_target_->set_panel(1, 0, blank);
    blank.title = QStringLiteral("特征参数预测");
    compare_target_->set_panel(2, 0, blank);

    if (!fa.ok) {
        // 特征失败的事实必须上状态行（不只藏在面板空态里）——C5 的判据。
        set_status(QStringLiteral("特征分析失败：%1").arg(fa.error));
        const QByteArray reason = fa.error.toUtf8();
        dva::log::write(
                dva::log::level::warn, "ui", "analysis.window.compute_failed", "特征分析失败",
                std::array<dva::log::kv, 6>{
                        {
                                dva::log::kv_text("file",
                                                  dva::log::scrub_path(row_.display_name.c_str())),
                                dva::log::kv_int("channel", current_channel_),
                                dva::log::kv_int("feature_id", current_feature_id_),
                                dva::log::kv_text("panel", "feature"),
                                dva::log::kv_text("reason", reason.constData()),
                                dva::log::kv_int("analysis_ms", compute_timer_.elapsed()),
                        } }
                        .data(),
                6);
        return;
    }
    const QString cap_note = fa.n >= kAnalysisCapPoints
            ? QStringLiteral(" · 分析前 %1 点").arg(kAnalysisCapPoints)
            : QString();
    set_status(QStringLiteral("%1 · %2 · 分析时间 %3 ms · 特征「%4」 · 分段 %5%6")
                       .arg(QString::fromUtf8(str::kAnalysisStatusIdle), load_note())
                       .arg(compute_timer_.elapsed())
                       .arg(feature_label)
                       .arg(fa.l_used, 0, 'f', 0)
                       .arg(cap_note));
    dva::log::write(
            dva::log::level::info, "ui", "analysis.window.computed", "特征分析完成",
            std::array<dva::log::kv, 7>{
                    {
                            dva::log::kv_int("channel", current_channel_),
                            dva::log::kv_int("feature_id", current_feature_id_),
                            dva::log::kv_text("file",
                                              dva::log::scrub_path(row_.display_name.c_str())),
                            dva::log::kv_int("analysis_ms", compute_timer_.elapsed()),
                            dva::log::kv_real("l", fa.l_used),
                            dva::log::kv_int("n", static_cast<std::int64_t>(fa.n)),
                            dva::log::kv_int("panel_count", visible_plot_count()),
                    } }
                    .data(),
            7);
}

void AnalysisCompareDialog::render_column(ui::CurvePanelGrid *target,
                                          const ui::shell::SourceSeries &src,
                                          const ui::shell::FeatureAnalysisSeries &fa)
{
    ui::CurvePanel time_panel;
    time_panel.title = QStringLiteral("时域图");
    time_panel.x_label = QStringLiteral("时间(S)");
    time_panel.y_label = QStringLiteral("幅值(Y)");
    if (src.ok) {
        ui::CurveSeries s;
        s.x = src.x_s;
        s.y = src.y;
        time_panel.series.push_back(std::move(s));
    } else {
        time_panel.empty_text = src.error;
    }
    ui::CurvePanel feature_panel;
    feature_panel.title = QStringLiteral("特征参数");
    feature_panel.x_label = QStringLiteral("时间(s)");
    feature_panel.y_label = QStringLiteral("值(Y)");
    if (fa.ok) {
        ui::CurveSeries s;
        s.x = fa.time_series;
        s.y = fa.feature;
        feature_panel.series.push_back(std::move(s));
    } else {
        feature_panel.empty_text = fa.error;
    }
    ui::CurvePanel trend_panel;
    trend_panel.title = QStringLiteral("特征参数预测");
    trend_panel.x_label = QStringLiteral("时间(s)");
    trend_panel.y_label = QStringLiteral("值(Y)");
    if (fa.ok) {
        ui::CurveSeries s;
        s.x = fa.time_trends;
        s.y = fa.feature_trends;
        trend_panel.series.push_back(std::move(s));
    } else {
        trend_panel.empty_text = fa.error;
    }
    target->set_grid(3, 1);
    target->set_panel(0, 0, time_panel);
    target->set_panel(1, 0, feature_panel);
    target->set_panel(2, 0, trend_panel);
}

void AnalysisCompareDialog::run_compare()
{
    if (!has_file()) {
        return;
    }
    const bool by_channel = channel_mode_->isChecked();
    int target_channel = current_channel_;
    double start = start_pct_->value();
    double stop = stop_pct_->value();
    if (by_channel) {
        const int row = cmp_channel_->currentIndex();
        if (row < 0 || row >= static_cast<int>(row_channels_.size())) {
            set_status(QStringLiteral("请先选择对比通道"));
            return;
        }
        target_channel = row_channels_[static_cast<std::size_t>(row)];
        if (target_channel == current_channel_) {
            set_status(QString::fromUtf8(str::kAnalysisCompareHint));
            return;
        }
    } else {
        start = cmp_start_pct_->value();
        stop = cmp_stop_pct_->value();
        if (start >= stop) {
            set_status(QStringLiteral("对比时间段非法（起始 ≥ 终止）"));
            return;
        }
    }
    set_status(QString::fromUtf8(str::kAnalysisStatusComputing));
    // 原信号列 = 当前通道当前区间；对比信号列 = 第二通道（通道间）或同通道另一
    // 时间段（时间段内）。纯并排目视，无差值计算（旧 FormRTA.cs:1953-1963 同构）。
    //
    // 两列**各自异步**：它们不共享数据，没必要 join——谁先算完先画，用户看到的是
    // "一列一列出来"，而不是"等最慢的那列"。原信号列若与首屏同参，会被下面的
    // 缓存直接命中（S2 之后）。
    tabs_->setCurrentIndex(1);
    if (workflow_ == nullptr) {
        return;
    }
    column_pending_ = 2;
    const quint64 gen = ++column_gen_;

    workflow_->cancel(column_jobs_[0]);
    column_jobs_[0] = workflow_->request_column(
            current_channel_, l_spin_->value(), current_feature_id_, start_pct_->value(),
            stop_pct_->value(), this,
            [this, gen](JobHandle, SourceSeries src, FeatureAnalysisSeries fa) {
                on_column_ready(gen, 0, src, fa);
            });

    workflow_->cancel(column_jobs_[1]);
    column_jobs_[1] = workflow_->request_column(
            target_channel, l_spin_->value(), current_feature_id_, start, stop, this,
            [this, gen](JobHandle, SourceSeries src, FeatureAnalysisSeries fa) {
                on_column_ready(gen, 1, src, fa);
            });
}

void AnalysisCompareDialog::on_column_ready(quint64 gen, int slot, const SourceSeries &src,
                                            const FeatureAnalysisSeries &fa)
{
    // 旧 gen（用户又点了一次对比 / 换了文件）整组丢弃；否则按 slot 画到对应列。
    if (gen != column_gen_ || slot < 0 || slot > 1) {
        return;
    }
    column_jobs_[slot] = JobHandle{};
    render_column(slot == 0 ? compare_source_ : compare_target_, src, fa);
    if (column_pending_ > 0) {
        --column_pending_;
    }
    if (column_pending_ == 0) {
        set_status(QString::fromUtf8(str::kAnalysisStatusIdle));
    }
}

void AnalysisCompareDialog::set_status(const QString &text)
{
    status_->setText(text);
}

} // namespace shell
} // namespace ui
} // namespace dva
