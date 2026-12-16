// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu

#include "ResultDetailDialog.h"

#include "dva/application/Feature.h"

#include <QAbstractItemView>
#include <QDateTime>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QStringList>
#include <QPushButton>
#include <QStandardItemModel>
#include <QTabWidget>
#include <QTableView>
#include <QVBoxLayout>

#include <algorithm>
#include <map>

namespace dva {
namespace ui {
namespace shell {
namespace {

QStandardItem *make_cell(const QString &text)
{
    auto *item = new QStandardItem(text);
    item->setEditable(false);
    return item;
}

QString known(const QString &text)
{
    return text.isEmpty() ? QStringLiteral("未记录") : text;
}

QString time_text(std::int64_t unix_ms)
{
    return unix_ms > 0 ? QDateTime::fromMSecsSinceEpoch(unix_ms)
                               .toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"))
                       : QStringLiteral("未记录");
}

QString human_bytes(std::uint64_t bytes)
{
    const double mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
    if (mb >= 1.0) {
        return QStringLiteral("%1 MB").arg(mb, 0, 'f', 1);
    }
    return QStringLiteral("%1 KB").arg(static_cast<double>(bytes) / 1024.0, 0, 'f', 0);
}

bool number(const QString &text, double *out)
{
    if (text.trimmed().isEmpty()) {
        return true; // 空 = 不限
    }
    bool ok = false;
    const double v = text.toDouble(&ok);
    if (ok) {
        *out = v;
    }
    return ok;
}

} // namespace

ResultDetailDialog::ResultDetailDialog(const ResultRow &row,
                                       application::IFeatureQuery *query,
                                       QWidget *parent)
    : QDialog(parent)
    , row_(row)
    , query_(query)
{
    setWindowTitle(QStringLiteral("结果明细 · #%1").arg(row_.id));
    resize(1000, 620);

    auto *layout = new QVBoxLayout(this);
    tabs_ = new QTabWidget(this);
    tabs_->addTab(build_meta_tab(), QStringLiteral("元信息"));
    tabs_->addTab(build_points_tab(), QStringLiteral("特征序列"));
    tabs_->addTab(build_pivot_tab(), QStringLiteral("35 列透视"));
    tabs_->addTab(build_outputs_tab(), QStringLiteral("输出概览"));
    layout->addWidget(tabs_);

    status_ = new QLabel(this);
    status_->setObjectName(QStringLiteral("resultDetailStatus"));
    layout->addWidget(status_);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::close);
    layout->addWidget(buttons);

    reload_points();
}

ResultDetailDialog::~ResultDetailDialog() = default;

QWidget *ResultDetailDialog::build_meta_tab()
{
    auto *page = new QWidget(this);
    auto *form = new QFormLayout(page);
    form->addRow(QStringLiteral("结果编号"), new QLabel(QStringLiteral("#%1").arg(row_.id), page));
    form->addRow(QStringLiteral("试验项目"), new QLabel(known(row_.test_item_name), page));
    form->addRow(QStringLiteral("数据文件"), new QLabel(known(row_.file_display_name), page));
    form->addRow(QStringLiteral("方法"), new QLabel(known(row_.op_id), page));
    form->addRow(QStringLiteral("通道"), new QLabel(row_.channel >= 0
                                                        ? QString::number(row_.channel)
                                                        : QStringLiteral("未记录"), page));
    form->addRow(QStringLiteral("试验员"), new QLabel(known(row_.operator_name), page));
    form->addRow(QStringLiteral("开始时间"), new QLabel(time_text(row_.started_unix_ms), page));
    form->addRow(QStringLiteral("完成时间"), new QLabel(time_text(row_.finished_unix_ms), page));
    form->addRow(QStringLiteral("引擎"), new QLabel(known(row_.engine_id), page));
    form->addRow(QStringLiteral("输出路数"),
                 new QLabel(row_.output_count > 0 ? QString::number(row_.output_count)
                                                  : QStringLiteral("未记录"), page));
    form->addRow(QStringLiteral("特征编号"),
                 new QLabel(row_.feature_id > 0 ? QString::number(row_.feature_id)
                                                : QStringLiteral("不适用"), page));
    form->addRow(QStringLiteral("载荷大小"), new QLabel(human_bytes(row_.bytes), page));
    summary_ = new QLabel(QStringLiteral("统计：未查询"), page);
    summary_->setObjectName(QStringLiteral("resultDetailSummary"));
    form->addRow(QStringLiteral("特征统计"), summary_);
    return page;
}

QWidget *ResultDetailDialog::build_points_tab()
{
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);
    auto *filters = new QHBoxLayout();
    int field_index = 0;
    auto add_field = [filters, &field_index](const QString &name, QLineEdit **out) {
        filters->addWidget(new QLabel(name + QStringLiteral("：")));
        *out = new QLineEdit();
        static const char *names[] = { "resultDetailTFrom", "resultDetailTTo",
                                       "resultDetailVFrom", "resultDetailVTo" };
        (*out)->setObjectName(QString::fromUtf8(names[field_index++]));
        (*out)->setPlaceholderText(QStringLiteral("空=不限"));
        (*out)->setMaximumWidth(130);
        filters->addWidget(*out);
    };
    add_field(QStringLiteral("t 下限"), &t_from_);
    add_field(QStringLiteral("t 上限"), &t_to_);
    add_field(QStringLiteral("值下限"), &v_from_);
    add_field(QStringLiteral("值上限"), &v_to_);
    auto *apply = new QPushButton(QStringLiteral("筛选"), page);
    apply->setObjectName(QStringLiteral("resultDetailApply"));
    connect(apply, &QPushButton::clicked, this, [this]() { reload_points(); });
    filters->addWidget(apply);
    filters->addStretch(1);
    layout->addLayout(filters);

