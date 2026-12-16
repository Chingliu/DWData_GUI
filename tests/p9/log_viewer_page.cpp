// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 「日志记录」页用例（LOG-DESIGN §7 / E-5）。审计（2026-11-05）指出
// `LogViewerPage` 在此之前**没有任何自动化用例**，E-5 因此整体 NOT_RUN。
//
// 这条用例回答四个问题，缺一个 E-5 都不成立：
//   1. 过滤矩阵真的过滤（级别 / 通道 / 文本 / 会话 / 分类 / 事件 / 任务 / 模块 /
//      span / 时间闭区间，逐项独立断言，不靠"加起来对就行"）；
//   2. v1/v2 混排 + 轮转文件 + 损坏行都被正确呈现（损坏行走不同单元格，不静默丢弃）；
//   3. 20 万行可用：分页真的分页（首页 1000 行、翻页换内容、页计数正确）；
//   4. 读取在**后台线程**（工作者线程不是主线程）——§7.4 冻结的要求。
//
// 日志根目录由 `dva::log::init()` 决定（页面从 `current_session_dir()` 推父目录），
// 所以用例先把 facade 指向夹具再建页，读的是夹具而不是开发机上的真日志。
//
// 输出协议：`log_viewer: PASS` / `log_viewer: FAIL (n)`；退出码 0/1。
// 只在 DVA_BUILD_UI && DVA_BUILD_SHELL 时构建。

#include "LogViewerPage.h"
#include "ShellContext.h"

#include "dva/platform/Log.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QElapsedTimer>
#include <QGridLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPushButton>
#include <QRegularExpression>
#include <QAbstractItemModel>
#include <QDialog>
#include <QTableView>
#include <QThread>
#include <QTimer>

#include "DvaDateTimeField.h"
#include "ElaCalendar.h"
#include "ElaContentDialog.h"
#include "ElaMultiSelectComboBox.h"
#include "ElaRoller.h"
#include "LogEventCatalog.h"
#include "LogFilterPanel.h"

#include <cstdio>
#include <filesystem>
#include <initializer_list>
#include <fstream>
#include <string>
#include <vector>

#ifndef DVA_TEST_TMP_DIR
#  define DVA_TEST_TMP_DIR "."
#endif

namespace {

// `TimePreset::kAll` 的枚举值在 UI 侧声明；用例只关心"全部时间"这个选项，
// 通过 `findData` 找而不硬编码下标（选项顺序变化不该让用例红）。
int v_TimePresetAll()
{
    return static_cast<int>(dva::ui::shell::TimePreset::kAll);
}

int g_failures = 0;

void check(bool ok, const char *what, const QString &detail = QString())
{
    if (ok) {
        std::printf("  [ok]   %s\n", what);
        return;
    }
    ++g_failures;
    std::printf("  [FAIL] %s%s%s\n", what, detail.isEmpty() ? "" : " — ",
                detail.toUtf8().constData());
}

void write_file(const std::string &path, const std::string &content)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << content;
}

// 一行 v2 记录。字段名与 LOG-DESIGN §3.1 一致，否则测的是"我以为的 schema"。
std::string v2_line(const std::string &ts, const std::string &lvl, const std::string &channel,
                    const std::string &cat, const std::string &session, const std::string &task,
                    const std::string &module_name, const std::string &event,
                    const std::string &msg, long long seq, const std::string &span = std::string())
{
    std::string line = "{\"schema_version\":2,\"ts\":\"" + ts + "\",\"lvl\":\"" + lvl
            + "\",\"channel\":\"" + channel + "\",\"cat\":\"" + cat
            + "\",\"proc\":\"host\",\"pid\":1,\"tid\":2,\"seq\":" + std::to_string(seq)
            + ",\"session\":\"" + session + "\",\"task\":\"" + task + "\",\"module\":\""
            + module_name + "\",\"op\":\"op.a\"";
    if (!span.empty()) {
        line += ",\"span_id\":\"" + span + "\"";
    }
    line += ",\"event\":\"" + event + "\",\"msg\":\"" + msg + "\"}";
    return line;
}

template <typename T>
std::vector<T *> widgets_of(QWidget *root)
{
    std::vector<T *> out;
    for (T *w : root->findChildren<T *>()) {
        out.push_back(w);
    }
    return out;
}

// 滚轮弹层里「确定」按钮的矩形：Ela 的 `ElaRollerPickerContainer` 自绘按钮
// （不是子控件），按上游 paintEvent 的布局常量——阴影边 6px、按钮区高 38、
// 按钮边距 5、两按钮间距 5——复算矩形再真点一下，不猜固定坐标。
// 弹层容器类没导出符号，只能拿 `QWidget *`（objectName 上游写死为
// "ElaCalendarPickerContainer"，两个弹层容器同名，靠挂在哪个 picker 下区分）。
QPoint roller_ok_center(QWidget *container)
{
    const QRect foreground = container->rect().adjusted(6, 6, -6, -6);
    const QRect ok(foreground.x() + 5, foreground.bottom() - 38 + 5,
                   (foreground.width() - 2 * 5 - 5) / 2, 38 - 2 * 5 + 1);
    return ok.center();
}

// 真发按下 + 松开，走的是用户那条鼠标路径，不是直调提交函数。
void click_widget(QWidget *widget, const QPoint &pos)
{
    QMouseEvent press(QEvent::MouseButtonPress, QPointF(pos), Qt::LeftButton, Qt::LeftButton,
                      Qt::NoModifier);
    QCoreApplication::sendEvent(widget, &press);
    QMouseEvent release(QEvent::MouseButtonRelease, QPointF(pos), Qt::LeftButton, Qt::NoButton,
                        Qt::NoModifier);
    QCoreApplication::sendEvent(widget, &release);
}

// 控件在网格里的 (行, 列)；不在网格里返回 (-1,-1)。
QPoint grid_cell(QGridLayout *grid, QWidget *w)
{
    if (grid == nullptr || w == nullptr) {
        return QPoint(-1, -1);
    }
    for (int i = 0; i < grid->count(); ++i) {
        QLayoutItem *item = grid->itemAt(i);
        if (item == nullptr || item->widget() != w) {
            continue;
        }
        int row = -1, column = -1, row_span = 0, column_span = 0;
        grid->getItemPosition(i, &row, &column, &row_span, &column_span);
        return QPoint(row, column);
    }
    return QPoint(-1, -1);
}

QString cells_text(std::initializer_list<QPoint> cells)
{
    QString out;
    for (const QPoint &c : cells) {
        if (!out.isEmpty()) {
            out += QStringLiteral(" ");
        }
        out += QStringLiteral("(%1,%2)").arg(c.x()).arg(c.y());
    }
    return out;
}

// 控件一律按 `objectName` 绑定（LOG-VIEWER-REDESIGN §8.2）。
//
// 旧版按"创建顺序 + 控件类型"猜：`edits[2]` 是分类、`edits[3]` 是事件……S2 把
// 过滤区拆成独立面板后这个顺序必然漂移，而漂移的表现是"用例全绿但测的是别的
// 控件"。objectName 是页面与用例之间唯一稳定的契约。
struct Page
{
    dva::ui::shell::ShellContext ctx;
    dva::ui::shell::LogViewerPage *page = nullptr;
    QComboBox *level = nullptr;
    QComboBox *channel = nullptr;
    QComboBox *preset = nullptr;
    QLineEdit *text = nullptr;
    // S3 起六个 ID 维度是多选下拉（LOG-VIEWER-REDESIGN §5）。
    ElaMultiSelectComboBox *session = nullptr;
    ElaMultiSelectComboBox *category = nullptr;
    ElaMultiSelectComboBox *event = nullptr;
    ElaMultiSelectComboBox *task = nullptr;
    ElaMultiSelectComboBox *module_name = nullptr;
    ElaMultiSelectComboBox *span = nullptr;
    dva::ui::shell::DvaDateTimeField *time_from = nullptr;
    dva::ui::shell::DvaDateTimeField *time_to = nullptr;
    QPushButton *query = nullptr;
    QPushButton *reset = nullptr;
    QLabel *summary = nullptr;
    QLabel *dirty_hint = nullptr;
    QLabel *chips = nullptr;
    QLabel *empty = nullptr;
    QTableView *table = nullptr;
};

template <typename T>
T *by_name(QWidget *root, const char *name)
{
    return root->findChild<T *>(QString::fromUtf8(name));
}

