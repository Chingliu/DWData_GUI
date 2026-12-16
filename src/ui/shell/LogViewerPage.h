// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 「日志记录」页（LOG-DESIGN §7）。后台读取全部会话与轮转日志，支持过滤。
//
// 纪律（§7.4 冻结）：
//   * 文件发现、扫描、解析、过滤**全部在后台线程**，UI 线程只接收结果并刷新表格；
//   * 不直接解析 JSONL——统一走 `dva::log::reader`（platform，L-D12）；
//   * "全部日志"指所有可发现会话 + 轮转文件，不只是当前会话。

#pragma once

#include "DvaPageBase.h"
#include "dva/platform/LogReader.h"

#include <QString>
#include <QStringList>

#include <memory>

#include <QObject>
#include <QString>

class ElaTableView;
class QCheckBox;
class QComboBox;
class QTimer;
class QPushButton;
class QLabel;
class QThread;
class QVBoxLayout;

namespace dva {
namespace ui {
namespace shell {

class LogEventCatalog;
class LogFilterPanel;
class LogTableModel;
class LogViewerWorker;

// 后台工作者（独立 QObject + Q_OBJECT，moc 由 qt5_wrap_cpp 生成）。
// 只接收纯值请求、只发出 QStringList——不跨线程搬运平台类型。
class LogViewerWorker : public QObject
{
    Q_OBJECT
public:
    struct Request
    {
        QString logs_root;
        bool any_level = true;
        QString level;
        bool any_channel = true;
        QString channel;
        QString text;
        QString session;
        QString category;
        QString event;
        QString task;
        QString module;
        QString span_id;
        QString time_from;
        QString time_to;
        /// 用户显式点「查询」时置位：即使条件没变也重置游标做全量扫描（§4.2）。
        /// 2 秒定时器的增量读不置位，继续用游标只取新增行。
        bool force_full_scan = false;
        /// 跟随读：时间边界每秒在走，但不能因此重置游标做全量重扫——
        /// 跟随只要把新增的最新日志追加进来（2026-11-09 用户口径）。
        bool follow_read = false;
    };

public slots:
    void run(const Request &request);

private:
    dva::log::reader::Cursor cursor_; // TODO header must include LogReader type
    QString last_filter_key_;
    bool first_run_ = true;
    static constexpr int kFacetCap = 200; ///< 每维度候选上限（§5.2）

signals:
    /// `matched` 是**正常记录**的命中数（不含损坏行）。空态判定必须用它：
    /// 损坏行在被过滤条件排除时仍会返回（§7.3 不静默跳过），只看行数会把
    /// "一条都没匹配上、只剩损坏行"错当成"有结果"。
    ///
    /// `facet_values` 是各维度候选值的扁平编码（`维度号 \x1f 值 \x1f 计数`，维度
    /// 之间用 `\x1e` 分隔）。**不跨线程搬 `Facets` 结构**：worker 与 UI 之间只传
    /// 纯字符串，和 `rows` 走同一条纪律（平台类型不过线程边界）。
    ///
    /// `full_scan` 区分这一轮是"重置游标后的全量结果"还是"只含本轮新增行的
    /// 增量结果"。带游标的 `query_follow` 只回新增行，UI 不能拿它覆盖整张表
    /// （2026-11-09 现场：勾实时跟随后 2 秒表格变空）。
    void finished(QStringList rows, QString summary, int matched, QString facet_values,
                  bool full_scan);
};

class LogViewerPage final : public DvaPageBase
{
    Q_OBJECT
public:
    explicit LogViewerPage(ShellContext &ctx, QWidget *parent = nullptr);
    ~LogViewerPage() override;

    /// 把查询区的草稿条件提交为已应用条件（等价于点一次「查询」的前半段）。
    /// 返回 false 表示条件非法（已给出提示、不该发请求）。
    bool commit_filters(bool *changed);

    /// 按**已应用条件**触发一次后台查询（进入页面时、点「查询」时调用）。
    void refresh();

    /// 查询区控件（用例按 `objectName` 取；这里只是给页面自己的装配用）。
    LogFilterPanel *filter_panel() const { return filters_; }

protected:
    void showEvent(QShowEvent *event) override;

private:
    void on_worker_finished(const QStringList &rows, QString summary, int matched,
                            QString facet_values, bool full_scan);
    QString current_logs_root() const;
    void render_page();
    void on_previous_page();
    void on_next_page();
    void set_empty_state(const QString &text, bool show_reset);
    /// 把表格里第 `row` 行（当前页内下标）的全部字段展开到详情区（§3 / A12）。
    void show_detail(int row);

    QWidget *build_filter_card();
    QWidget *build_table_card();

    LogFilterPanel *filters_ = nullptr;
    QCheckBox *follow_check_ = nullptr;
    QTimer *follow_timer_ = nullptr;
    QLabel *summary_ = nullptr;
    QLabel *empty_label_ = nullptr;
    QPushButton *empty_reset_btn_ = nullptr;
    LogTableModel *table_model_ = nullptr;
    ElaTableView *table_ = nullptr;
    QLabel *detail_ = nullptr;
    QComboBox *page_size_ = nullptr;
    int page_size_value_ = 100;
    QPushButton *previous_page_btn_ = nullptr;
    QPushButton *next_page_btn_ = nullptr;
    QLabel *page_label_ = nullptr;
    QStringList all_rows_;
    /// 已显示结果里**正常记录**的累计命中数。增量读的 `matched` 只是本轮新增，
    /// 空态必须看累计值，否则 0 条新增就被误判成"没有匹配记录"。
    int matched_total_ = 0;
    int page_index_ = 0;

    std::unique_ptr<LogEventCatalog> event_catalog_; ///< `ops/log-events.json`（S3）
    QString last_facet_values_;
    std::unique_ptr<LogViewerWorker> worker_;
    QThread *worker_thread_ = nullptr;
    bool busy_ = false;
    bool follow_enabled_ = false;
    /// 只在点「查询」到 `refresh()` 之间为 true；读一次即清零。
    bool force_full_scan_ = false;
};

} // namespace shell
} // namespace ui
} // namespace dva

// `Request` 要经 `QMetaObject::invokeMethod(..., Q_ARG(Request, ...))` 跨线程投递，
// 而**跨线程的 queued 连接必须认识这个类型**。不注册的后果是 Qt 运行时打印
// "Cannot queue arguments of type 'LogViewerWorker::Request'" 并**静默丢弃**那次
// 调用——页面上表现就是"点刷新永远停在'正在读取…'"、表格永远是空的。
// 2026-11-05 审计补 E-5 用例（`tests/p9/log_viewer_page.cpp`）时实测复现。
Q_DECLARE_METATYPE(dva::ui::shell::LogViewerWorker::Request)