    points_model_ = new QStandardItemModel(0, 3, page);
    points_model_->setHorizontalHeaderLabels(
            { QStringLiteral("点号"), QStringLiteral("t (s)"), QStringLiteral("特征值") });
    points_view_ = new QTableView(page);
    points_view_->setModel(points_model_);
    points_view_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    points_view_->setSelectionBehavior(QAbstractItemView::SelectRows);
    points_view_->horizontalHeader()->setStretchLastSection(true);
    layout->addWidget(points_view_);
    return page;
}

QWidget *ResultDetailDialog::build_pivot_tab()
{
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);
    auto *bar = new QHBoxLayout();
    bar->addWidget(new QLabel(QStringLiteral("按 t 对齐；只显示本条结果实际有值的特征列（标签来自特征注册表）")));
    bar->addStretch(1);
    auto *refresh = new QPushButton(QStringLiteral("刷新透视"), page);
    refresh->setObjectName(QStringLiteral("resultDetailPivotRefresh"));
    connect(refresh, &QPushButton::clicked, this, [this]() { reload_pivot(); });
    bar->addWidget(refresh);
    layout->addLayout(bar);

    pivot_model_ = new QStandardItemModel(0, 1, page);
    pivot_model_->setHorizontalHeaderLabels({ QStringLiteral("t (s)") });
    pivot_view_ = new QTableView(page);
    pivot_view_->setModel(pivot_model_);
    pivot_view_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    pivot_view_->horizontalHeader()->setStretchLastSection(true);
    layout->addWidget(pivot_view_);
    return page;
}

QWidget *ResultDetailDialog::build_outputs_tab()
{
    auto *page = new QWidget(this);
    auto *form = new QFormLayout(page);
    form->addRow(QStringLiteral("输出路数"),
                 new QLabel(row_.output_count > 0 ? QString::number(row_.output_count)
                                                  : QStringLiteral("未记录"), page));
    form->addRow(QStringLiteral("载荷大小"), new QLabel(human_bytes(row_.bytes), page));
    form->addRow(QStringLiteral("逐路载荷"),
                 new QLabel(QStringLiteral("曲线与单位在分析窗口展示；这里只列元数据，避免明细页读大载荷"),
                            page));
    return page;
}