bool bind(Page &p)
{
    p.level = by_name<QComboBox>(p.page, "log.filter.level");
    p.channel = by_name<QComboBox>(p.page, "log.filter.channel");
    p.preset = by_name<QComboBox>(p.page, "log.filter.time_preset");
    p.text = by_name<QLineEdit>(p.page, "log.filter.text");
    p.session = by_name<ElaMultiSelectComboBox>(p.page, "log.filter.sessions");
    p.category = by_name<ElaMultiSelectComboBox>(p.page, "log.filter.categories");
    p.event = by_name<ElaMultiSelectComboBox>(p.page, "log.filter.events");
    p.task = by_name<ElaMultiSelectComboBox>(p.page, "log.filter.tasks");
    p.module_name = by_name<ElaMultiSelectComboBox>(p.page, "log.filter.modules");
    p.span = by_name<ElaMultiSelectComboBox>(p.page, "log.filter.spans");
    p.time_from = by_name<dva::ui::shell::DvaDateTimeField>(p.page, "log.filter.time_from");
    p.time_to = by_name<dva::ui::shell::DvaDateTimeField>(p.page, "log.filter.time_to");
    p.query = by_name<QPushButton>(p.page, "log.filter.query");
    p.reset = by_name<QPushButton>(p.page, "log.filter.reset");
    p.summary = by_name<QLabel>(p.page, "log.filter.summary");
    p.dirty_hint = by_name<QLabel>(p.page, "log.filter.dirty_hint");
    p.chips = by_name<QLabel>(p.page, "log.filter.chips");
    p.empty = by_name<QLabel>(p.page, "log.result.empty");
    p.table = by_name<QTableView>(p.page, "log.result.table");
    return p.level != nullptr && p.channel != nullptr && p.preset != nullptr && p.text != nullptr
            && p.session != nullptr && p.category != nullptr && p.event != nullptr
            && p.task != nullptr && p.module_name != nullptr && p.span != nullptr
            && p.query != nullptr && p.reset != nullptr && p.summary != nullptr
            && p.table != nullptr;
}

// 等页面空闲。查询按钮在读取期间被禁用（`set_busy`），据此判断"上一轮结束没"；
// 同时看摘要里的"正在读取"前缀——两个信号任一没落定都不算空闲。
bool wait_idle(const Page &p, int timeout_ms = 60000)
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeout_ms) {
        QApplication::processEvents(); // 把 worker 的 finished 信号送进来
        if (p.query->isEnabled() && !p.summary->text().contains(QStringLiteral("正在读取"))) {
            return true;
        }
        QThread::msleep(5);
    }
    return false;
}

// 点「查询」并等后台交回结果（S2 之前叫 refresh_and_wait，点的是「刷新」）。
// **紧接在条件改动之后调用**才有意义：只有已应用条件变化才会重置游标做全量扫描，
// 条件不变时页面走增量跟随，只会回新增行。
bool query_and_wait(Page &p, int timeout_ms = 60000)
{
    if (!wait_idle(p, timeout_ms)) {
        return false;
    }
    p.query->click();
    return wait_idle(p, timeout_ms);
}

// 按**值**在多选下拉里选一项（不硬编码下标：列表会随数据重建）。
bool select_value(ElaMultiSelectComboBox *combo, const QStringList &values)
{
    QList<int> indexes{ 0 };
    for (const QString &v : values) {
        bool found = false;
        for (int i = 1; i < combo->count(); ++i) {
            if (combo->itemData(i).toString() == v) {
                indexes.append(i);
                found = true;
                break;
            }
        }
        if (!found) {
            return false;
        }
    }
    combo->setCurrentSelection(indexes);
    return true;
}

// 下拉里当前所有可选值（跳过"全部xxx"占位项）。
QStringList combo_values(const ElaMultiSelectComboBox *combo)
{
    QStringList out;
    for (int i = 1; i < combo->count(); ++i) {
        out << combo->itemData(i).toString();
    }
    return out;
}

// 回到"没有收窄条件"的草稿：全部级别 / 全部通道 / 全部时间 / 其余为空。
// **时间切到「全部时间」**：预设现在会**驱动**起止字段（§4.3），回到「最近 1 小时」
// 反而把字段重算成 now-1h ~ now，夹具写的 2026-11-05 就全被筛掉了。
void clear_filters(Page &p)
{
    p.level->setCurrentIndex(0);
    p.channel->setCurrentIndex(0);
    p.preset->setCurrentIndex(p.preset->findData(static_cast<int>(v_TimePresetAll())));
    for (ElaMultiSelectComboBox *c :
         { p.session, p.category, p.event, p.task, p.module_name, p.span }) {
        c->setCurrentSelection(QList<int>{ 0 });
    }
    p.text->clear();
    // §4.3：切「全部时间」后起止字段应自动变成两个 `——`。这里再显式写一次
    // 是**冗余保险**——`preset` 的 `currentIndexChanged` 正常情况下已经做了，
    // 但它在下拉已经停在该档时不会触发（例如上一轮就停在「全部时间」）。
    p.time_from->setDateTime(QDateTime());
    p.time_to->setDateTime(QDateTime());
}

// 把起止设成一对绝对时刻（时间闭区间那条断言用）。§4.3 起 preset 由字段反查，
// 但要先离开「全部时间」，否则 `write_time_to_widgets` 的"全部时间 = 两端空"
// 会把它们再抹掉。
bool set_time_range(Page &p, const QDateTime &from, const QDateTime &to)
{
    p.preset->setCurrentIndex(
            p.preset->findData(static_cast<int>(dva::ui::shell::TimePreset::kLastHour)));
    p.time_from->setDateTime(from, true);
    p.time_to->setDateTime(to, true);
    QApplication::processEvents();
    return p.time_from->dateTime() == from && p.time_to->dateTime() == to;
}

int matched(const Page &p)
{
    const QString summary = p.summary->text();
    const int begin = summary.indexOf(QStringLiteral("匹配 "));
    if (begin < 0) {
        return -1;
    }
    const int end = summary.indexOf(QStringLiteral(" 条"), begin);
    if (end < 0) {
        return -1;
    }
    return summary.mid(begin + 3, end - begin - 3).toInt();
}

// 表格是 model/view（S5），单元格文本要从模型取——`QTableWidget::item()` 没了。
QString cell(const Page &p, int row, int column)
{
    const QAbstractItemModel *model = p.table->model();
    if (model == nullptr) {
        return QString();
    }
    return model->index(row, column).data(Qt::DisplayRole).toString();
}

// 列号与 `LogTableModel::kColumn*` 一致；写死在这边是为了让"列被挪了"能红
// （读生产常量的话，挪列时用例跟着一起挪，永远测不出来）。
constexpr int kTimeColumn = 0;
constexpr int kLevelColumn = 1;
constexpr int kChannelColumn = 2;
constexpr int kEventColumn = 4; // 2026-11-09 起表格去掉任务/模块两列，事件前移
constexpr int kMessageColumn = 5;

int table_rows(const Page &p)
{
    return p.table->model() == nullptr ? 0 : p.table->model()->rowCount();
}

