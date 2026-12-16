// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 离线分析页的实现（S4a-2）

#include "OfflinePage.h"

#include "AnalysisCompareDialog.h"
#include "DvaPreviewDialog.h"
#include "DvaWidgets.h"
#include "MethodCardWidget.h"
#include "Strings.h"
#include "dva/platform/Log.h"

#include "ElaComboBox.h"
#include "ElaPushButton.h"
#include "ElaTheme.h"

#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QShowEvent>
#include <QVBoxLayout>

namespace dva {
namespace ui {
namespace shell {
namespace {

QColor theme_color(ElaThemeType::ThemeColor c)
{
    return eTheme->getThemeColor(eTheme->getThemeMode(), c);
}

QLabel *hint(const QString &text, QWidget *parent)
{
    auto *l = new QLabel(text, parent);
    l->setWordWrap(true);
    l->setStyleSheet(QStringLiteral("font-size: 12px; color: %1;")
                             .arg(theme_color(ElaThemeType::BasicDetailsText).name()));
    return l;
}

/// 文件选择的默认实现（起始目录由调用方传入——设置页配置的
/// 「本地数据文件夹」；测试经 `set_file_picker` 换成脚本化实现）。
QString default_file_picker(QWidget *parent, const QString &caption, const QString &start_dir)
{
    return QFileDialog::getOpenFileName(
            parent, caption, start_dir,
            QStringLiteral("试验数据 (*.dxd *.dxz *.dvc);;所有文件 (*)"));
}

OfflinePage::FilePicker g_file_picker = &default_file_picker;

/// 分组标题行：标题 + 项数（原型 "图谱分析方法（11 项）"）+ 右侧说明。
QWidget *group_header(const QString &title, int count, const QString &hint_text, QWidget *parent)
{
    auto *w = new QWidget(parent);
    auto *row = new QHBoxLayout(w);
    row->setContentsMargins(0, 8, 0, 0);
    row->setSpacing(8);

    auto *caption = new QLabel(QStringLiteral("%1（%2 项）").arg(title).arg(count), w);
    caption->setStyleSheet(QStringLiteral("font-size: 15px; font-weight: 600; color: %1;")
                                   .arg(theme_color(ElaThemeType::BasicText).name()));
    row->addWidget(caption);
    row->addStretch(1);
    if (!hint_text.isEmpty()) {
        row->addWidget(hint(hint_text, w));
    }
    return w;
}

} // namespace

OfflinePage::OfflinePage(ShellContext &ctx, QWidget *parent) : DvaPageBase(ctx, parent)
{
    setHeader(str::kOfflineEyebrow, str::kOfflineTitle, str::kOfflineSubtitle);

    // ---- 试验项目下拉（设计 D-1/D-3：导入前必须选项目）----
    //
    // 一个导入批次一个项目：这里的当前选中项就是下一批导入的归属。
    // 载入后归属冻结在文件上（FileInfo::test_item_*），切下拉只影响**下一次**导入。
    test_item_combo_ = new ElaComboBox(this);
    test_item_combo_->setMinimumContentsLength(18);
    test_item_combo_->addItem(QStringLiteral("请选择试验项目"), -1);
    for (const ShellContext::TestItemEntry &e : ctx_.test_items()) {
        test_item_combo_->addItem(e.name, e.index);
        test_item_combo_->setItemData(test_item_combo_->count() - 1, e.id, Qt::ToolTipRole);
    }
    actionsLayout()->addWidget(new QLabel(QStringLiteral("试验项目"), this));
    actionsLayout()->addWidget(test_item_combo_);
    connect(test_item_combo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int) {
                // 没选项目就禁浏览——"未选项目导入"在入口就被拦住（设计 §9 第一行）。
                const bool picked = test_item_combo_->currentData().toInt() >= 0;
                if (browse_btn_ != nullptr) {
                    browse_btn_->setEnabled(picked);
                }
                if (!picked) {
                    set_status(QStringLiteral("请先选择试验项目，再载入文件"));
                } else {
                    set_status(QString());
                }
            });

    // 页头只剩"浏览文件…"——"提交分析"去掉了，分析在双击卡片后的窗口里进行。
    browse_btn_ = new ElaPushButton(QString::fromUtf8(str::kBrowseFile), this);
    browse_btn_->setEnabled(false); // 未选项目：入口禁用（§9：未选项目导入 → 拒绝）
    actionsLayout()->addWidget(browse_btn_);

    // ---- 文件卡：选中后显示真实事实（通道数/点数/采样率），不是占位
    auto *file_card = new DvaCard(QStringLiteral("文件"), this);
    file_label_ = hint(QString::fromUtf8(str::kNoFileSelected), file_card);
    file_card->bodyLayout()->addWidget(file_label_);
    contentLayout()->addWidget(file_card);

    // ---- 图谱分析方法（11 项）
    contentLayout()->addWidget(
            group_header(QString::fromUtf8(str::kGroupSpectrum),
                         static_cast<int>(method_card_count(MethodGroup::kSpectrum)),
                         QString::fromUtf8(str::kGroupSpectrumHint), this));
    build_group(MethodGroup::kSpectrum, 3);