void ResultDetailDialog::reload_points()
{
    points_model_->removeRows(0, points_model_->rowCount());
    if (query_ == nullptr) {
        status_->setText(QStringLiteral("结果明细服务未装配（不是这条结果没有特征）"));
        return;
    }
    double t0 = 0.0;
    double t1 = 0.0;
    double v0 = 0.0;
    double v1 = 0.0;
    if (!number(t_from_->text(), &t0) || !number(t_to_->text(), &t1)
        || !number(v_from_->text(), &v0) || !number(v_to_->text(), &v1)) {
        status_->setText(QStringLiteral("筛选条件不是数字，请检查区间输入"));
        return;
    }
    application::FeatureQueryFilter filter;
    filter.result_id = row_.id;
    if (row_.feature_id > 0) {
        filter.feature_id = row_.feature_id;
    }
    if (!t_from_->text().trimmed().isEmpty()) {
        filter.t_from_s = t0;
    }
    if (!t_to_->text().trimmed().isEmpty()) {
        filter.t_to_s = t1;
    }
    if (!v_from_->text().trimmed().isEmpty()) {
        filter.value_from = v0;
    }
    if (!v_to_->text().trimmed().isEmpty()) {
        filter.value_to = v1;
    }
    const application::FeatureQueryPage page = query_->list(filter);
    if (!page.error_code.empty()) {
        status_->setText(QStringLiteral("查询失败：%1").arg(QString::fromStdString(page.error_code)));
        return;
    }
    from_payload_ = page.from_payload;
    for (std::size_t i = 0; i < page.rows.size(); ++i) {
        const application::FeaturePointRow &p = page.rows[i];
        points_model_->appendRow({ make_cell(QString::number(static_cast<int>(i) + 1)),
                                   make_cell(QString::number(p.t_s, 'f', 6)),
                                   make_cell(QString::number(p.value, 'f', 6)) });
    }
    const application::FeatureSummary s = query_->summary(filter);
    summary_->setText(
            s.has_data
                    ? QStringLiteral("点数 %1 · 最小 %2 · 最大 %3 · 均值 %4 · 末值 %5")
                              .arg(s.count)
                              .arg(QString::number(s.min, 'f', 6))
                              .arg(QString::number(s.max, 'f', 6))
                              .arg(QString::number(s.mean, 'f', 6))
                              .arg(QString::number(s.last, 'f', 6))
                    : QStringLiteral("这条结果没有特征点"));
    status_->setText(
            QStringLiteral("共 %1 点%2%3")
                    .arg(points_model_->rowCount())
                    .arg(page.truncated ? QStringLiteral("（已截断，可继续翻页）") : QString())
                    .arg(page.from_payload ? QStringLiteral(" · 历史结果：来自载荷直读")
                                           : QString()));
}

void ResultDetailDialog::reload_pivot()
{
    pivot_model_->removeRows(0, pivot_model_->rowCount());
    if (query_ == nullptr) {
        return;
    }
    application::FeatureQueryFilter filter;
    filter.result_id = row_.id;
    filter.limit = 1'000'000;
    const application::FeatureQueryPage page = query_->list(filter);
    std::map<QString, std::map<int, double>> grid;
    for (const application::FeaturePointRow &p : page.rows) {
        grid[QString::number(p.t_s, 'f', 6)][p.feature_id] = p.value;
    }
    std::map<int, QString> used;
    for (const auto &by_t : grid) {
        for (const auto &by_id : by_t.second) {
            if (by_id.first > 0) {
                used[by_id.first] = QString();
            }
        }
    }
    QStringList header;
    header << QStringLiteral("t (s)");
    for (auto &entry : used) {
        const application::FeatureMeta *meta =
                application::find_feature(application::FeatureId(entry.first));
        entry.second = meta != nullptr ? QString::fromStdString(meta->display_label_zh)
                                       : QStringLiteral("特征%1").arg(entry.first);
        header << QStringLiteral("%1 · %2").arg(entry.first).arg(entry.second);
    }
    pivot_model_->setHorizontalHeaderLabels(header);
    for (const auto &by_t : grid) {
        QList<QStandardItem *> cells;
        cells << make_cell(by_t.first);
        for (const auto &feature : used) {
            const auto it = by_t.second.find(feature.first);
            cells << make_cell(it != by_t.second.end() ? QString::number(it->second, 'f', 6)
                                                       : QString());
        }
        pivot_model_->appendRow(cells);
    }
}

int ResultDetailDialog::point_row_count() const
{
    return points_model_ != nullptr ? points_model_->rowCount() : 0;
}

QString ResultDetailDialog::point_cell_text(int row, int column) const
{
    if (points_model_ == nullptr) {
        return QString();
    }
    const QStandardItem *item = points_model_->item(row, column);
    return item != nullptr ? item->text() : QString();
}

int ResultDetailDialog::pivot_column_count() const
{
    return pivot_model_ != nullptr ? pivot_model_->columnCount() : 0;
}

QString ResultDetailDialog::pivot_header_text(int column) const
{
    if (pivot_model_ == nullptr) {
        return QString();
    }
    const QStandardItem *item = pivot_model_->horizontalHeaderItem(column);
    return item != nullptr ? item->text() : QString();
}

QString ResultDetailDialog::pivot_cell_text(int row, int column) const
{
    if (pivot_model_ == nullptr) {
        return QString();
    }
    const QStandardItem *item = pivot_model_->item(row, column);
    return item != nullptr ? item->text() : QString();
}

QString ResultDetailDialog::status_text() const
{
    return status_ != nullptr ? status_->text() : QString();
}

bool ResultDetailDialog::is_from_payload() const
{
    return from_payload_;
}

} // namespace shell
} // namespace ui
} // namespace dva
