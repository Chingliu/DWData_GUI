// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果记录页的实现。见头文件的"为什么没有过滤维度"。

#include "ResultsPage.h"

#include "ResultDetailDialog.h"

#include <QComboBox>
#include <QHBoxLayout>
#include <QLineEdit>
#include <QPushButton>

#include "DvaDateTimeField.h"
#include "DvaWidgets.h"
#include "Strings.h"
#include "dva/platform/Log.h"

#include "ElaPushButton.h"
#include "ElaTableView.h"
#include "ElaTheme.h"

#include <QDateTime>
#include <QFontMetrics>
#include <QGridLayout>
#include <QHeaderView>
#include <QLabel>
#include <QModelIndex>
#include <QScrollArea>
#include <QScrollBar>
#include <QSizePolicy>
#include <QStandardItemModel>
#include <QTableView>
#include <QVBoxLayout>

namespace dva {
namespace ui {
namespace shell {
namespace {

QColor theme_color(ElaThemeType::ThemeColor c)
{
    return eTheme->getThemeColor(eTheme->getThemeMode(), c);
}

QLabel *hint_label(const QString &text, QWidget *parent)
{
    auto *label = new QLabel(text, parent);
    label->setWordWrap(true);
    label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    label->setStyleSheet(QStringLiteral("font-size: 13px; color: %1;")
                                 .arg(theme_color(ElaThemeType::BasicDetailsText).name()));
    return label;
}

/// 磁盘占用的人读形态。**只用于显示**，判断一律用字节数（`ResultRow::bytes`）。
QString human_bytes(std::uint64_t bytes)
{
    const double mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
    if (mb >= 1.0) {
        return QStringLiteral("%1 MB").arg(mb, 0, 'f', 1);
    }
    return QStringLiteral("%1 KB").arg(static_cast<double>(bytes) / 1024.0, 0, 'f', 0);
}

/// 标签文字按像素宽度中部省略。用于卡片头里的目录路径：路径可以很长，
/// 而 `QLabel` 的 `minimumSizeHint()` 等于整段文字的宽度——不省略的话，
/// 一条 `D:/very/long/path/results` 就能把整张卡的最小宽度撑到窗口之外，
/// 而 `ElaScrollPage` 的横向滚动条是关掉的，超出部分直接被裁掉。
QString elided_middle(const QLabel *label, const QString &text, int max_px)
{
    if (label == nullptr) {
        return text;
    }
    return label->fontMetrics().elidedText(text, Qt::ElideMiddle, max_px);
}

std::string signature_of(const std::vector<ResultRow> &rows, const ResultCatalogStatus &status)
{
    std::string sig;
    sig += status.directory.toStdString();
    sig += status.indexed ? 'I' : 'N';
    sig += status.error_code.toStdString();
    sig += ':';
    for (const ResultRow &r : rows) {
        sig += std::to_string(r.id);
        sig += '/';
    }
    return sig;
}

} // namespace

ResultsPage::ResultsPage(ShellContext &ctx, QWidget *parent) : DvaPageBase(ctx, parent)
{
    setHeader(str::kResultsEyebrow, str::kResultsTitle, str::kResultsSubtitle);
    // 表格型页面：表格跟着窗口长高（2026-12-01 用户反馈：别处内容都装得进窗口，
    // 只有结果记录要拖，且大半屏在窗口外）。高度靠这里，宽度靠下面两处约束
    // （过滤条不按候选值定宽、表格列宽按剩余空间分配）。
    setContentFillsHeight(true);

    auto *rebuild = new ElaPushButton(QString::fromUtf8(str::kRebuildIndex), this);
    actionsLayout()->addWidget(rebuild);
    connect(rebuild, &ElaPushButton::clicked, this, [this]() { rebuild_and_refresh(); });

    auto *stats = new QGridLayout();
    stats->setContentsMargins(0, 0, 0, 0);
    stats->setHorizontalSpacing(16);
    stat_count_ = new DvaStatCard(QString::fromUtf8(str::kStatResultCount), this);
    stat_bad_ = new DvaStatCard(QString::fromUtf8(str::kStatBadFiles), this);
    stat_count_->setShadowEnabled(true);
    stat_bad_->setShadowEnabled(true);
    stats->addWidget(stat_count_, 0, 0);
    stats->addWidget(stat_bad_, 0, 1);
    contentLayout()->addLayout(stats);

    auto *filter_card = new DvaCard(QString::fromUtf8("过滤"), this);
    // 「应用」放卡片头右侧：条件区改成三行网格后，按钮留在最后一行会把
    // 第三行（两个起止时间）挤窄，而它是这张卡唯一要点的东西——放头上一直可见。
    f_apply_ = new QPushButton(QStringLiteral("应用"), filter_card);
    f_apply_->setObjectName(QStringLiteral("filter_apply"));
    connect(f_apply_, &QPushButton::clicked, this, [this]() { apply_filter(); });
    filter_card->headerLayout()->addWidget(f_apply_);
    build_filter_bar(filter_card);
    contentLayout()->addWidget(filter_card);

    auto *card = new DvaCard(QString::fromUtf8(str::kCardResultList), this);
    dir_tag_ = new DvaTag(QString::fromUtf8(str::kNotAvailable), StatusKind::kNeutral, card);
    // 目录路径在头上，只做提示：给个上限，不让它决定整页最小宽度（见 elided_middle）。
    dir_tag_->setMaximumWidth(340);
    card->headerLayout()->addWidget(dir_tag_);

    // 12 列：0 结果 1 项目 2 方法 3 数据集 4 文件 5 通道 6 来源 7 试验员
    // 8 输出 9 特征 10 完成时间 11 大小。
    //
    // **没有引擎列**（2026-12-01 用户要求）：`org.dva.engine.m2c` 对读表的人
    // 没有信息量，需要时在双击打开的结果明细里看。删掉它同时把宽度让给
    // 项目/文件两列——这两列才是名字会长的列。
    //
    // "未记录" 与 "—" 分开：前者是写入时没记，后者是不适用/无归属。
    model_ = new QStandardItemModel(0, 12, card);
    model_->setHorizontalHeaderLabels(
            { QStringLiteral("结果"), QStringLiteral("项目"), QStringLiteral("方法"),
              QStringLiteral("数据集"), QStringLiteral("文件"), QStringLiteral("通道"),
              QStringLiteral("来源"), QStringLiteral("试验员"), QStringLiteral("输出"),
              QStringLiteral("特征"), QStringLiteral("完成时间"), QStringLiteral("大小") });
    auto *table = new ElaTableView(card);
    table_ = table;
    table->setModel(model_);
    // 双击打开明细：元信息 + 特征 t/value 序列 + 可选 35 列透视。
    // 没有装配明细服务时如实说"未装配"，不把服务缺失伪装成"这条结果没有特征"。
    connect(table, &QTableView::doubleClicked, this, [this](const QModelIndex &index) {
        if (!index.isValid() || index.row() < 0
            || index.row() >= static_cast<int>(rows_.size())) {
            return;
        }
        application::IFeatureQuery *query = ctx_.feature_query();
        if (query == nullptr) {
            hint_->setText(QStringLiteral("结果明细服务未装配——不是这条结果没有特征数据"));
            hint_->setVisible(true);
            return;
        }
        auto *dialog = new ResultDetailDialog(rows_[static_cast<std::size_t>(index.row())],
                                              query, this);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->show();
    });
    table->setAlternatingRowColors(true);
    table->verticalHeader()->setVisible(false);
    table->setWordWrap(false); // 长名字靠 tooltip，不靠换行撑高行
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    table->setMinimumHeight(240);

    // 列宽（2026-12-01 用户反馈：项目/文件被截断、整页横向溢出）：
    //   * 项目、文件是**唯一会长的列**，给 Stretch 平分剩余宽度——窗口越宽它们越宽；
    //   * 其余是定长事实，给固定宽度，不跟着窗口抖动（与源数据页"最近文件"同一套）；
    //   * `setStretchLastSection(false)`：最后一列是"大小"，让它跟着变宽会把
    //     定长列排得歪歪扭扭。
    // Qt 5.10 起默认最小列宽是 15（R-061）；这里给 56 是为了让 Stretch 两列
    // 在窄窗口下不被压成 0——宁可出横向滚动条，也不要一列名字看不见。
    auto *header = table->horizontalHeader();
    header->setMinimumSectionSize(56);
    header->setSectionResizeMode(QHeaderView::Interactive);
    header->setStretchLastSection(false);
    header->setSectionResizeMode(1, QHeaderView::Stretch); // 项目
    header->setSectionResizeMode(4, QHeaderView::Stretch); // 文件
    // 名字类列左对齐：居中的长名字被截时两端都缺字，读不出是哪个文件。
    //
    // **不要加 `setTextElideMode()`**：`ElaTableView` 装的是自己的 `QProxyStyle`，
    // 它的 `CE_ItemViewItem` 直接用 `painter->drawText(rect, align, text)` 画文字，
    // 既不查 `textElideMode` 也不画省略号——写上去只会让人以为截断有提示。
    // 所以截断的兜底是 tooltip（每格都有完整内容），不是省略号。
    table->setColumnWidth(0, 60); // 结果
    table->setColumnWidth(2, 120); // 方法
    table->setColumnWidth(3, 64); // 数据集
    table->setColumnWidth(5, 48); // 通道
    table->setColumnWidth(6, 68); // 来源
    table->setColumnWidth(7, 76); // 试验员
    table->setColumnWidth(8, 48); // 输出
    table->setColumnWidth(9, 48); // 特征
    table->setColumnWidth(10, 100); // 完成时间
    table->setColumnWidth(11, 64); // 大小
    for (int column : { 0, 2, 3, 5, 6, 7, 8, 9, 10, 11 }) {
        header->setSectionResizeMode(column, QHeaderView::Fixed);
    }
    card->bodyLayout()->addWidget(table);

    // 空态/失败提示放在表下：0 行时它是唯一的信息来源，有行时隐藏。
    hint_ = hint_label(QString(), card);
    card->bodyLayout()->addWidget(hint_);
    // 表格卡吃掉剩余高度（配合 `setContentFillsHeight(true)`）。
    contentLayout()->addWidget(card, 1);

    rebuild_and_refresh();
}

void ResultsPage::rebuild_and_refresh()
{
    if (IResultCatalog *catalog = ctx_.results()) {
        catalog->rebuild();
    }
    refresh();
}

void ResultsPage::refresh()
{
    IResultCatalog *catalog = ctx_.results();
    if (catalog == nullptr) {
        // 服务未装配：**不是"没有结果"**（D-14 第二态）。
        stat_count_->setValue(QString::fromUtf8(str::kNotAvailable));
        stat_bad_->setValue(QString::fromUtf8(str::kNotAvailable));
        dir_tag_->setText(QStringLiteral("未装配"));
        dir_tag_->setStatus(StatusKind::kWarning);
        rows_.clear();
        model_->removeRows(0, model_->rowCount());
        hint_->setText(QString::fromUtf8(str::kEmptyNoResultCatalog));
        hint_->setVisible(true);
        return;
    }

    populate_filter_options();

    const ResultCatalogStatus status = catalog->status();
    if (!status.error_code.isEmpty() || status.bad_files > 0) {
        const std::string code =
                status.error_code.isEmpty() ? "bad_result_files" : status.error_code.toStdString();
        const dva::log::kv fields[] = {
            dva::log::kv_text("code", code.c_str()),
            dva::log::kv_int("bad_files", static_cast<std::int64_t>(status.bad_files))
        };
        dva::log::write(dva::log::level::warn, "store", "result.catalog.degraded",
                        status.error_message.toUtf8().constData(), fields, 2);
    }
    // 后端支持过滤时才走过滤路径；否则退回全集（并让过滤条保持禁用）。
    rows_ = filter_enabled() ? catalog->rows(current_filter()) : catalog->rows();

    stat_count_->setValue(QString::number(rows_.size()));
    stat_bad_->setValue(QString::number(status.bad_files));
    stat_bad_->setStatus(status.bad_files > 0 ? StatusKind::kWarning : StatusKind::kSuccess);

    if (!status.configured) {
        dir_tag_->setText(QStringLiteral("未配置目录"));
        dir_tag_->setToolTip(QString());
        dir_tag_->setStatus(StatusKind::kWarning);
    } else {
        // 中部省略 + 全路径进 tooltip：看不全和看不到是两件事（同源数据页）。
        dir_tag_->setText(elided_middle(dir_tag_, status.directory, 320));
        dir_tag_->setToolTip(status.directory);
        dir_tag_->setStatus(status.error_code.isEmpty() ? StatusKind::kSuccess
                                                        : StatusKind::kDanger);
    }

    // ---- 空态：三种原因必须分开说 ----
    QString hint;
    if (!status.configured) {
        hint = QString::fromUtf8(str::kEmptyNoResultDir);
    } else if (!status.error_code.isEmpty()) {
        hint = QStringLiteral("索引重建失败（%1）：%2")
                       .arg(status.error_code, status.error_message);
    } else if (rows_.empty()) {
        // "筛选后为空"和"本来就没有"对用户的下一步不同：前者去放宽条件，
        // 后者去跑一次分析。混成一句话会让人一直在调筛选。
        hint = filter_enabled() && !current_filter().empty()
                ? QStringLiteral("当前筛选没有匹配的结果——放宽条件再试")
                : QString::fromUtf8(str::kEmptyNoResults);
    }
    hint_->setText(hint);
    hint_->setVisible(!hint.isEmpty());

    // 内容没变就不重填（重填会丢选中与滚动位置）。
    const std::string signature = signature_of(rows_, status);
    if (signature == last_signature_) {
        return;
    }
    last_signature_ = signature;

    model_->removeRows(0, model_->rowCount());
    for (const ResultRow &r : rows_) {
        auto make = [](const QString &text, Qt::Alignment align = Qt::AlignCenter) {
            auto *item = new QStandardItem(text);
            item->setEditable(false);
            item->setTextAlignment(align);
            // 列宽有限，长名字一定会有被省略的时候：每格都带完整内容的 tooltip，
            // "看不全"和"看不到"是两件事（与源数据页"最近文件"同一纪律）。
            item->setToolTip(text);
            return item;
        };
        // 名字类列左对齐（见 `setTextElideMode` 处的说明）。
        const auto make_name = [&make](const QString &text) {
            return make(text, Qt::AlignLeft | Qt::AlignVCenter);
        };
        // 项目列：**快照名**；空 = 历史/导入行（显示 `—`，不拿旧索引反推项目）。
        const QString project_text =
                r.test_item_name.isEmpty() ? QStringLiteral("—") : r.test_item_name;
        // 来源列（设计 §7.5 / §3.6）：经 Run→Occurrence 反查的来源类型。
        // `—` = 没有来源事件（历史/导入行）；`未解析` 之类的状态拼进 tooltip。
        const QString origin_text = [&r]() {
            switch (r.origin) {
            case 0:
                return QStringLiteral("监控");
            case 1:
                return QStringLiteral("离线导入");
            case 2:
                return QStringLiteral("手动");
            default:
                return QStringLiteral("—");
            }
        }();
        QStandardItem *origin_item = make(origin_text);
        if (!r.occurrence_state.isEmpty()) {
            origin_item->setToolTip(QStringLiteral("来源状态：%1").arg(r.occurrence_state));
        }
        // 空 = 这一行写入时没记，明确说"未记录"；不要用 0 / 1970 / 空串冒充事实。
        const auto known = [](const QString &text) {
            return text.isEmpty() ? QStringLiteral("未记录") : text;
        };
        const QString finished_text =
                r.finished_unix_ms > 0
                        ? QDateTime::fromMSecsSinceEpoch(r.finished_unix_ms)
                                  .toString(QStringLiteral("MM-dd HH:mm:ss"))
                        : QStringLiteral("未记录");
        model_->appendRow(
                { make(QStringLiteral("#%1").arg(r.id)), make_name(project_text), make(r.op_id),
                  make(QStringLiteral("#%1").arg(r.run)),
                  make_name(known(r.file_display_name)),
                  make(r.channel >= 0 ? QString::number(r.channel) : QStringLiteral("—")),
                  origin_item, make(known(r.operator_name)),
                  make(r.output_count > 0 ? QString::number(r.output_count)
                                          : QStringLiteral("未记录")),
                  make(r.feature_id > 0 ? QString::number(r.feature_id) : QStringLiteral("—")),
                  make(finished_text), make(human_bytes(r.bytes)) });
    }
}

void ResultsPage::build_filter_bar(DvaCard *host)
{
    // 版面：四列等宽的三行网格（与日志查询条件区 `LogFilterPanel` 同一套纪律）。
    //
    // 2026-12-01 之前的单行 `QHBoxLayout` 是这一页"横向装不下"的根因：
    // 十一个控件的**最小宽度之和**（下拉的最小宽度默认跟着最长候选值，文件名
    // 可以很长）远超窗口，而 `ElaScrollPage` 的横向滚动条是关掉的——整页被裁在
    // 窗口右侧，用户只能拖表格自己的横向滚动条。网格 + 下拉不按候选值定宽之后，
    // 内容宽度只跟窗口走。
    auto *grid_host = new QWidget(host);
    auto *grid = new QGridLayout(grid_host);
    grid->setContentsMargins(0, 0, 0, 0);
    grid->setHorizontalSpacing(12);
    grid->setVerticalSpacing(8);
    for (int c = 0; c < 4; ++c) {
        grid->setColumnStretch(c, 1);
    }

    // 一格 = 定宽标签 + 吃满该格剩余宽度的控件。
    const auto cell = [grid_host](const QString &caption, QWidget *field) {
        auto *box = new QWidget(grid_host);
        auto *row = new QHBoxLayout(box);
        row->setContentsMargins(0, 0, 0, 0);
        row->setSpacing(6);
        auto *label = new QLabel(caption, box);
        label->setFixedWidth(32);
        row->addWidget(label);
        row->addWidget(field, 1);
        return box;
    };

    // 下拉的关键一条：`AdjustToMinimumContentsLengthWithIcon` 让 sizeHint 按
    // `minimumContentsLength` 算，而不是按最长的候选值算。少了它，"全部文件"
    // 里那个 30 字符的文件名会把整页最小宽度撑到 2000px。
    const auto make_combo = [grid_host](const char *object_name, int contents_length) {
        auto *combo = new QComboBox(grid_host);
        combo->setObjectName(QString::fromUtf8(object_name));
        combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        combo->setMinimumContentsLength(contents_length);
        combo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        combo->addItem(QStringLiteral("全部"), QVariant(-1));
        return combo;
    };

    f_item_ = make_combo("filter_item", 6);
    f_op_ = make_combo("filter_op", 8);
    // "全部"这一项存**空串**而不是 -1：方法维度的值是文本，`QVariant(-1).toString()`
    // 会得到 "-1"，于是"全部"被当成"方法名等于 -1"发给后端——结果一条都查不到。
    // 数字维度用 -1 当哨兵，文本维度用空串，两者不能混。
    f_op_->setItemData(0, QVariant(QString()));
    f_channel_ = make_combo("filter_channel", 4);

    f_file_ = new QComboBox(grid_host);
    f_file_->setObjectName(QStringLiteral("filter_file"));
    f_file_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    f_file_->setMinimumContentsLength(8);
    f_file_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    f_file_->addItem(QStringLiteral("全部文件"), QString());

    f_batch_ = new QLineEdit(grid_host);
    f_batch_->setObjectName(QStringLiteral("filter_batch"));
    f_batch_->setPlaceholderText(QStringLiteral("批次号（空=全部）"));

    // 时间（2026-11-27 起复用日志页的 `DvaDateTimeField`）：它有真正的"未设置"
    // 状态——无效 `QDateTime` 显示 `——` 表示不限。`QDateTimeEdit` 没有"空"值，
    // 旧实现只能拿纪元 0 当哨兵、把"1970-01-01 表示不限"写进 tooltip。
    // 字段自带「起始」/「结束」标题，不再另立"时间"/"→"标签，也不套 `cell()`
    // （它自己就是"标题 + 两个按钮"，外面再加标签会白占 32px）。
    f_from_ = new DvaDateTimeField(QStringLiteral("起始"), grid_host);
    f_from_->setObjectName(QStringLiteral("filter_from"));
    f_to_ = new DvaDateTimeField(QStringLiteral("结束"), grid_host);
    f_to_->setObjectName(QStringLiteral("filter_to"));

    f_compute_ = make_combo("filter_compute", 6);
    f_save_ = make_combo("filter_save", 6);
    f_quality_ = make_combo("filter_quality", 6);

    grid->addWidget(cell(QStringLiteral("项目"), f_item_), 0, 0);
    grid->addWidget(cell(QStringLiteral("方法"), f_op_), 0, 1);
    grid->addWidget(cell(QStringLiteral("通道"), f_channel_), 0, 2);
    grid->addWidget(cell(QStringLiteral("文件"), f_file_), 0, 3);

    grid->addWidget(cell(QStringLiteral("批次"), f_batch_), 1, 0);
    grid->addWidget(cell(QStringLiteral("计算"), f_compute_), 1, 1);
    grid->addWidget(cell(QStringLiteral("落盘"), f_save_), 1, 2);
    grid->addWidget(cell(QStringLiteral("质量"), f_quality_), 1, 3);

    // 起止两个字段放在同一行、按自身宽度排列（不跨格）：字段本身要 ~280px
    // （32px 标题 + 两个 120px 按钮），跨两格的话每格里的内部弹簧会把它推到
    // 左边、右边留一大片空白，看着像少了一个控件。
    auto *time_row = new QWidget(grid_host);
    auto *time_layout = new QHBoxLayout(time_row);
    time_layout->setContentsMargins(0, 0, 0, 0);
    time_layout->setSpacing(12);
    time_layout->addWidget(f_from_);
    time_layout->addWidget(f_to_);
    time_layout->addStretch(1);
    grid->addWidget(time_row, 2, 0, 1, 4);

    // 状态维度的取值用 **UI 口径**（`ResultComputeState` / `ResultSaveState` /
    // `QualityLevel` 的数值），与 `ResultFilterView` 的注释一致。
    // 页面不认识 `TaskState`——那是库里口径，映射在适配器里。
    f_compute_->addItem(QStringLiteral("计算：运行中"), 1);
    f_compute_->addItem(QStringLiteral("计算：成功"), 2);
    f_compute_->addItem(QStringLiteral("计算：失败"), 3);
    f_compute_->addItem(QStringLiteral("计算：取消"), 4);
    f_save_->addItem(QStringLiteral("落盘：未保存"), 1);
    f_save_->addItem(QStringLiteral("落盘：已保存"), 2);
    f_save_->addItem(QStringLiteral("落盘：保存失败"), 3);
    f_quality_->addItem(QStringLiteral("质量：精确"), 0);
    f_quality_->addItem(QStringLiteral("质量：可容忍"), 1);
    f_quality_->addItem(QStringLiteral("质量：降级"), 2);
    f_quality_->addItem(QStringLiteral("质量：实验"), 3);

    host->bodyLayout()->addWidget(grid_host);
}

void ResultsPage::populate_filter_options()
{
    IResultCatalog *catalog = ctx_.results();
    if (catalog == nullptr) {
        return;
    }
    const ResultFilterOptions options = catalog->filter_options();

    // 候选值只从数据里来。每次刷新重建一遍（结果是会变的），但保留当前选中项——
    // 重建时把选中项冲掉，用户会看到"点完应用，筛选条件自己变回全部"。
    auto refill = [](QComboBox *combo, const std::vector<QPair<QString, QVariant>> &items) {
        const QVariant keep = combo->currentData();
        while (combo->count() > 1) {
            combo->removeItem(1);
        }
        for (const auto &item : items) {
            combo->addItem(item.first, item.second);
        }
        const int index = combo->findData(keep);
        combo->setCurrentIndex(index >= 0 ? index : 0);
    };

    std::vector<QPair<QString, QVariant>> items;
    for (int v : options.test_item_index) {
        items.emplace_back(QStringLiteral("项目 %1").arg(v), QVariant(v));
    }
    refill(f_item_, items);

    items.clear();
    for (const QString &op : options.op_ids) {
        items.emplace_back(op, QVariant(op));
    }
    refill(f_op_, items);

    items.clear();
    for (int v : options.channels) {
        items.emplace_back(QStringLiteral("通道 %1").arg(v), QVariant(v));
    }
    refill(f_channel_, items);

    {
        const QVariant keep = f_file_->currentData();
        while (f_file_->count() > 1) {
            f_file_->removeItem(1);
        }
        for (const auto &file : options.files) {
            f_file_->addItem(file.second, file.first);
        }
        const int index = f_file_->findData(keep);
        f_file_->setCurrentIndex(index >= 0 ? index : 0);
    }
}

bool ResultsPage::filter_enabled() const
{
    IResultCatalog *catalog = ctx_.results();
    if (catalog == nullptr) {
        return false;
    }
    // 后端不支持过滤（`filter_options()` 为空）时整条禁用：
    // 让控件可点、结果却是全集，正是这一页历史上最反对的那种假象。
    const ResultFilterOptions options = catalog->filter_options();
    return !(options.test_item_index.empty() && options.files.empty() && options.op_ids.empty()
             && options.channels.empty());
}

ResultFilterView ResultsPage::current_filter() const
{
    ResultFilterView view;
    if (f_item_ != nullptr) {
        view.test_item_index = f_item_->currentData().toInt();
    }
    if (f_file_ != nullptr) {
        view.file_id = f_file_->currentData().toString();
    }
    if (f_batch_ != nullptr) {
        view.batch_id = f_batch_->text().trimmed();
    }
    if (f_op_ != nullptr) {
        const QVariant data = f_op_->currentData();
        view.op_id = (data.isValid() && data.toString() != QString()) ? data.toString() : QString();
    }
    if (f_channel_ != nullptr) {
        view.channel_index = f_channel_->currentData().toInt();
    }
    if (f_from_ != nullptr) {
        // 字段层已无哨兵值（未设置 = 无效 `QDateTime`）；0 哨兵只留在与后端的
        // 边界上（`ResultFilterView` 的契约）。
        const QDateTime from = f_from_->dateTime();
        view.from_unix_ms = from.isValid() ? from.toMSecsSinceEpoch() : 0;
    }
    if (f_to_ != nullptr) {
        const QDateTime to = f_to_->dateTime();
        view.to_unix_ms = to.isValid() ? to.toMSecsSinceEpoch() : 0;
    }
    if (f_compute_ != nullptr) {
        view.compute_state = f_compute_->currentData().toInt();
    }
    if (f_save_ != nullptr) {
        view.save_state = f_save_->currentData().toInt();
    }
    if (f_quality_ != nullptr) {
        view.quality = f_quality_->currentData().toInt();
    }
    return view;
}

void ResultsPage::apply_filter()
{
    // 换筛选必须重填表格：内容签名会变，但 `last_signature_` 是"上一屏"的，
    // 不清掉的话同一批数据换筛选会走到"内容没变就不重填"的短路里。
    last_signature_.clear();
    refresh();
}

int ResultsPage::row_count() const
{
    return static_cast<int>(rows_.size());
}

QString ResultsPage::stat_count_text() const
{
    return stat_count_ != nullptr ? stat_count_->valueText() : QString();
}

QString ResultsPage::stat_bad_text() const
{
    return stat_bad_ != nullptr ? stat_bad_->valueText() : QString();
}

QString ResultsPage::hint_text() const
{
    // 不看 `isVisible()`：页面在用例里没有 `show()`，`isVisible()` 恒 false，
    // 那样这条断言永远读到空串（假绿）。空文本本身就表示"没有提示"。
    return hint_ != nullptr ? hint_->text() : QString();
}

QString ResultsPage::cell_text(int row, int column) const
{
    if (model_ == nullptr) {
        return QString();
    }
    const QStandardItem *item = model_->item(row, column);
    return item != nullptr ? item->text() : QString();
}

int ResultsPage::column_width(int column) const
{
    if (table_ == nullptr || column < 0 || column >= model_->columnCount()) {
        return 0;
    }
    return table_->columnWidth(column);
}

int ResultsPage::horizontal_scroll_max() const
{
    // 0 = 所有列装得下（没有横向溢出）。`ElaScrollPage` 把页面级横向滚动条
    // 关掉了，所以这张表自己的滚动条就是"要不要拖"的唯一证据。
    return table_ != nullptr ? table_->horizontalScrollBar()->maximum() : 0;
}

bool ResultsPage::content_fits_width() const
{
    auto *area = findChild<QScrollArea *>();
    if (area == nullptr || area->widget() == nullptr) {
        return true; // 还没建出滚动区：不把"没布局"当成"装得下"的证据
    }
    return area->widget()->width() <= area->viewport()->width();
}

} // namespace shell
} // namespace ui
} // namespace dva