    // ---- 信号处理方法（5 项）
    contentLayout()->addWidget(
            group_header(QString::fromUtf8(str::kGroupSignal),
                         static_cast<int>(method_card_count(MethodGroup::kSignal)),
                         QString::fromUtf8(str::kGroupSignalHint), this));
    build_group(MethodGroup::kSignal, 2);

    status_label_ = hint(QString(), this);
    contentLayout()->addWidget(status_label_);

    connect(browse_btn_, &ElaPushButton::clicked, this, [this]() {
        // 起始目录固定为系统设置里的「本地数据文件夹」——离线分析要
        // 优先从已有实验项目的归档里挑文件，不能落在 Qt 记忆的"上一次目录"。
        // 未配置或目录不存在时回退为空（交 Qt 默认行为），不把坏路径丢给对话框。
        QString start_dir;
        if (ISettingsPanel *panel = ctx_.settings_panel()) {
            const QString configured = panel->view().data_local_dir;
            if (!configured.isEmpty() && QFileInfo(configured).isDir()) {
                start_dir = configured;
            }
        }
        const QString path = g_file_picker(this, QString::fromUtf8(str::kBrowseFile), start_dir);
        if (!path.isEmpty()) {
            load_file(path);
        }
    });
}

OfflinePage::~OfflinePage() = default;

void OfflinePage::set_file_picker(FilePicker picker)
{
    g_file_picker = picker != nullptr ? picker : &default_file_picker;
}

void OfflinePage::showEvent(QShowEvent *event)
{
    DvaPageBase::showEvent(event);
    refresh_backend_state();
}

void OfflinePage::refresh_backend_state()
{
    for (const MethodCard &card : kMethodCards) {
        const auto it = cards_.find(card.op_id);
        if (it == cards_.end()) {
            continue;
        }
        const bool backend = ctx_.has_backend(card.op_id);
        it->second->setEnabled(backend);
        it->second->setToolTip(
                backend ? QString()
                        : QStringLiteral("%1 — %2").arg(QString::fromLatin1(card.op_id),
                                                        QString::fromUtf8(str::kEmptyNoEngine)));
        if (!backend && selected_op_ == card.op_id) {
            // 选中的卡变灰了：取消选中，否则"选中但不可用"是个自相矛盾的状态。
            it->second->set_selected(false);
            selected_op_.clear();
        }
    }
}

void OfflinePage::build_group(MethodGroup group, int cols)
{
    auto *grid = new QGridLayout();
    grid->setContentsMargins(0, 0, 0, 0);
    grid->setHorizontalSpacing(12);
    grid->setVerticalSpacing(12);

    int index = 0;
    for (const MethodCard &card : kMethodCards) {
        if (card.group != group) {
            continue;
        }
        auto *w = new MethodCardWidget(QString::fromUtf8(card.title), QString::fromUtf8(card.desc),
                                       QString::fromLatin1(card.op_id), this);
        const bool backend = ctx_.has_backend(card.op_id);
        w->setEnabled(backend);
        if (!backend) {
            w->setToolTip(QStringLiteral("%1 — %2").arg(QString::fromLatin1(card.op_id),
                                                        QString::fromUtf8(str::kEmptyNoEngine)));
        }
        connect(w, &MethodCardWidget::clicked, this,
                [this](const QString &op) { select_method(op.toStdString()); });
        connect(w, &MethodCardWidget::double_clicked, this,
                [this](const QString &op) { open_method(op.toStdString()); });
        grid->addWidget(w, index / cols, index % cols);
        cards_[card.op_id] = w;
        ++index;
    }
    // 列等宽：卡片随窗口拉伸（原型 3 列 / 2 列）。
    for (int c = 0; c < cols; ++c) {
        grid->setColumnStretch(c, 1);
    }
    contentLayout()->addLayout(grid);
}

int OfflinePage::card_count() const
{
    return static_cast<int>(cards_.size());
}

bool OfflinePage::card_enabled(const std::string &op_id) const
{
    const auto it = cards_.find(op_id);
    return it != cards_.end() && it->second->isEnabled();
}

void OfflinePage::set_status(const QString &text, bool error)
{
    status_label_->setText(text);
    status_label_->setStyleSheet(
            QStringLiteral("font-size: 12px; color: %1;")
                    .arg(error ? status_colors(StatusKind::kDanger,
                                               eTheme->getThemeMode() == ElaThemeType::Dark)
                                         .fg.name()
                               : theme_color(ElaThemeType::BasicDetailsText).name()));
}

bool OfflinePage::select_method(const std::string &op_id)
{
    const auto it = cards_.find(op_id);
    if (it == cards_.end() || !it->second->isEnabled()) {
        return false;
    }
    // 单选：先把所有卡置为未选，再点亮这一张（原型 `.method-card.active`）。
    for (auto &kv : cards_) {
        kv.second->set_selected(false);
    }
    it->second->set_selected(true);
    selected_op_ = op_id;
    set_status(QString());
    return true;
}

bool OfflinePage::load_file(const QString &path)
{
    IOfflineWorkflow *wf = ctx_.offline_workflow();
    if (wf == nullptr) {
        // D-14 第一态：服务未装配。**不是**"文件打不开"。
        set_status(QString::fromUtf8(str::kServiceNotAssembled), true);
        return false;
    }
    // 载入时把**当前下拉值**一并冻结进这一次导入（D-3）；载入之后文件归属
    // 不再跟随下拉变化——切下拉只作用于下一次导入。
    const FileInfo info = wf->load_file(path, test_item_combo_->currentData().toInt());
    if (!info.ok) {
        const dva::log::kv fields[] = { dva::log::kv_text("code", "load_failed"),
                                        dva::log::kv_int("test_item_index",
                                                         test_item_combo_->currentData().toInt()) };
        dva::log::write(dva::log::level::warn, "ui", "offline.file.load_failed",
                        info.error.toUtf8().constData(), fields, 2);
        has_file_ = false;
        sample_rate_hz_ = 0.0;
        file_info_ = FileInfo{};
        file_label_->setText(
                QStringLiteral("%1：%2").arg(QString::fromUtf8(str::kFileOpenFailed), info.error));
        set_status(info.error, true);
        return false;
    }
    const dva::log::kv fields[] = {
        dva::log::kv_int("channels", static_cast<std::int64_t>(info.channel_count)),
        dva::log::kv_int("test_item_index", test_item_combo_->currentData().toInt())
    };
    dva::log::write(dva::log::level::info, "ui", "offline.file.loaded", "离线文件载入完成", fields,
                    2);
    has_file_ = true;
    file_info_ = info;
    sample_rate_hz_ = info.sample_rate_hz;
    // 显示**真实事实**（解析结果），不是文件大小之类的猜测。
    // 项目显示的是**载入时点的快照名**（info.test_item_name），不是当前下拉——
    // 这就是"每行从自身不可变上下文显示"的最小实现。
    QString project_text = QStringLiteral("—");
    if (info.test_item_index >= 0) {
        project_text = info.test_item_name.isEmpty()
                ? QStringLiteral("项目 %1").arg(info.test_item_index)
                : info.test_item_name;
    }
    file_label_->setText(QStringLiteral("%1 · %2 通道 · %3 点 · %4 Hz · 项目：%5")
                                 .arg(info.display_name)
                                 .arg(info.channel_count)
                                 .arg(static_cast<qlonglong>(info.sample_count))
                                 .arg(info.sample_rate_hz)
                                 .arg(project_text));
    set_status(QString());
    return true;
}

bool OfflinePage::open_method(const std::string &op_id)
{
    if (!has_file_) {
        set_status(QString::fromUtf8(str::kNeedFileFirst), true);
        return false;
    }
    if (!select_method(op_id)) {
        return false; // 无后端的卡：双击也不进（D-10）
    }

    // ---- 「特征分析与对比」= 源数据页「最近文件·详情」打开的那一扇窗 ----
    //
    // 旧 WinForms `FormOfflineFeature` 本来就是三个 tab（特征分析 4 图 / 对比分析
    // 6 图 / 取样数据），`DvaPreviewDialog` 只复刻了第一页的单算子图，对比页与取样
    // 页一直是空态（`ANALYSIS-WINDOW-REDESIGN.md` §9 的已知缺口）。
    // `AnalysisCompareDialog` 已把三页完整重制，所以这张卡不再走 16 窗布局表。
    //
    // 用 `open_loaded` 而不是「详情」的 `open_for(FileRow)`：文件在本页已经导入并
    // 解析过，再走只读解析会多读一次 109 MB，还会把工作流重新绑到不带试验项目
    // 归属的查看态 Run 上（之后同页再开别的算子会丢项目上下文）。
    if (op_id == "feature.analysis") {
        IOfflineWorkflow *wf = ctx_.offline_workflow();
        if (wf == nullptr) {
            set_status(QString::fromUtf8(str::kServiceNotAssembled), true);
            return false;
        }
        if (dialog_ != nullptr) {
            dialog_->hide(); // 一次只留一扇分析窗，别让单算子窗压在后面
        }
        AnalysisCompareDialog::show_window(compare_dialog_, this)->open_loaded(file_info_, wf);
        set_status(QString());
        return true;
    }

    if (compare_dialog_ != nullptr) {
        compare_dialog_->hide();
    }

    // 找到卡片上的标题与说明（分析窗口的页头要跟卡片一致）
    QString title = QString::fromStdString(op_id);
    QString desc;
    for (const MethodCard &c : kMethodCards) {
        if (op_id == c.op_id) {
            title = QString::fromUtf8(c.title);
            desc = QString::fromUtf8(c.desc);
            break;
        }
    }

    if (dialog_ == nullptr) {
        dialog_ = new DvaPreviewDialog(this);
    }
    dialog_->open_for(title, desc, op_id, ctx_.offline_workflow(), ctx_.plot_bindings(),
                      sample_rate_hz_, &file_info_);
    dialog_->show();
    return true;
}

} // namespace shell
} // namespace ui
} // namespace dva