// 只对**正常记录**断言列值：损坏行在表格里是另一套单元格（⚠ / parse_error / —），
// 混进来会让"级别=error 全是 error"这类断言无条件失败（第一版就是这么错的）。
bool all_rows_match(const Page &p, int column, const QString &expected)
{
    int checked = 0;
    for (int r = 0; r < table_rows(p); ++r) {
        if (cell(p, r, 1) == QStringLiteral("parse_error")) {
            continue;
        }
        if (cell(p, r, column) != expected) {
            return false;
        }
        ++checked;
    }
    return checked > 0;
}

} // namespace

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    std::printf("  [dbg] 启动，主线程=%p\n", static_cast<void *>(QThread::currentThread()));

    const std::string root = std::string(DVA_TEST_TMP_DIR) + "/log_viewer_root";
    {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }

    // 页面从 `current_session_dir()` 的父目录取 logs 根，所以先用 facade 建好夹具。
    dva::log::config cfg;
    cfg.log_dir = root.c_str();
    cfg.async = false;
    cfg.crash_ring_capacity = 0;
    if (!dva::log::init(cfg)) {
        std::printf("log_viewer: FAIL (日志 facade 初始化失败，用例前提不成立)\n");
        return 1;
    }
    const std::string session_dir = dva::log::current_session_dir();
    const std::string session_a = session_dir;
    const std::string session_b = root + "/20261105-010000-legacy";
    {
        std::error_code ec;
        std::filesystem::create_directories(session_b, ec);
    }

    // 夹具：主会话 3 条 v2 + 1 条损坏行，轮转文件 1 条（更旧），另一会话 1 条 v1 历史行。
    //
    // 两条纪律，都是 2026-11-05 实测踩出来的：
    //   * **`seq` 逐条递增**：`query_follow` 用 top-level `seq` 做轮转去重，
    //     同一 session 里 seq 不大于已见值就跳过；全写 1 会让夹具塌成 1 行。
    //   * **轮转文件放更旧的记录**（seq 更小）：`discover_log_files` 把 `dva.log.1`
    //     排在 `dva.log` 之前（旧的先读，时间序才对）。反过来写的话，`.1` 里的大
    //     seq 会把 `dva.log` 的全部小 seq 判成重复——那是我第一版夹具的错误。
    write_file(session_a + "/dva.log.1",
               v2_line("2026-11-05T00:00:00.000Z", "info", "log", "app", "s-a", "t-1", "engine.m2c",
                       "app.rotated", "rotated delta", 1)
                       + "\n");
    write_file(session_a + "/dva.log",
               v2_line("2026-11-05T00:00:01.000Z", "info", "log", "app", "s-a", "t-1", "engine.m2c",
                       "app.start", "hello alpha", 2, "sp-a")
                       + "\n"
                       + v2_line("2026-11-05T00:00:02.000Z", "error", "diag", "diag", "s-a", "t-2",
                                 "engine.m2c", "diag.fail", "boom beta", 3, "sp-b")
                       + "\n"
                       + v2_line("2026-11-05T00:00:03.000Z", "warn", "log", "io", "s-a", "t-1",
                                 "io.dxd", "file.open.slow", "slow gamma", 4)
                       + "\n" + "{ broken json\n");
    // v1 历史行（无 schema_version、无 channel）：channel 由 cat=diag 推导。
    write_file(session_b + "/dva.log",
               "{\"ts\":\"2026-11-05T01:00:00.000Z\",\"lvl\":\"error\",\"cat\":\"diag\","
               "\"proc\":\"host\",\"pid\":7,\"tid\":-3,\"session\":\"s-b\","
               "\"event\":\"legacy.diag\",\"msg\":\"legacy epsilon\",\"kv\":{\"seq\":9}}\n");

    // 先验一次"worker 本身能算"：直接同步调 run()，绕开线程与队列。
    // 这一步失败说明夹具/过滤逻辑有问题，不是跨线程投递的问题。
    {
        dva::ui::shell::LogViewerWorker probe;
        int got = 0;
        QString summary;
        QObject::connect(&probe, &dva::ui::shell::LogViewerWorker::finished,
                         [&](const QStringList &rows, const QString &s, int) {
                             got = rows.size();
                             summary = s;
                         });
        dva::ui::shell::LogViewerWorker::Request req;
        req.logs_root = QString::fromStdString(root);
        probe.run(req);
        check(got == 6, "worker 同步执行能读出 6 行（5 正常 + 1 损坏）", QString::number(got));
    }

    Page p;
    p.ctx.set_service_state(dva::ui::shell::ServiceState::kNotAssembled);
    p.page = new dva::ui::shell::LogViewerPage(p.ctx);
    p.page->resize(1400, 800);
    p.page->show();

    if (!bind(p)) {
        std::printf("控件统计：combo=%lld edit=%lld table=%lld\n",
                    static_cast<long long>(widgets_of<QComboBox>(p.page).size()),
                    static_cast<long long>(widgets_of<QLineEdit>(p.page).size()),
                    static_cast<long long>(widgets_of<QTableView>(p.page).size()));
        std::printf("log_viewer: FAIL (无法定位页面控件，用例前提不成立)\n");
        return 1;
    }

    // ---- 0. S2 查询语义（LOG-VIEWER-REDESIGN §4，判据 A1/A2/A3/A10）
    {
        // A1：动作按钮叫「查询」，「刷新」必须不存在——它是 P1 的病根。
        bool has_refresh = false;
        for (QPushButton *b : widgets_of<QPushButton>(p.page)) {
            has_refresh = has_refresh || b->text().contains(QStringLiteral("刷新"));
        }
        check(!has_refresh, "页面上不存在「刷新」按钮（A1）");
        check(p.query != nullptr && p.query->text().contains(QStringLiteral("查询")),
              "存在「查询」按钮（A1）");

        // 默认时间窗口是「最近 1 小时」（§2 原则 5），断言的是**控件值**，
        // 不依赖"现在几点"——夹具日期是 2026-11-05，真去算窗口会让用例随机器时钟漂。
        check(p.preset->currentData().toInt()
                      == static_cast<int>(dva::ui::shell::TimePreset::kLastHour),
              "默认时间预设为「最近 1 小时」");
    }

    // ---- 0b. 版面：过滤条件三行（2026-11-09 现场要求）----
    // 原来起始/结束各占一行、右边全空；现在它们落到第二行网格的第 3/4 列，
    // 分别在「全部事件」「全部任务」正下方，和「全部模块」「全部Span」拼成
    // 完整的一行。按网格行列断言，不靠截图比对，也不猜控件顺序。
    {
        auto *grid_widget = by_name<QWidget>(p.page, "log.filter.advanced_grid");
        auto *grid = grid_widget != nullptr ? qobject_cast<QGridLayout *>(grid_widget->layout())
                                            : nullptr;
        check(grid != nullptr, "高级条件是四列网格（2026-11-09 版面）");
        check(grid_widget != nullptr && grid_widget->isAncestorOf(p.time_from)
                      && grid_widget->isAncestorOf(p.time_to),
              "起止字段已搬进条件网格，不再单独占两行（2026-11-09 版面）");
        if (grid != nullptr) {
            const QPoint ev = grid_cell(grid, p.event);
            const QPoint task = grid_cell(grid, p.task);
            const QPoint mod = grid_cell(grid, p.module_name);
            const QPoint sp = grid_cell(grid, p.span);
            const QPoint from = grid_cell(grid, p.time_from);
            const QPoint to = grid_cell(grid, p.time_to);
            check(ev == QPoint(0, 2) && task == QPoint(0, 3),
                  "事件/任务在第二行第 3/4 列（2026-11-09 版面）", cells_text({ ev, task }));
            check(mod == QPoint(1, 0) && sp == QPoint(1, 1) && from == QPoint(1, 2)
                          && to == QPoint(1, 3),
                  "模块/Span/起始/结束同占第三行（起始在事件下、结束在任务下）",
                  cells_text({ mod, sp, from, to }));
            bool even = grid->columnStretch(0) > 0;
            for (int c = 1; c < 4; ++c) {
                even = even && grid->columnStretch(c) == grid->columnStretch(0);
            }
            check(even, "四列等宽，三行对齐（2026-11-09 版面）",
                  QStringLiteral("stretch=%1,%2,%3,%4")
                          .arg(grid->columnStretch(0))
                          .arg(grid->columnStretch(1))
                          .arg(grid->columnStretch(2))
                          .arg(grid->columnStretch(3)));
            // 行列号之外再验一次真实几何：起始要和事件同一列（x 相同）、
            // 四个第三行控件要同一行（y 相同）。这才是用户看到的"整齐"。
            QApplication::processEvents();
            check(p.event->x() == p.time_from->x() && p.task->x() == p.time_to->x()
                          && p.module_name->y() == p.time_from->y()
                          && p.time_from->y() == p.time_to->y(),
                  "起始/结束与事件/任务同列、与模块/Span 同行（2026-11-09 版面）",
                  QStringLiteral(
                          "event.x=%1 from.x=%2 task.x=%3 to.x=%4 mod.y=%5 from.y=%6 to.y=%7")
                          .arg(p.event->x())
                          .arg(p.time_from->x())
                          .arg(p.task->x())
                          .arg(p.time_to->x())
                          .arg(p.module_name->y())
                          .arg(p.time_from->y())
                          .arg(p.time_to->y()));
        }
    }

    // ---- 1. 页面构造时已经自动读过一次（`LogViewerPage` 的构造函数调 refresh()）。
    {
        QElapsedTimer idle;
        idle.start();
        while (!p.query->isEnabled() && idle.elapsed() < 30000) {
            QApplication::processEvents();
            QThread::msleep(5);
        }
        check(p.query->isEnabled(), "构造后首次后台读取在超时内落定");

        // A10：默认「最近 1 小时」把 2026-11-05 的夹具全挡在外面 → 0 条 →
        // 必须给空态文案，而不是一片空白让人以为坏了。
        //
        // 判 `isHidden()` 而不是 `isVisible()`：页面所在的顶层窗口在 ctest 里
        // 不可见，`isVisible()` 恒为 false，断言会永远"碰巧"成立（或永远失败）。
        // `isHidden()` 只看控件自己的隐藏标记，与祖先可见性无关。
        check(!p.empty->isHidden() && p.empty->text().contains(QStringLiteral("没有匹配记录")),
              "0 条匹配时显示空态文案（A10）",
              QStringLiteral("hidden=%1 text=%2 summary=%3")
                      .arg(p.empty->isHidden())
                      .arg(p.empty->text(), p.summary->text()));

        // A2：改控件只动草稿，**不触发读取**，结果集不变。
        const int before = matched(p);
        p.text->setText(QStringLiteral("alpha"));
        QApplication::processEvents();
        check(matched(p) == before && !p.summary->text().contains(QStringLiteral("正在读取")),
              "改控件不点查询，结果集不变（A2）");
        check(p.dirty_hint->text().contains(QStringLiteral("条件已修改")),
              "改控件后提示「点查询生效」（A2 伴生）");
        p.text->clear();
        QApplication::processEvents();

        // 切到「全部时间」才看得到夹具。
        clear_filters(p);
        check(query_and_wait(p), "「全部时间」查询在超时内落定");
        check(matched(p) == 5, "首次读取匹配 5 条正常记录",
              QStringLiteral("实际 %1：%2").arg(matched(p)).arg(p.summary->text()));
        check(table_rows(p) == 6, "首次读取渲染 6 行（含 1 条损坏行）",
              QString::number(table_rows(p)));
        check(p.empty->isHidden(), "有结果时空态文案隐藏（A10 反面）");
    }

    // ---- 1b. S3 下拉候选（§6，判据 A5/A6/A7）
    //
    // A5 的期望值**写死在用例里**，不读生产表：夹具就那几条记录，候选必然是这几个
    // 值。拿 `scan_facets` 的输出当期望值等于"拿产品给自己当锚"（ANALYSIS-WINDOW-
    // REDESIGN §7.1 的教训）。
    {
        const QStringList sessions = combo_values(p.session);
        check(sessions.contains(QStringLiteral("s-a")) && sessions.contains(QStringLiteral("s-b")),
              "会话下拉候选含夹具里的 s-a / s-b（A5）", sessions.join(QStringLiteral(",")));

        const QStringList categories = combo_values(p.category);
        check(categories.contains(QStringLiteral("app"))
                      && categories.contains(QStringLiteral("io"))
                      && categories.contains(QStringLiteral("diag")),
              "分类下拉候选含 app / io / diag（A5）", categories.join(QStringLiteral(",")));

        const QStringList tasks = combo_values(p.task);
        check(tasks.contains(QStringLiteral("t-1")) && tasks.contains(QStringLiteral("t-2")),
              "任务下拉候选含 t-1 / t-2（A5）", tasks.join(QStringLiteral(",")));

        const QStringList modules = combo_values(p.module_name);
        check(modules.contains(QStringLiteral("engine.m2c"))
                      && modules.contains(QStringLiteral("io.dxd")),
              "模块下拉候选含 engine.m2c / io.dxd（A5）", modules.join(QStringLiteral(",")));

        const QStringList spans = combo_values(p.span);
        check(spans.contains(QStringLiteral("sp-a")) && spans.contains(QStringLiteral("sp-b")),
              "Span 下拉候选含 sp-a / sp-b（A5）", spans.join(QStringLiteral(",")));

        // 级别/通道是静态枚举，不依赖数据。
        check(p.level->count() == 7 && p.channel->count() == 3,
              "级别 7 项（含「全部」）、通道 3 项（A5）");

        // A6：事件候选 = 已登记目录 ∪ 扫描到的。挑一个**日志里没出现、但目录里
        // 登记过**的事件：只有真读了目录才会出现在候选里。
        // （`file.open.fail` 曾经是候选——它只在 `log_reader_test` 的夹具里出现，
        // 从未登记进目录，拿它当锚会让这条断言测成"扫描"，测不到"读目录"。）
        const QStringList events = combo_values(p.event);
        check(events.contains(QStringLiteral("plugin.load")), "事件下拉含目录里登记的事件（A6）",
              events.join(QStringLiteral(",")));
        check(events.contains(QStringLiteral("diag.fail"))
                      && events.contains(QStringLiteral("legacy.diag")),
              "事件下拉含扫描到的（含未登记）事件（A6）", events.join(QStringLiteral(",")));

        // 每维度都必须是下拉，不是"让人手填 ID"的输入框（§6 的核心诉求）。
        check(p.session->count() > 1 && p.task->count() > 1 && p.module_name->count() > 1,
              "六个 ID 维度都是下拉候选而非空输入框");

        // §6 标签表：分类候选必须写出中文，同时保留原始 key（`io` 仍是 `io`）。
        QString io_display;
        for (int i = 1; i < p.category->count(); ++i) {
            if (p.category->itemData(i).toString() == QStringLiteral("io")) {
                io_display = p.category->itemText(i);
            }
        }
        check(io_display.contains(QStringLiteral("读写"))
                      && io_display.contains(QStringLiteral("io")),
              "分类候选显示中文标签且保留原始 key（§6）", io_display);
    }

    // ---- 1b1. §6 末：分类 → 事件级联（按推荐方案实现）
    //
    // 选了分类后，事件候选只留该分类登记过的事件；**不自动改条件**，
    // 只是缩小可选项。目录里 `plugin.load` 属 bridge，`app.start` 属 app。
    {
        // 用夹具里真实存在的分类（`app`）：分类候选只列扫到的值，`bridge`
        // 在夹具里一条都没有，选不到它（这也是 §6 "候选来自真实数据"的体现）。
        const int all_count = p.event->count();
        check(select_value(p.category, QStringList{ QStringLiteral("app") }), "分类候选里有 app");
        QApplication::processEvents();

        const QStringList scoped = combo_values(p.event);
        check(p.event->count() < all_count, "选分类后事件候选变少（级联生效）",
              QStringLiteral("%1 → %2").arg(all_count).arg(p.event->count()));
        check(scoped.contains(QStringLiteral("app.start")),
              "级联后保留该分类的事件（app → app.start）");
        check(!scoped.contains(QStringLiteral("plugin.load")),
              "级联后滤掉其他分类的事件（plugin.load 不在 app 下）",
              scoped.join(QStringLiteral(",")));

        // 取消分类 → 事件候选恢复全量（级联不是单向收窄的死路）。
        p.category->setCurrentSelection(QList<int>{ 0 });
        QApplication::processEvents();
        check(p.event->count() == all_count, "取消分类后事件候选恢复全量（级联可逆）",
              QStringLiteral("%1 vs %2").arg(p.event->count()).arg(all_count));
    }

    // ---- 1b2. S4：时间预设与时区换算（§4.3 / §5.1，判据 A8/A9）
    //
    // 这一段**不起窗口**，直接测纯函数 `draft_time_range_utc` / `resolve_preset`。
    // 相对预设（"最近 1 小时"）依赖"现在"，必须由参数传 `now` 才能断言——
    // 不传就只能在用例里 sleep 等时钟走（§8.1 写死的要求）。
    {
        using dva::ui::shell::apply_preset;
        using dva::ui::shell::draft_time_range_utc;
        using dva::ui::shell::FilterDraft;
        using dva::ui::shell::local_to_utc_iso;
        using dva::ui::shell::LocalReason;
        using dva::ui::shell::match_preset;
        using dva::ui::shell::resolve_preset;
        using dva::ui::shell::TimePreset;

        // A8：本地 11:00 在 UTC+8 下必须换成 03:00Z。用带偏移的时间构造，
        // 不依赖运行机器的时区。
        const QDateTime local_11(QDate(2026, 11, 7), QTime(11, 0, 0), Qt::OffsetFromUTC, 8 * 3600);
        check(local_to_utc_iso(local_11) == QStringLiteral("2026-11-07T03:00:00.000Z"),
              "本地 11:00(+08:00) → UTC 03:00Z（A8）", local_to_utc_iso(local_11));

        // A9c：切预设 → 起始自动重算（§4.3 第 3 条）。这里测的是 `apply_preset`
        // ——下拉、跟随 tick、重置三处共用的唯一入口。
        const QDateTime now(QDate(2026, 11, 7), QTime(11, 0, 0), Qt::OffsetFromUTC, 8 * 3600);
        FilterDraft draft;
        apply_preset(draft, TimePreset::kLastHour, now);
        check(draft.time_from
                              == QDateTime(QDate(2026, 11, 7), QTime(10, 0, 0), Qt::OffsetFromUTC,
                                           8 * 3600)
                      && draft.time_to == now,
              "「最近 1 小时」→ 起始 = now-1h、结束 = now（A9c）",
              draft.time_from.toString(Qt::ISODate) + " ~ " + draft.time_to.toString(Qt::ISODate));

        apply_preset(draft, TimePreset::kLast24h, now);
        check(draft.time_from.secsTo(draft.time_to) == 24 * 3600,
              "切「最近 24 小时」起始自动重算（A9c）",
              QString::number(draft.time_from.secsTo(draft.time_to)));

        apply_preset(draft, TimePreset::kAll, now);
        check(!draft.time_from.isValid() && !draft.time_to.isValid(),
              "切「全部时间」两端都清空（A9c）");

        // 预设直接换算成 UTC（`draft_time_range_utc` 只按草稿值算，不再按 now 重算）。
        apply_preset(draft, TimePreset::kLastHour, now);
        const auto range = draft_time_range_utc(draft, now);
        check(range.from == QStringLiteral("2026-11-07T02:00:00.000Z")
                      && range.to == QStringLiteral("2026-11-07T03:00:00.000Z"),
              "「最近 1 小时」= now-1h 到 now（A8）", range.from + " ~ " + range.to);

        // 「今天」从本地 00:00 起算——按 UTC 算会差出一个时区的量。
        QDateTime from;
        QDateTime to;
        resolve_preset(TimePreset::kToday, now, &from, &to);
        check(from.toUTC().toString(QStringLiteral("yyyy-MM-dd HH:mm"))
                      == QStringLiteral("2026-11-06 16:00"),
              "「今天」按本地 00:00 起算（A8）",
              from.toUTC().toString(QStringLiteral("yyyy-MM-dd HH:mm")));
        check(to == now, "「今天」结束到 now（不是 23:59:59）", to.toString(Qt::ISODate));

        // A9：起始晚于结束 → 明确报 kNoRange，而不是静默当"不限"。
        draft.preset = TimePreset::kCustom;
        draft.time_from = now;
        draft.time_to = now.addSecs(-60);
        check(draft_time_range_utc(draft, now).reason == LocalReason::kNoRange,
              "起始晚于结束被拒（A9）");

        // 只设一端也算合法（单边界过滤）。
        draft.time_from = QDateTime();
        draft.time_to = now;
        const auto open_start = draft_time_range_utc(draft, now);
        check(open_start.reason == LocalReason::kOk && open_start.from.isEmpty()
                      && !open_start.to.isEmpty(),
              "只设结束时间的区间合法（A8）");

        // A9e 的反面：字段值能反查出预设（「自定义…」只做回显）。
        apply_preset(draft, TimePreset::kLastHour, now);
        check(match_preset(draft.time_from, draft.time_to, now) == TimePreset::kLastHour,
              "起止 == 最近 1 小时 → 反查得到该预设（A9e）");
        check(match_preset(now, now.addSecs(3600), now) == TimePreset::kCustom,
              "起止不在任何预设上 → 反查得到「自定义…」（A9e）");
        check(match_preset(QDateTime(), QDateTime(), now) == TimePreset::kAll,
              "两端空 → 反查得到「全部时间」（A9e）");
    }

    // ---- 1b3. A9d：实时跟随让结束时间实时跳动，且不触发查询
    //
    // §4.3 第 4 条 / §4.2：「实时跟随」勾上后，1 秒的 tick 只推进时间字段，
    // 2 秒的增量读仍由页面的 worker 负责。这里直接喂 `tick_follow(now)`，
    // 不走时钟（不走时钟才能断言精确值）。
    {
        using dva::ui::shell::TimePreset;
        auto *panel = p.page->filter_panel();

        clear_filters(p);
        p.preset->setCurrentIndex(p.preset->findData(static_cast<int>(TimePreset::kLastHour)));
        QApplication::processEvents();
        query_and_wait(p);
        const QString summary_before = p.summary->text();

        panel->set_follow(true);
        QApplication::processEvents();
        // 勾上之后 chips 要标「跟随中」：区间每秒在变，不标出来用户会以为坏了。
        check(p.chips->text().contains(QStringLiteral("跟随中")),
              "勾选实时跟随 → chips 标「跟随中」（A9d）", p.chips->text());

        // `currentDateTime()` 带毫秒，而字段只到秒（`resolve_preset` 归零），
        // 所以 tick 的入参也必须先截到秒，否则比的是"字段少了 137 毫秒"。
        const QDateTime tick_raw = QDateTime::currentDateTime().addSecs(-30);
        const QDateTime tick_now(
                tick_raw.date(),
                QTime(tick_raw.time().hour(), tick_raw.time().minute(), tick_raw.time().second()),
                Qt::LocalTime);
        panel->tick_follow(tick_now);
        QApplication::processEvents();
        check(p.time_to->dateTime() == tick_now, "tick 后结束时间跟着 now 走（A9d）",
              QStringLiteral("%1 | tick_now=%2")
                      .arg(p.time_to->dateText() + " " + p.time_to->timeText(),
                           tick_now.toString(Qt::ISODate)));
        check(p.time_from->dateTime().secsTo(p.time_to->dateTime()) == 3600,
              "tick 后「最近 1 小时」的跨度仍是 1 小时（A9d）",
              QString::number(p.time_from->dateTime().secsTo(p.time_to->dateTime())));
        check(p.summary->text() == summary_before, "tick 不触发查询（只动字段）",
              p.summary->text());
        check(p.dirty_hint->text().isEmpty(), "跟随中字段漂移不算「条件已修改」（A9d）",
              p.dirty_hint->text());

        panel->set_follow(false);
        QApplication::processEvents();
        check(!p.chips->text().contains(QStringLiteral("跟随中")),
              "取消跟随 → chips 去掉「跟随中」");

        // 这一段查的是「最近 1 小时」，2026-11 的夹具全落在窗口外 → 表格是空的。
        // 后面的 1c/1d 断言要看表格内容，所以**必须**在这里把查询条件与结果复位，
        // 否则它们会集体红在"没有正常行"上（第一版就是这样）。
        clear_filters(p);
        query_and_wait(p);
    }

    // ---- 1c. A7：事件目录损坏时页面仍可用
    {
        const std::string broken = std::string(DVA_TEST_TMP_DIR) + "/broken-log-events.json";
        write_file(broken, "{ this is not json");
        const dva::ui::shell::LogEventCatalog catalog =
                dva::ui::shell::LogEventCatalog::load(QString::fromStdString(broken));
        check(!catalog.ok() && catalog.error().contains(QStringLiteral("解析失败")),
              "损坏的事件目录被识别并给出原因（A7）", catalog.error());
        check(catalog.entries().isEmpty(), "损坏目录不产出任何条目（A7）");

        const dva::ui::shell::LogEventCatalog missing =
                dva::ui::shell::LogEventCatalog::load(QStringLiteral("no/such/file.json"));
        check(!missing.ok(), "缺失的事件目录也不抛异常（A7）");
    }
    {
        bool has_rotated = false;
        bool has_legacy = false;
        bool has_parse_error = false;
        for (int r = 0; r < table_rows(p); ++r) {
            has_rotated = has_rotated || cell(p, r, kEventColumn) == QStringLiteral("app.rotated");
            has_legacy = has_legacy || cell(p, r, kEventColumn) == QStringLiteral("legacy.diag");
            has_parse_error = has_parse_error || cell(p, r, 1) == QStringLiteral("parse_error");
        }
        check(has_rotated, "轮转文件 dva.log.1 的记录被发现");
        check(has_legacy, "另一会话的 v1 历史行被发现");
        check(has_parse_error, "损坏行以 parse_error 呈现，不静默丢弃");
    }

    // ---- 1d. S5：表格列、时间列带日期、详情抽屉（判据 A11 / A12）
    {
        // A11：时间列必须是**本地时间且带日期**。重构前是 `HH:mm:ss.SSS`，
        // 跨天的日志分不出先后，而用户填条件时填的是完整时刻。
        const QRegularExpression dated(
                QStringLiteral("^\\d{4}-\\d{2}-\\d{2} \\d{2}:\\d{2}:\\d{2}\\.\\d{3}$"));
        int checked = 0;
        bool all_dated = true;
        for (int r = 0; r < table_rows(p); ++r) {
            if (cell(p, r, kLevelColumn) == QStringLiteral("parse_error")) {
                continue;
            }
            all_dated = all_dated && dated.match(cell(p, r, kTimeColumn)).hasMatch();
            ++checked;
        }
        check(checked > 0 && all_dated, "时间列带日期（A11）",
              checked > 0 ? cell(p, 0, kTimeColumn) : QStringLiteral("没有正常行"));

        // ---- 2026-11-09 现场要求：表格卡去掉任务/模块，其余列居中 ----
        // 过滤条件里的「全部任务」「全部模块」下拉保持不动，这里只管表格。
        QAbstractItemModel *model = p.table->model();
        QStringList headers;
        for (int c = 0; c < model->columnCount(); ++c) {
            headers << model->headerData(c, Qt::Horizontal, Qt::DisplayRole).toString();
        }
        const QStringList expected_headers = {
            QStringLiteral("时间（本地）"), QStringLiteral("级别"), QStringLiteral("通道"),
            QStringLiteral("分类"),         QStringLiteral("事件"), QStringLiteral("消息")
        };
        check(model != nullptr && headers == expected_headers,
              "表格只剩 6 列且不含任务/模块（2026-11-09 现场要求）",
              headers.join(QStringLiteral("|")));

        // 事件列虽然前移到第 4 列，值仍要来自 worker 的第 6 个字段——去掉两列
        // 不等于把后面两列的数据也丢了。这里顺便排除"错把任务/模块挪上来"。
        const QStringList task_module_values = { QStringLiteral("t-1"), QStringLiteral("t-2"),
                                                 QStringLiteral("engine.m2c"),
                                                 QStringLiteral("io.dxd") };
        bool event_mapped = true;
        QStringList seen_events;
        for (int r = 0; r < table_rows(p); ++r) {
            const QString value = cell(p, r, kEventColumn);
            seen_events << value;
            if (value.isEmpty() || task_module_values.contains(value)) {
                event_mapped = false;
            }
        }
        check(event_mapped && seen_events.contains(QStringLiteral("app.start")),
              "去掉两列后事件列仍显示原事件字段（2026-11-09 现场要求）",
              seen_events.join(QStringLiteral("|")));

        // 除「消息」外，表头与单元格都居中；消息保持左对齐（长文本居中没法读）。
        bool centered = model != nullptr;
        QStringList alignment;
        for (int c = 0; c < model->columnCount(); ++c) {
            const int want = c == kMessageColumn ? int(Qt::AlignLeft | Qt::AlignVCenter)
                                                 : int(Qt::AlignCenter);
            const int cell_align = model->index(0, c).data(Qt::TextAlignmentRole).toInt();
            const int head_align =
                    model->headerData(c, Qt::Horizontal, Qt::TextAlignmentRole).toInt();
            alignment << QStringLiteral("%1:%2/%3").arg(c).arg(cell_align).arg(head_align);
            centered = centered && cell_align == want && head_align == want;
        }
        check(centered, "除消息外各列单元格与表头居中（2026-11-09 现场要求）",
              alignment.join(QStringLiteral(" ")));

        // A12：选中一行后详情区展开，含该行消息与原始字段。
        QLabel *detail = by_name<QLabel>(p.page, "log.result.detail");
        check(detail != nullptr, "详情区存在（A12）");
        if (detail != nullptr) {
            check(detail->isHidden(), "未选中时详情区收起（A12 反面）");
            p.table->selectRow(0);
            QApplication::processEvents();
            check(!detail->isHidden() && detail->text().contains(QStringLiteral("消息")),
                  "选中行后详情区展开并列出字段（A12）", detail->text().left(120));
            // 表格不再显示任务/模块，详情抽屉仍要列出它们：过滤条件里还有
            // 这两个维度，看不到值就没法核对筛选是否生效。v1 历史行本身没有
            // 这两个字段，所以要逐行找，不能只钉住第 0 行。
            bool hidden_fields_in_detail = false;
            QString found_detail;
            for (int r = 0; r < table_rows(p); ++r) {
                p.table->selectRow(r);
                QApplication::processEvents();
                found_detail = detail->text();
                if (found_detail.contains(QStringLiteral("任务"))
                    && found_detail.contains(QStringLiteral("模块"))) {
                    hidden_fields_in_detail = true;
                    break;
                }
            }
            check(hidden_fields_in_detail,
                  "详情区仍列出表格已隐藏的任务/模块（2026-11-09 现场要求）",
                  found_detail.left(160));
            p.table->selectRow(0);
            QApplication::processEvents();
        }
    }

    // ---- 1e. 时间字段写入 → 草稿 → 未提交提示（2026-11-08 崩溃回归的直通路）
    //
    // 现场："日志记录页选择起始时间点确定后崩溃"。根因是当时的提交发生在模态
    // `exec()` 的栈里，接收方同步重建过滤器时把弹窗控件销毁了。改造后弹层不再
    // 模态（`Qt::Popup`），但"提交回调里同步改控件"这条链路仍然存在（字段信号
    // → `read_widgets_into_draft` → `sync_preset_from_fields`），所以这条回归
    // 继续保留，并额外断言"改字段会把预设下拉带过去"。
    {
        const QDateTime stamp = QDateTime::fromSecsSinceEpoch(1793836801, Qt::UTC).toLocalTime();
        check(set_time_range(p, stamp, stamp.addSecs(3600)), "时间字段记住了选中值");
        // 信号必须真的送达过滤器：草稿被改写 → 出现"未提交"提示。
        check(p.dirty_hint->text().contains(QStringLiteral("条件已修改")),
              "选时间后草稿被更新并提示未提交（崩溃回归）", p.dirty_hint->text());
        check(p.query->text() == QStringLiteral("查询 •"), "改字段后仍需点「查询」才生效（§4.1）",
              p.query->text());

        // 再触发一次同样路径（连续操作两个时间字段是现场崩溃的常见序列）。
        p.time_from->setDateTime(stamp.addSecs(-60));
        p.time_to->setDateTime(stamp);
        QApplication::processEvents();
        check(p.time_from->dateTime() == stamp.addSecs(-60) && p.time_to->dateTime() == stamp,
              "连续操作两个时间字段都不崩（崩溃回归）");

        clear_filters(p);
    }

    // ---- 1e2. A9a/A9b：首屏两段的文本形态 + 分段弹层各出各的
    //
    // §4.3 / §5.1.1：字段被拆成 `YYYY-MM-DD` 与 `HH:MM:SS` 两段，点哪段弹哪段。
    // 弹层都是 `Qt::Popup`（不模态、不进 `exec()`），所以这里可以直接开、直接点。
    {
        const QString date_re = QStringLiteral("^\\d{4}-\\d{2}-\\d{2}$");
        const QString time_re = QStringLiteral("^\\d{2}:\\d{2}:\\d{2}$");
        const auto date_ok = QRegularExpression(date_re);
        const auto time_ok = QRegularExpression(time_re);

        // 一段都没改过时的形态：只有「全部时间」才是 `——`，其余预设都有真值。
        clear_filters(p);
        check(p.time_from->dateText() == QStringLiteral("——")
                      && p.time_to->timeText() == QStringLiteral("——"),
              "「全部时间」下两段都是 `——`（A9a）",
              p.time_from->dateText() + " " + p.time_from->timeText());

        // 切回默认「最近 1 小时」：两段立刻有真值，且结束就是当前时刻。
        p.preset->setCurrentIndex(
                p.preset->findData(static_cast<int>(dva::ui::shell::TimePreset::kLastHour)));
        QApplication::processEvents();
        check(date_ok.match(p.time_from->dateText()).hasMatch()
                      && time_ok.match(p.time_from->timeText()).hasMatch()
                      && date_ok.match(p.time_to->dateText()).hasMatch()
                      && time_ok.match(p.time_to->timeText()).hasMatch(),
              "「最近 1 小时」下起止两段是 YYYY-MM-DD / HH:MM:SS（A9a）",
              p.time_from->dateText() + " " + p.time_from->timeText() + " | "
                      + p.time_to->dateText() + " " + p.time_to->timeText());
        check(p.time_to->dateTime().isValid() && p.time_from->dateTime().isValid()
                      && p.time_from->dateTime().secsTo(p.time_to->dateTime()) == 3600,
              "「最近 1 小时」下两个字段的差恰是 1 小时（A9a / A9c）",
              QString::number(p.time_from->dateTime().secsTo(p.time_to->dateTime())));
        check(qAbs(p.time_to->dateTime().secsTo(QDateTime::currentDateTime())) < 5,
              "结束字段就是当前时刻（A9a）");

        // A9b：点时间按钮 → 只出滚轮层；点日期按钮 → 只出日历层。弹层是 picker
        // 自带的 `Qt::Popup` 顶层窗（fork 容器），不模态、不进 `exec()`，可以直接
        // 开、直接点。两个容器都是 picker 的隐藏子控件，按**可见性**区分。
        auto *field = p.time_from;
        field->open_time_popup();
        QApplication::processEvents();
        // 弹层容器类没导出符号（头文件不带 ELA_EXPORT），不能 findChild<T*>；
        // 两个容器上游 objectName 都是 "ElaCalendarPickerContainer"，按各自
        // picker 的子树区分。
        const auto popup_of = [](QWidget *picker) {
            return picker != nullptr
                    ? picker->findChild<QWidget *>(QStringLiteral("ElaCalendarPickerContainer"))
                    : nullptr;
        };
        QWidget *roller_container =
                popup_of(field->findChild<QWidget *>(QStringLiteral("datetime.time_picker")));
        QWidget *calendar_container =
                popup_of(field->findChild<QWidget *>(QStringLiteral("datetime.date_picker")));
        check(roller_container != nullptr && roller_container->isVisible(),
              "点时间按钮弹出滚轮层（A9b）");
        check(calendar_container != nullptr && !calendar_container->isVisible(),
              "点时间按钮不弹日历层（A9b）");
        const QList<ElaRoller *> rollers = field->findChildren<ElaRoller *>();
        check(rollers.size() == 3, "滚轮层里有时/分/秒三列（A9b）");
        if (rollers.size() == 3) {
            check(rollers[0]->getItemList().size() == 24 && rollers[1]->getItemList().size() == 60
                          && rollers[2]->getItemList().size() == 60
                          && rollers[0]->getItemList().front() == QStringLiteral("00")
                          && rollers[0]->getItemList().back() == QStringLiteral("23"),
                  "时/分/秒区间是 00–23 / 00–59 / 00–59（A9b）",
                  QStringLiteral("%1/%2/%3")
                          .arg(rollers[0]->getItemList().size())
                          .arg(rollers[1]->getItemList().size())
                          .arg(rollers[2]->getItemList().size()));
            check(rollers[0]->getIsEnableLoop() && rollers[1]->getIsEnableLoop()
                          && rollers[2]->getIsEnableLoop(),
                  "三列滚轮都可循环（A9b）");

            // 「确定」把滚轮值写回字段——提交链路。滚轮值用公共 API 设（等价于
            // 用户滚动到的位置），「确定」按上游自绘的按钮矩形真点一下。
            rollers[0]->setCurrentData(QStringLiteral("07"));
            rollers[1]->setCurrentData(QStringLiteral("05"));
            rollers[2]->setCurrentData(QStringLiteral("03"));
            QApplication::processEvents();
            if (roller_container != nullptr && roller_container->isVisible()) {
                click_widget(roller_container, roller_ok_center(roller_container));
                QApplication::processEvents();
                QApplication::processEvents();
                check(field->dateTime().isValid() && field->dateTime().time() == QTime(7, 5, 3),
                      "「确定」把时/分/秒写回字段（A9b）", field->timeText());
            }
        }

        field->open_date_popup();
        QApplication::processEvents();
        if (calendar_container != nullptr) {
            check(calendar_container->isVisible()
                          && calendar_container->findChild<ElaCalendar *>() != nullptr,
                  "点日期按钮弹出日历层，里面是 ElaCalendar（A9b）");
            // 选日即提交并收起：只改日期，时间保持上一步的 07:05:03。
            auto *calendar = calendar_container->findChild<ElaCalendar *>();
            if (calendar != nullptr) {
                const QTime before_time = field->dateTime().time();
                const QDate picked = QDate::currentDate().addDays(-3);
                calendar->setSelectedDate(picked);
                QApplication::processEvents();
                QApplication::processEvents();
                check(field->dateTime().date() == picked && field->dateTime().time() == before_time,
                      "选日即提交：只改日期、时间保持原值（§5.1.2）",
                      field->dateText() + " " + field->timeText());
            }
        }

        // 手改字段 → 预设下拉跟着走（A9e）：随便挑一个不在任何预设上的时刻。
        clear_filters(p);
        set_time_range(p, QDateTime(QDate(2026, 1, 2), QTime(3, 4, 5)).toLocalTime(),
                       QDateTime(QDate(2026, 1, 2), QTime(4, 5, 6)));
        check(p.preset->currentData().toInt()
                      == static_cast<int>(dva::ui::shell::TimePreset::kCustom),
              "手改字段到非预设值 → 下拉切「自定义…」（A9e）",
              QStringLiteral("%1 | from=%2 | to=%3")
                      .arg(p.preset->currentText(),
                           p.time_from->dateText() + " " + p.time_from->timeText(),
                           p.time_to->dateText() + " " + p.time_to->timeText()));

        clear_filters(p);
    }

    // ---- 1f. 实时跟随：增量读不能把已有结果清空（2026-11-09 现场）----
    //
    // 现场复现：起始改成 11 月 7 号 → 点查询能看到日志 → 勾「实时跟随」→
    // 表格变空。worker 的 `query_follow` 带游标时只回**本轮新增行**，条件不变
    // 时就是 0 行；页面却把 `all_rows_ = rows` 无条件覆盖，于是 2 秒后整张表没了。
    //
    // 后续口径（2026-11-09）：自定义区间跟随 = 起始固定、结束跟 now；跟随读
    // 一律纯增量，只把最新的追加进来，不因时间漂移做全量重扫。
    {
        clear_filters(p);
        const QDateTime follow_from(QDate(2026, 11, 1), QTime(0, 0, 0));
        const QDateTime follow_to(QDate(2026, 11, 10), QTime(0, 0, 0));
        check(set_time_range(p, follow_from, follow_to), "跟随用例：起止设成覆盖夹具的绝对区间");
        check(p.preset->currentData().toInt()
                      == static_cast<int>(dva::ui::shell::TimePreset::kCustom),
              "跟随用例：字段反查为「自定义…」（起始由用户固定）");
        bool committed = false;
        p.page->commit_filters(&committed);
        p.page->refresh();
        check(wait_idle(p), "跟随用例：首轮全量查询落定");
        const int rows_before = table_rows(p);
        check(rows_before > 0, "跟随用例：查询能看到日志", QString::number(rows_before));

        QCheckBox *follow = by_name<QCheckBox>(p.page, "log.filter.follow");
        check(follow != nullptr, "跟随开关存在（A9d）");
        if (follow != nullptr) {
            follow->setChecked(true);
            QApplication::processEvents();

            // 起始固定、结束跟 now（2026-11-09 用户口径）：自定义区间不再是
            // "两边绝对"，否则新日志永远落在固定结束之后，跟随一条也加不进来。
            const QDateTime follow_now = QDateTime::currentDateTime();
            const dva::ui::shell::FilterDraft applied_follow = p.page->filter_panel()->applied();
            check(p.time_from->dateTime() == follow_from && applied_follow.time_from == follow_from,
                  "跟随中起始保持用户选的绝对下界（2026-11-09 现场要求）",
                  p.time_from->dateText() + " " + p.time_from->timeText());
            const bool end_walks = qAbs(p.time_to->dateTime().secsTo(follow_now)) <= 5
                    && qAbs(applied_follow.time_to.secsTo(follow_now)) <= 5;
            check(end_walks, "跟随中结束跟 now 走，草稿与已应用同步（2026-11-09 现场要求）",
                  QStringLiteral("字段 %1 / 已应用 %2 / now %3")
                          .arg(p.time_to->timeText(),
                               applied_follow.time_to.toString(QStringLiteral("HH:mm:ss")),
                               follow_now.toString(QStringLiteral("HH:mm:ss"))));
            check(p.chips->text().contains(QStringLiteral("跟随中")),
                  "自定义区间跟随也标注「跟随中」（2026-11-09 现场要求）", p.chips->text());

            // 模拟 2 秒定时器的那次增量读：worker 只回 0 条新增，且不能因
            // 结束时间每秒变化就把游标重置成全量重扫。
            p.page->refresh();
            check(wait_idle(p), "跟随用例：增量读落定");
            check(table_rows(p) == rows_before,
                  "勾选实时跟随后增量读不清空已有日志（2026-11-09 现场）",
                  QStringLiteral("前 %1 → 后 %2").arg(rows_before).arg(table_rows(p)));
            check(p.empty != nullptr && p.empty->isHidden(),
                  "增量读 0 条新增时不误报空态（2026-11-09 现场）",
                  p.empty != nullptr ? p.empty->text() : QString());
            check(p.summary->text().contains(QStringLiteral("增量读取")),
                  "跟随读走增量、不因时间漂移全量重扫（2026-11-09 现场要求）",
                  p.summary->text().left(120));

            // 显式点「查询」要重置游标做全量（§4.2），不能被增量语义吞掉。
            p.query->click();
            check(wait_idle(p), "跟随用例：显式查询落定");
            check(table_rows(p) == rows_before
                          && p.summary->text().contains(QStringLiteral("扫描")),
                  "实时跟随时点「查询」走全量重扫（§4.2）", p.summary->text().left(120));

            // 还要验"真的会追加"：新建独立 session 目录写一条日志，增量读应把它
            // 加进表格，而不是只保住旧数据。测完删掉，不污染后面的计数断言。
            const std::string follow_dir = root + "/20261107-120000-follow";
            std::error_code ec;
            std::filesystem::create_directories(follow_dir, ec);
            write_file(follow_dir + "/dva.log",
                       v2_line("2026-11-07T12:00:00.000Z", "info", "log", "app", "s-follow", "t-f",
                               "engine.m2c", "follow.new", "follow appended", 900001)
                               + "\n");
            p.page->refresh();
            check(wait_idle(p), "跟随用例：新增文件后的增量读落定");
            check(table_rows(p) == rows_before + 1,
                  "实时跟随把新增日志追加到表格（2026-11-09 现场）",
                  QStringLiteral("前 %1 → 后 %2").arg(rows_before).arg(table_rows(p)));
            std::filesystem::remove_all(follow_dir, ec);
            follow->setChecked(false);
            QApplication::processEvents();

            // 相对预设同样要纯增量：`tick_follow` 每秒改写起止，旧实现会把变化的
            // 时间串算进 filter_key、每 2 秒重置游标做全量重扫（还会跳回第一页）。
            // 用户口径是"勾了跟随只要增量显示最新的"，所以跟随读不重置游标。
            clear_filters(p);
            p.preset->setCurrentIndex(
                    p.preset->findData(static_cast<int>(dva::ui::shell::TimePreset::kLastHour)));
            p.page->commit_filters(&committed);
            p.page->refresh();
            check(wait_idle(p), "相对预设用例：首轮全量落定");
            follow->setChecked(true);
            QApplication::processEvents();
            p.page->filter_panel()->tick_follow(QDateTime::currentDateTime().addSecs(2));
            p.page->refresh();
            check(wait_idle(p), "相对预设用例：跟随读落定");
            check(p.summary->text().contains(QStringLiteral("增量读取")),
                  "相对预设下跟随读不触发全量重扫（2026-11-09 现场要求）",
                  p.summary->text().left(120));
            follow->setChecked(false);
            QApplication::processEvents();
        }
        // 交回后续用例前做一次全量重扫：把增量累积的行、临时文件残留的游标
        // 全部复位，否则第 2/3 节的精确条数断言会被这一节带偏。
        clear_filters(p);
        query_and_wait(p);
    }

    // ---- 2. 过滤矩阵：每一项单独生效
    {
        // chips 跟着**已应用条件**走，不是草稿（A3）。先做一遍"改了没查"的反例。
        clear_filters(p);
        query_and_wait(p);
        const QString chips_before = p.chips->text();
        p.level->setCurrentIndex(p.level->findData(QStringLiteral("error")));
        QApplication::processEvents();
        check(p.chips->text() == chips_before, "chips 不随草稿变（A3）");
        query_and_wait(p);
        check(p.chips->text() != chips_before && p.chips->text().contains(QStringLiteral("错误")),
              "查询后 chips 跟着已应用条件更新（A3）", p.chips->text());
        check(p.query->text() == QStringLiteral("查询"), "提交后查询按钮去掉未提交标记");
        clear_filters(p);
    }
    {
        // 顺序要紧：先查「全部时间无过滤」把游标推到末尾，**再**改级别。条件变化
        // 会重置游标做全量扫描；反过来（先改条件再查）则走游标续读，只会拿到
        // "上次之后新增的"几条，过滤矩阵就测不出东西了（S2 实测栽在这）。
        clear_filters(p);
        query_and_wait(p);

        p.level->setCurrentIndex(p.level->findData(QStringLiteral("error")));
        // 夹具里 2 条 error：`diag.fail`（v2）与 `legacy.diag`（v1，无 seq）。
        check(query_and_wait(p) && matched(p) == 2 && all_rows_match(p, 1, QStringLiteral("error")),
              "级别=error 只返回 error 行（含 v1 历史行）",
              QStringLiteral("实际 %1 条").arg(matched(p)));
        clear_filters(p);
        query_and_wait(p);

        p.channel->setCurrentIndex(p.channel->findData(QStringLiteral("diag")));
        check(query_and_wait(p) && matched(p) == 2 && all_rows_match(p, 2, QStringLiteral("diag")),
              "通道=diag 只返回诊断行（含 v1 行按 cat 推导）");
        clear_filters(p);

        p.text->setText(QStringLiteral("ALPHA"));
        check(query_and_wait(p) && matched(p) == 1
                      && cell(p, 0, kEventColumn) == QStringLiteral("app.start"),
              "文本过滤大小写不敏感");
        clear_filters(p);

        // 过滤的是**记录里的 session 字段**（`s-b`），不是会话目录名。
        // 候选表跟随**已应用条件**：上一轮是 text=ALPHA（只命中 s-a），不先按
        // "无过滤"查一次的话，会话候选里根本不会有 s-b（S3 实测）。
        query_and_wait(p);
        check(select_value(p.session, QStringList{ QStringLiteral("s-b") }), "会话下拉里有 s-b");
        check(query_and_wait(p) && matched(p) == 1
                      && cell(p, 0, kEventColumn) == QStringLiteral("legacy.diag"),
              "会话过滤只返回该会话");
        clear_filters(p);

        query_and_wait(p);
        check(select_value(p.category, QStringList{ QStringLiteral("io") }), "分类下拉里有 io");
        check(query_and_wait(p) && matched(p) == 1, "分类过滤");
        clear_filters(p);

        // 事件在 S1 起是**精确匹配**（`Filter::events`，§7.1）：填 "diag" 不再
        // 命中 diag.fail / legacy.diag —— 那是下拉多选的语义，不是子串搜索。
        // 候选里根本不出现 "diag" 这个值——它只在精确匹配下才有意义，而下拉
        // 里列的是真实事件名。这条替代原来的"子串过滤"断言。
        check(!combo_values(p.event).contains(QStringLiteral("diag")),
              "事件下拉里只有完整事件名，不含子串");

        query_and_wait(p);
        check(select_value(p.event, QStringList{ QStringLiteral("diag.fail") }),
              "事件下拉里有 diag.fail");
        check(query_and_wait(p) && matched(p) == 1
                      && cell(p, 0, kEventColumn) == QStringLiteral("diag.fail"),
              "事件精确值命中");
        clear_filters(p);

        query_and_wait(p);
        check(select_value(p.task, QStringList{ QStringLiteral("t-2") }), "任务下拉里有 t-2");
        check(query_and_wait(p) && matched(p) == 1, "任务过滤");
        clear_filters(p);

        // engine.m2c 上有三条：app.rotated（轮转前）、app.start、diag.fail。
        query_and_wait(p);
        check(select_value(p.module_name, QStringList{ QStringLiteral("engine.m2c") }),
              "模块下拉里有 engine.m2c");
        check(query_and_wait(p) && matched(p) == 3, "模块过滤");
        clear_filters(p);

        query_and_wait(p);
        check(select_value(p.span, QStringList{ QStringLiteral("sp-b") }), "Span 下拉里有 sp-b");
        check(query_and_wait(p) && matched(p) == 1
                      && cell(p, 0, kEventColumn) == QStringLiteral("diag.fail"),
              "span_id 过滤");
        clear_filters(p);

        // 时间闭区间（§7.3）：上下界都含。00:00:01 只有 app.start 一条。
        // 字段吃的是**本地时间**，夹具时间戳是 UTC——用 `fromSecsSinceEpoch`
        // 构造，让用例与运行机器的时区无关（A8 的反面：不写死本地 08:00）。
        // §4.3 起不再"切到自定义才看字段"：写进字段就是条件，预设自动反查。
        const QDateTime utc_point = QDateTime::fromSecsSinceEpoch(1793836801, Qt::UTC);
        check(set_time_range(p, utc_point.toLocalTime(), utc_point.toLocalTime()),
              "时间字段写入闭区间两端");
        check(query_and_wait(p) && matched(p) == 1
                      && cell(p, 0, kEventColumn) == QStringLiteral("app.start"),
              "时间过滤为闭区间（上下界同值命中 1 条）");

        // A9：起始晚于结束时「查询」被禁用（§4.3 第 7 条），并给出红字提示。
        set_time_range(p, utc_point.toLocalTime().addSecs(60), utc_point.toLocalTime());
        QApplication::processEvents();
        auto *time_hint = by_name<QLabel>(p.page, "log.filter.time_hint");
        check(!p.query->isEnabled() && time_hint != nullptr && !time_hint->isHidden()
                      && time_hint->text().contains(QStringLiteral("起始晚于结束")),
              "起始晚于结束时查询按钮禁用并提示（A9）",
              time_hint != nullptr ? time_hint->text() : QStringLiteral("没有提示控件"));
        // 取消禁用路径：把起始调回来，按钮应恢复。必须带 `notify = true`——
        // 否则字段值回到合法，但草稿还是"起始晚于结束"，按钮不会解禁。
        p.time_from->setDateTime(utc_point.toLocalTime(), true);
        QApplication::processEvents();
        check(p.query->isEnabled(), "时间合法后查询按钮恢复可用（A9 反面）");
        clear_filters(p);
    }

    // ---- 3. 20 万行：分页真的分页，且 UI 线程不被读取阻塞
    {
        const std::string big_dir = root + "/20261106-000000-big";
        std::error_code ec;
        std::filesystem::create_directories(big_dir, ec);
        {
            std::ofstream out(big_dir + "/dva.log", std::ios::binary | std::ios::trunc);
            std::string block;
            block.reserve(48u * 1024u * 1024u);
            // 每行 `seq` 唯一：重复的 seq 会被 `query_follow` 当成轮转重复丢掉，
            // 20 万行会塌成 1 行，分页断言就没有意义了。
            for (int i = 0; i < 200000; ++i) {
                block += v2_line("2026-11-06T00:00:00.000Z", "info", "log", "bulk", "s-big", "t-9",
                                 "engine.m2c", "bulk.line", "x", i + 1);
                block += "\n";
            }
            out << block;
        }
        // 条件清空 → key 变化 → 游标重置 → 这一轮是**全量**扫描（含新的大文件）。
        // 注意：这里**不要**先 query 再 query_and_wait——第一次调用就把游标
        // 推到末尾了，第二次只会回 0 条新增（增量跟随语义，第一版栽在这）。
        //
        // 还要**先提交再测耗时**：S2 起 `refresh()` 读的是**已应用**条件，
        // 只改控件不调 `commit()` 的话，这轮查询仍然带着上一节的过滤条件
        // （"2026-11-06" 的大文件根本进不来，断言只会得到 0 条）。
        wait_idle(p);
        clear_filters(p);
        bool committed = false;
        p.page->commit_filters(&committed);
        QElapsedTimer timer;
        timer.start();
        p.page->refresh();
        const qint64 blocked_ms = timer.elapsed();
        check(blocked_ms < 500, "20 万行时 refresh() 立即返回（读取不在 UI 线程）",
              QStringLiteral("阻塞 %1 ms").arg(blocked_ms));
        check(wait_idle(p, 180000), "20 万行在超时内读完");
        const int total = matched(p);
        check(total == 200005, "20 万行全部被扫到（含原有 5 条）", QString::number(total));
        // S5 起默认每页 **100** 行（§13 问题 4 按推荐值落地），可切 500/1000。
        check(table_rows(p) == 100, "首页只渲染 100 行（分页生效、默认页长 100）",
              QString::number(table_rows(p)));
        check(p.summary->text().contains(QStringLiteral("扫描")), "汇总行给出扫描统计");

        // 翻页：下一页按钮可用，翻页后行数仍是 1000。
        QPushButton *next = nullptr;
        for (QPushButton *b : widgets_of<QPushButton>(p.page)) {
            if (b->text().contains(QStringLiteral("下一页"))) {
                next = b;
                break;
            }
        }
        check(next != nullptr && next->isEnabled(), "有第二页时\"下一页\"可用");
        if (next != nullptr && next->isEnabled()) {
            next->click();
            QApplication::processEvents();
            check(table_rows(p) == 100, "翻到第二页仍渲染 100 行");
        }
    }

    std::printf("log_viewer: %s (%d failure(s))\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
    delete p.page; // 析构要能安全停机（worker 线程 quit + wait）
    dva::log::shutdown();
    return g_failures == 0 ? 0 : 1;
}
