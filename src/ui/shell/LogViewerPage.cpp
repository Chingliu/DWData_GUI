// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 日志记录页实现（LOG-DESIGN §7）。后台线程只做读取+过滤，结果是纯字符串行，
// 不把 platform 记录模型跨线程搬运（避免悬垂与隐式共享陷阱）。

#include "LogViewerPage.h"

#include "DvaStatusPalette.h"
#include "DvaWidgets.h"
#include "LogEventCatalog.h"
#include "LogFilterPanel.h"
#include "LogTableModel.h"
#include "Strings.h"

#include "dva/platform/Log.h"
#include "dva/platform/LogReader.h"

#include "ElaTableView.h"

#include <QComboBox>
#include <QCheckBox>
#include <QDateTime>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QItemSelectionModel>
#include <QThread>
#include <QTimer>
#include <QVBoxLayout>

#include <filesystem>

namespace dva {
namespace ui {
namespace shell {

using dva::log::reader::Channel;
using dva::log::reader::Filter;
using dva::log::reader::Level;
using dva::log::reader::Record;

namespace {

std::string to_std(const QString &text)
{
    return text.toStdString();
}

QString level_text(Level lv)
{
    return QString::fromUtf8(dva::log::reader::level_name(lv));
}

QString channel_text(Channel ch)
{
    return QString::fromUtf8(dva::log::reader::channel_name(ch));
}

} // namespace

void LogViewerWorker::run(const Request &request)
{
    Filter filter;
    filter.include_parse_errors = true;

    if (!request.any_level) {
        const std::string level = to_std(request.level);
        bool ok = true;
        const Level lv = dva::log::reader::level_from_name(level, &ok);
        if (ok) {
            filter.any_level = false;
            filter.levels.push_back(lv);
        }
    }
    if (!request.any_channel) {
        filter.any_channel = false;
        if (request.channel == QStringLiteral("diag")) {
            filter.channels.push_back(Channel::diag);
        } else {
            filter.channels.push_back(Channel::log);
        }
    }
    filter.text = to_std(request.text);
    if (!request.session.isEmpty()) {
        filter.sessions.push_back(to_std(request.session));
    }
    if (!request.category.isEmpty())
        filter.categories.push_back(to_std(request.category));
    if (!request.event.isEmpty())
        filter.events.push_back(to_std(request.event));
    if (!request.task.isEmpty())
        filter.tasks.push_back(to_std(request.task));
    if (!request.module.isEmpty())
        filter.modules.push_back(to_std(request.module));
    if (!request.span_id.isEmpty())
        filter.span_ids.push_back(to_std(request.span_id));
    filter.time_from = to_std(request.time_from);
    filter.time_to = to_std(request.time_to);

    const std::string root = to_std(request.logs_root);
    const QString filter_key =
            QStringList{ request.logs_root, request.level,    request.channel,   request.text,
                         request.session,   request.category, request.event,     request.task,
                         request.module,    request.span_id,  request.time_from, request.time_to }
                    .join(QChar(0x1f));
    // 注意顺序：`full_scan` 必须在改写 `last_filter_key_` **之前**判断，
    // 否则 facet 那段的 `filter_key != last_filter_key_` 永远是 false（S3 实测）。
    // `filter_key` 里含时间串，而跟随每秒推进结束时间 → 每 2 秒都会变。
    // 跟随读**不**因时间漂移重置游标：滑动窗口只影响"新进来的行"能否匹配，
    // 历史结果留在表里即可（用户口径：增量显示最新的）。非时间维度变化仍会
    // 触发全量——但那些只可能来自 `commit()`，而显式查询已经带 force_full_scan。
    const bool key_changed = filter_key != last_filter_key_;
    const bool reset_cursor = request.force_full_scan
            || (key_changed && !request.follow_read);
    const bool full_scan = first_run_ || reset_cursor;
    if (reset_cursor) {
        // 显式「查询」即使条件没变也要重扫：用户按它就是想重新看一遍全量。
        cursor_ = dva::log::reader::Cursor{};
    }
    last_filter_key_ = filter_key;
    const dva::log::reader::QueryResult result =
            dva::log::reader::query_follow(root, filter, &cursor_);

    // 8 个字段，顺序是 §7.3 冻结的 worker 协议：
    // 时间 / 级别 / 通道 / 分类 / 任务 / 模块 / 事件 / 消息。
    //
    // 2026-11-09 起表格只显示其中 6 个（去掉任务、模块），**协议不变**：详情
    // 抽屉仍要列出这两个字段供核对过滤结果，映射在 `LogTableModel` 里做。
    // 时间仍是**原始 UTC 串**：本地化与"带日期"在 model 里做——worker 不碰时区。
    QStringList rows;
    rows.reserve(static_cast<int>(result.records.size()));
    for (const Record &r : result.records) {
        QStringList cells;
        if (r.parse_error) {
            cells << QStringLiteral("—") << QStringLiteral("parse_error") << QStringLiteral("—")
                  << QStringLiteral("—") << QStringLiteral("—") << QStringLiteral("—")
                  << QString::fromStdString(r.error)
                  << QString::fromStdString(r.raw_line).left(200);
        } else {
            cells << QString::fromStdString(r.timestamp) << level_text(r.level)
                  << channel_text(r.channel) << QString::fromStdString(r.category)
                  << QString::fromStdString(r.task) << QString::fromStdString(r.module_name)
                  << QString::fromStdString(r.event) << QString::fromStdString(r.message);
        }
        rows << cells.join(QChar(0x1f)); // 单元分隔符，UI 侧再拆
    }

    const QString summary =
            QStringLiteral("扫描 %1 行，匹配 %2 条，损坏 %3 条，读取错误 %4 次（共 %5 个文件）")
                    .arg(static_cast<unsigned long long>(result.scanned))
                    .arg(static_cast<unsigned long long>(result.matched))
                    .arg(static_cast<unsigned long long>(result.parse_errors))
                    .arg(static_cast<unsigned long long>(result.read_errors))
                    .arg(static_cast<int>(dva::log::reader::discover_log_files(root).size()));

    // 候选值只在**全量扫描**（游标被重置）时算：增量跟随每 2 秒一次，再叠一次
    // 全量 facet pass 等于把读取成本翻倍，而 2 秒内候选值不会变。
    QString facet_values;
    if (full_scan) {
        first_run_ = false;
        const dva::log::reader::Facets facets =
                dva::log::reader::scan_facets(root, filter, kFacetCap);
        const auto append = [&facet_values](int dim, const dva::log::reader::FacetDim &d) {
            for (const dva::log::reader::Facet &f : d.values) {
                if (!facet_values.isEmpty()) {
                    facet_values += QChar(0x1e);
                }
                facet_values += QStringLiteral("%1\x1f%2\x1f%3")
                                        .arg(dim)
                                        .arg(QString::fromStdString(f.value))
                                        .arg(static_cast<unsigned long long>(f.count));
            }
        };
        append(0, facets.sessions);
        append(1, facets.categories);
        append(2, facets.events);
        append(3, facets.tasks);
        append(4, facets.modules);
        append(5, facets.span_ids);
    }

    emit finished(rows, summary, static_cast<int>(result.matched), facet_values, full_scan);
}

LogViewerPage::LogViewerPage(ShellContext &ctx, QWidget *parent) : DvaPageBase(ctx, parent)
{
    setHeader(QStringLiteral("LOG"), QString::fromUtf8(str::kNavLogViewer),
              QStringLiteral("读取全部会话与轮转日志，按条件组合过滤。控件改动不生效，"
                             "点「查询」后才会执行。读取在后台线程进行。"));

    contentLayout()->addWidget(build_filter_card());
    contentLayout()->addWidget(build_table_card());

    // 跨线程投递 `Request` 前必须注册：`Q_DECLARE_METATYPE` 只让类型可被元系统
    // 认识，运行时队列连接还需要 `qRegisterMetaType`。漏了它，`invokeMethod`
    // 会打印 "Cannot queue arguments of type ..." 并**静默丢弃**调用。
    qRegisterMetaType<LogViewerWorker::Request>("LogViewerWorker::Request");

    worker_ = std::make_unique<LogViewerWorker>();
    worker_thread_ = new QThread(this);
    worker_->moveToThread(worker_thread_);
    connect(worker_.get(), &LogViewerWorker::finished, this, &LogViewerPage::on_worker_finished,
            Qt::QueuedConnection);
    worker_thread_->start();

    follow_timer_ = new QTimer(this);
    follow_timer_->setInterval(2000);
    connect(follow_timer_, &QTimer::timeout, this, &LogViewerPage::refresh);

    // 事件目录（§6）：读不到不阻塞页面，只在下拉里说明原因。
    event_catalog_ = std::make_unique<LogEventCatalog>(LogEventCatalog::load());
    filters_->set_catalog_error(event_catalog_->error());

    refresh();
}

LogViewerPage::~LogViewerPage()
{
    if (worker_thread_ != nullptr) {
        worker_thread_->quit();
        worker_thread_->wait(); // worker 不可取消；必须等退出后再析构 QObject，避免超时后悬垂
    }
}

QWidget *LogViewerPage::build_filter_card()
{
    auto *card = new DvaCard(QStringLiteral("查询条件"), this);
    filters_ = new LogFilterPanel(card);
    summary_ = filters_->summary_label();
    follow_check_ = card->findChild<QCheckBox *>(QStringLiteral("log.filter.follow"));

    // 控件改动只写草稿（`LogFilterPanel` 内部），**不触发读取**；只有 queryRequested
    // 才动后台。这是与重构前最大的行为差异（LOG-VIEWER-REDESIGN §4.1）。
    connect(filters_, &LogFilterPanel::queryRequested, this, [this]() {
        bool changed = false;
        if (!filters_->commit(&changed)) {
            return; // 条件非法：提示已经在 panel 上给出，不发请求
        }
        // 显式查询 = 全量重扫（§4.2）；与 2 秒定时器的增量读区分开。
        force_full_scan_ = true;
        refresh();
    });
    connect(follow_check_, &QCheckBox::toggled, this, [this](bool enabled) {
        follow_enabled_ = enabled;
        if (follow_timer_ == nullptr) {
            return;
        }
        if (enabled)
            follow_timer_->start();
        else
            follow_timer_->stop();
    });
    // 1 秒的时间跳动在 `LogFilterPanel` 内部（它同时推进草稿与已应用区间）；
    // 页面只管把这个开关透传过去，**不**顺便刷新——每 2 秒的增量读仍由上面的
    // `follow_timer_` 负责，两件事分开（§4.3 第 4 条）。
    connect(filters_, &LogFilterPanel::followToggled, filters_,
            [this](bool enabled) { filters_->set_follow(enabled); });

    card->bodyLayout()->addWidget(filters_);
    return card;
}

QWidget *LogViewerPage::build_table_card()
{
    auto *card = new DvaCard(QStringLiteral("日志记录"), this);
    table_model_ = new LogTableModel(this);
    table_ = new ElaTableView(card);
    table_->setObjectName(QStringLiteral("log.result.table"));
    table_->setModel(table_model_);
    table_->horizontalHeader()->setStretchLastSection(true);
    table_->verticalHeader()->setVisible(false);
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    table_->setSelectionMode(QAbstractItemView::SingleSelection);
    connect(table_->selectionModel(), &QItemSelectionModel::currentRowChanged, this,
            [this](const QModelIndex &current, const QModelIndex &) {
                show_detail(current.row());
            });
    card->bodyLayout()->addWidget(table_);

    // 详情抽屉（§3）：选中一行后展开该行的全部字段 + `kv_json`。
    // 没有它，用户看不到 task/module/span/session，也没法核对"过滤条件是不是真生效了"。
    detail_ = new QLabel(card);
    detail_->setObjectName(QStringLiteral("log.result.detail"));
    detail_->setWordWrap(true);
    detail_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    detail_->setVisible(false);
    detail_->setStyleSheet(QStringLiteral("font-size: 12px; padding: 8px;"));
    card->bodyLayout()->addWidget(detail_);

    // 空态（§4.5）：0 条匹配时表格上方给一句话 + 一个动作，而不是让用户对着
    // 一片空白猜"是没查到、还是坏了"。
    empty_label_ = new QLabel(card);
    empty_label_->setObjectName(QStringLiteral("log.result.empty"));
    empty_label_->setWordWrap(true);
    empty_label_->setAlignment(Qt::AlignCenter);
    empty_label_->setVisible(false);
    empty_reset_btn_ = new QPushButton(QStringLiteral("清空全部条件"), card);
    empty_reset_btn_->setObjectName(QStringLiteral("log.result.empty_reset"));
    empty_reset_btn_->setVisible(false);
    connect(empty_reset_btn_, &QPushButton::clicked, this, [this]() {
        if (filters_ == nullptr) {
            return;
        }
        bool changed = false;
        // 清空到"默认"（最近 1 小时）而不是字面清空：用户点的是"清空我的条件"。
        if (!filters_->commit(&changed)) {
            return;
        }
        refresh();
    });
    card->bodyLayout()->addWidget(empty_label_);
    card->bodyLayout()->addWidget(empty_reset_btn_);

    auto *page_row = new QHBoxLayout();
    previous_page_btn_ = new QPushButton(QStringLiteral("上一页"), card);
    next_page_btn_ = new QPushButton(QStringLiteral("下一页"), card);
    page_label_ = new QLabel(QStringLiteral("第 1 页"), card);
    connect(previous_page_btn_, &QPushButton::clicked, this, &LogViewerPage::on_previous_page);
    connect(next_page_btn_, &QPushButton::clicked, this, &LogViewerPage::on_next_page);

    // 每页行数（§13 问题 4 的落地）：换 model 后 1000 行也不卡，但滚动体验差，
    // 所以默认 100 并允许切到 500/1000。
    page_size_ = new QComboBox(card);
    page_size_->setObjectName(QStringLiteral("log.result.page_size"));
    for (int size : { 100, 500, 1000 }) {
        page_size_->addItem(QStringLiteral("每页 %1 条").arg(size), size);
    }
    connect(page_size_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int) {
        page_size_value_ = page_size_->currentData().toInt();
        page_index_ = 0;
        render_page();
    });

    page_row->addWidget(page_size_);
    page_row->addStretch(1);
    page_row->addWidget(previous_page_btn_);
    page_row->addWidget(page_label_);
    page_row->addWidget(next_page_btn_);
    card->bodyLayout()->addLayout(page_row);
    return card;
}

void LogViewerPage::show_detail(int row)
{
    if (detail_ == nullptr || table_model_ == nullptr) {
        return;
    }
    const LogRow *log_row = table_model_->row_at(row);
    if (log_row == nullptr) {
        detail_->clear();
        detail_->setVisible(false);
        return;
    }
    // 详情里给**原始** UTC 时间戳与 `kv`：表格列是本地时间、只挑了几列，
    // 排查时要的是"日志原文长什么样"。
    QStringList lines;
    lines << QStringLiteral("原始行：%1")
                     .arg(log_row->raw_line.isEmpty() ? QStringLiteral("—") : log_row->raw_line);
    // 表格不再显示「任务」「模块」两列，详情仍按 worker 的全部 8 个字段列原文：
    // 过滤条件里还能按这两个维度筛，排查时必须看得到它们的值。
    for (int f = 0; f < LogTableModel::kFieldCount; ++f) {
        const QString label = LogTableModel::field_label(f);
        const QString value = log_row->cells.value(f);
        if (!label.isEmpty() && !value.isEmpty()) {
            lines << QStringLiteral("%1：%2").arg(label, value);
        }
    }
    detail_->setText(lines.join(QStringLiteral("    ")));
    detail_->setVisible(true);
}

void LogViewerPage::refresh()
{
    if (busy_) {
        return;
    }
    const std::string session_dir = dva::log::current_session_dir();
    QString root;
    if (!session_dir.empty()) {
        // 会话目录形如 logs/<session>；其父目录是 logs 根。
        const std::filesystem::path dir(session_dir);
        root = QString::fromStdString(dir.parent_path().string());
    }
    if (root.isEmpty()) {
        root = QStringLiteral("logs");
    }

    // 区间直接取**已应用**值（§4.3）：预设只是重算字段的入口，`now` 不该在这里
    // 被重新解释——否则跟随 tick 推进的窗口会被这一句覆盖回去。
    const FilterDraft applied = filters_->applied();
    const TimeRangeUtc range = draft_time_range_utc(applied, QDateTime::currentDateTime());
    if (range.reason != LocalReason::kOk) {
        filters_->set_summary_error(QStringLiteral("时间范围无效：起始晚于结束"));
        return;
    }

    LogViewerWorker::Request request;
    request.logs_root = root;
    request.any_level = (applied.levels.isEmpty());
    request.level = applied.levels.isEmpty()
            ? QString()
            : QString::fromUtf8(dva::log::reader::level_name(applied.levels.front()));
    request.any_channel = (applied.channels.isEmpty());
    request.channel = applied.channels.isEmpty()
            ? QString()
            : (applied.channels.front() == Channel::diag ? QStringLiteral("diag")
                                                         : QStringLiteral("log"));
    request.text = applied.text;
    request.session = applied.sessions.value(0);
    request.category = applied.categories.value(0);
    request.event = applied.events.value(0);
    request.task = applied.tasks.value(0);
    request.module = applied.modules.value(0);
    request.span_id = applied.span_ids.value(0);
    request.time_from = range.from;
    request.time_to = range.to;
    request.force_full_scan = force_full_scan_;
    // 勾了跟随、又不是显式查询 → 这一轮按增量读处理（timer 与直接 refresh 同口径）。
    request.follow_read = !force_full_scan_ && follow_enabled_;
    force_full_scan_ = false;

    busy_ = true;
    filters_->set_busy(true);
    set_empty_state(QString(), false);
    summary_->setText(QStringLiteral("正在读取…"));
    // 投递到 worker 线程执行。**用 functor 重载而不是 `Q_ARG` + 方法名字符串**：
    // 字符串式投递要跨线程队列一个自定义类型，签名/注册名任何一处对不上，Qt 只会
    // 打印一行警告并**静默丢弃**这次调用——页面上就是永远停在"正在读取…"。
    // functor 重载由编译器校验类型，且参数按值捕获，不依赖元类型注册。
    QMetaObject::invokeMethod(
            worker_.get(), [worker = worker_.get(), request]() { worker->run(request); },
            Qt::QueuedConnection);
}

bool LogViewerPage::commit_filters(bool *changed)
{
    if (filters_ == nullptr) {
        return false;
    }
    return filters_->commit(changed);
}

void LogViewerPage::set_empty_state(const QString &text, bool show_reset)
{
    empty_label_->setText(text);
    empty_label_->setVisible(!text.isEmpty());
    empty_reset_btn_->setVisible(show_reset);
}

void LogViewerPage::on_worker_finished(const QStringList &rows, QString summary, int matched,
                                       QString facet_values, bool full_scan)
{
    busy_ = false;
    filters_->set_busy(false);
    if (full_scan) {
        // 条件变了 / 首屏：worker 重置游标后回的是全量结果，整表替换。
        all_rows_ = rows;
        matched_total_ = matched;
        page_index_ = 0;
        summary_->setText(summary);
        render_page();
    } else {
        // 增量跟随：worker 只回**本轮新增行**。2026-11-09 现场缺陷就是这里原先
        // 无条件 `all_rows_ = rows` —— 2 秒后 delta 为空，整张表被清空。
        matched_total_ += matched;
        if (!rows.isEmpty()) {
            all_rows_.append(rows);
            // 保留当前页码：用户翻到哪页就留在哪页，别每 2 秒踢回第一页。
            render_page();
        }
        // rows 为空时**不重建 model**：否则选中行、详情抽屉与滚动位置每 2 秒
        // 被 `beginResetModel` 清一次，跟随开着就没法看详情。
        // 汇总保留「匹配 N 条」字样，`matched(p)` 与用户读的都是累计值。
        summary_->setText(QStringLiteral("增量读取：本轮新增 %1 行，累计匹配 %2 条，当前共 %3 行")
                                  .arg(rows.size())
                                  .arg(matched_total_)
                                  .arg(all_rows_.size()));
    }
    // 空态看累计命中数：增量读 0 条新增 ≠ 没有匹配记录。
    if (matched_total_ == 0) {
        set_empty_state(QStringLiteral("当前条件下没有匹配记录"), true);
    } else {
        set_empty_state(QString(), false);
    }
    if (!facet_values.isEmpty()) {
        dva::log::reader::Facets facets;
        last_facet_values_ = facet_values;
        const QStringList items = facet_values.split(QChar(0x1e), QString::SkipEmptyParts);
        for (const QString &item : items) {
            const QStringList parts = item.split(QChar(0x1f));
            if (parts.size() != 3) {
                continue;
            }
            dva::log::reader::Facet f;
            f.value = parts[1].toStdString();
            f.count = parts[2].toULongLong();
            dva::log::reader::FacetDim *dim = nullptr;
            switch (parts[0].toInt()) {
            case 0:
                dim = &facets.sessions;
                break;
            case 1:
                dim = &facets.categories;
                break;
            case 2:
                dim = &facets.events;
                break;
            case 3:
                dim = &facets.tasks;
                break;
            case 4:
                dim = &facets.modules;
                break;
            case 5:
                dim = &facets.span_ids;
                break;
            default:
                break;
            }
            if (dim != nullptr) {
                dim->values.push_back(f);
            }
        }
        facets.files = static_cast<std::uint64_t>(
                dva::log::reader::discover_log_files(current_logs_root().toStdString()).size());
        filters_->set_candidates(facets, *event_catalog_);
    }
}

QString LogViewerPage::current_logs_root() const
{
    const std::string session_dir = dva::log::current_session_dir();
    if (!session_dir.empty()) {
        // 会话目录形如 logs/<session>；其父目录是 logs 根。
        const std::filesystem::path dir(session_dir);
        return QString::fromStdString(dir.parent_path().string());
    }
    return QStringLiteral("logs");
}

void LogViewerPage::render_page()
{
    // 分页仍在 UI 侧切片，**不改** worker 返回全量字符串行的协议（§7.3）。
    // 换 model 只是为了不再每次翻页重建 1000 个 `QTableWidgetItem`。
    const int page_size = qMax(1, page_size_value_);
    const int total_pages = (all_rows_.size() + page_size - 1) / page_size;
    const int begin = page_index_ * page_size;
    const int end = qMin(begin + page_size, all_rows_.size());
    table_model_->set_rows(all_rows_, begin, end);
    // 换页后旧选中行已经不存在了，详情要跟着收起，否则会展示上一页的行。
    show_detail(-1);
    page_label_->setText(QStringLiteral("第 %1 / %2 页（%3 条）")
                                 .arg(total_pages == 0 ? 0 : page_index_ + 1)
                                 .arg(total_pages)
                                 .arg(all_rows_.size()));
    previous_page_btn_->setEnabled(page_index_ > 0);
    next_page_btn_->setEnabled(page_index_ + 1 < total_pages);
}

void LogViewerPage::on_previous_page()
{
    if (page_index_ > 0) {
        --page_index_;
        render_page();
    }
}

void LogViewerPage::on_next_page()
{
    const int page_size = qMax(1, page_size_value_);
    const int total_pages = (all_rows_.size() + page_size - 1) / page_size;
    if (page_index_ + 1 < total_pages) {
        ++page_index_;
        render_page();
    }
}

void LogViewerPage::showEvent(QShowEvent *event)
{
    DvaPageBase::showEvent(event);
    refresh();
}

} // namespace shell
} // namespace ui
} // namespace dva
