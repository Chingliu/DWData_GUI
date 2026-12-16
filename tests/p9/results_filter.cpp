// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果页的七维过滤条（P7-A4 / A4-7 / DEV-035 的关闭判据）
//
// ## 这条用例防什么
//
// 七维过滤最容易做成"有控件、返回全集"——控件都在，点了什么也不发生，而页面
// 看起来完全正常。这一页的历史上正好有反面教材：v1 只给"全部 + 重建"，理由是
// "`.dvres` 里没有这三列，硬做下拉会让人以为另外五维也能筛"。
//
// 所以这里断言两件事，缺一不可：
//   ① **控件 → 视图**：改哪个控件，`ResultFilterView` 的对应字段就变；
//   ② **视图 → 数据**：真实的 `SqliteResultCatalog` 拿这个视图去查库，
//      行数真的变少（而不是返回全集）。
//
// 另有一条**反向**判据：后端不支持过滤时（`filter_options()` 为空），
// `filter_enabled()` 必须是 false——不能出现"控件可点、结果永远是全集"。

#include "ResultsPage.h"
#include "ResultView.h"
#include "ShellContext.h"

#include "adapters/sqlite_result_catalog.h"

#include "dva/store/Database.h"
#include "dva/store/Migration.h"
#include "dva/store/ResultRepository.h"
#include "dva/store/Schema.h"

#include "ElaApplication.h"

#include <QApplication>
#include <QComboBox>
#include <QLineEdit>
#include <QPushButton>

#include "DvaDateTimeField.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace dva;
using ui::shell::IResultCatalog;
using ui::shell::ResultFilterOptions;
using ui::shell::ResultFilterView;
using ui::shell::ResultRow;

namespace {

int g_failures = 0;

void check(bool ok, const char *what, const std::string &detail = std::string())
{
    if (!ok) {
        std::printf("[FAIL] %s%s%s\n", what, detail.empty() ? "" : " —— ", detail.c_str());
        ++g_failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

/// 脚本化目录：记录收到的过滤视图，按"项目号"过滤返回。
class ScriptedCatalog final : public IResultCatalog
{
public:
    explicit ScriptedCatalog(bool supports_filter) : supports_filter_(supports_filter) { }

    ui::shell::ResultCatalogStatus status() const override
    {
        ui::shell::ResultCatalogStatus s;
        s.configured = true;
        s.indexed = true;
        s.directory = QStringLiteral("scripted");
        return s;
    }
    bool rebuild() override { return true; }

    std::vector<ResultRow> rows() override { return all_; }

    std::vector<ResultRow> rows(const ResultFilterView &filter) override
    {
        last_filter_ = filter;
        ++calls_;
        std::vector<ResultRow> out;
        for (const ResultRow &r : all_) {
            if (filter.test_item_index >= 0
                && r.channel != filter.test_item_index) { // 借用 channel 当项目号
                continue;
            }
            out.push_back(r);
        }
        return out;
    }

    ResultFilterOptions filter_options() override
    {
        ResultFilterOptions options;
        if (supports_filter_) {
            options.test_item_index = { 3, 7 };
            options.op_ids = { QStringLiteral("feature.analysis") };
            options.channels = { 0, 3 };
        }
        return options;
    }

    std::vector<ResultRow> all_;
    ResultFilterView last_filter_;
    int calls_ = 0;

private:
    bool supports_filter_;
};

ResultRow make_row(std::uint64_t id, int item, std::int64_t finished_ms)
{
    ResultRow r;
    r.id = id;
    r.op_id = QStringLiteral("feature.analysis");
    r.channel = item;
    r.finished_unix_ms = finished_ms;
    r.bytes = 1024;
    return r;
}

struct TempDir
{
    fs::path path;
    TempDir()
    {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path()
                / ("dva_p7_filter_" + std::to_string(static_cast<long long>(stamp)));
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path, ec);
    }
    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

} // namespace

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    ElaApplication::getInstance()->init();

    // ---- ① 控件 → 视图 ----------------------------------------------------
    {
        ScriptedCatalog catalog(true);
        catalog.all_ = { make_row(1, 3, 1000), make_row(2, 7, 2000), make_row(3, 3, 3000) };

        ui::shell::ShellContext ctx;
        ctx.set_results(&catalog);
        ui::shell::ResultsPage page(ctx);

        check(page.filter_enabled(), "filter: 后端支持过滤时过滤条可用");
        check(page.current_filter().empty(), "filter: 默认视图是空的（全部）");
        check(page.row_count() == 3, "filter: 默认显示全部 3 行");

        // 项目：选第 2 项（"项目 3"）
        auto *item = page.findChild<QComboBox *>(QStringLiteral("filter_item"));
        check(item != nullptr, "filter: 项目下拉存在");
        if (item != nullptr) {
            item->setCurrentIndex(1); // 0 = 全部，1 = 项目 3
        }
        page.apply_filter();
        check(page.current_filter().test_item_index == 3, "filter: 项目控件 → test_item_index");
        check(catalog.last_filter_.test_item_index == 3, "filter: 视图真的传给了后端");
        check(page.row_count() == 2, "filter: 过滤后只剩 2 行（不是返回全集）");

        // 方法
        auto *op = page.findChild<QComboBox *>(QStringLiteral("filter_op"));
        check(op != nullptr, "filter: 方法下拉存在");
        if (op != nullptr) {
            op->setCurrentIndex(1);
        }
        page.apply_filter();
        check(page.current_filter().op_id == QStringLiteral("feature.analysis"),
              "filter: 方法控件 → op_id");

        // 通道
        auto *channel = page.findChild<QComboBox *>(QStringLiteral("filter_channel"));
        check(channel != nullptr, "filter: 通道下拉存在");
        if (channel != nullptr) {
            channel->setCurrentIndex(2); // 通道 3
        }
        page.apply_filter();
        check(page.current_filter().channel_index == 3, "filter: 通道控件 → channel_index");

        // 批次
        auto *batch = page.findChild<QLineEdit *>(QStringLiteral("filter_batch"));
        check(batch != nullptr, "filter: 批次输入存在");
        if (batch != nullptr) {
            batch->setText(QStringLiteral("100"));
        }
        page.apply_filter();
        check(page.current_filter().batch_id == QStringLiteral("100"),
              "filter: 批次输入 → batch_id");

        // 时间：2026-11-27 起是日志页的 `DvaDateTimeField`（无效 QDateTime =
        // 未设置 = 不限），不再是"纪元 0 当哨兵"的 `QDateTimeEdit`。
        auto *from =
                page.findChild<dva::ui::shell::DvaDateTimeField *>(QStringLiteral("filter_from"));
        auto *to = page.findChild<dva::ui::shell::DvaDateTimeField *>(QStringLiteral("filter_to"));
        check(from != nullptr && to != nullptr, "filter: 两个时间控件存在");
        if (from != nullptr && to != nullptr) {
            // 未设置 → 两端都不限（旧纪元 0 哨兵的替身行为，锁住）。
            from->setDateTime(QDateTime());
            to->setDateTime(QDateTime());
            page.apply_filter();
            check(page.current_filter().from_unix_ms == 0 && page.current_filter().to_unix_ms == 0,
                  "filter: 时间未设置（——）→ 两端都不限");

            // 毫秒时间戳走 `fromMSecsSinceEpoch`（UTC spec）也能设：字段归一到
            // 本地，epoch 不变。1'700.../1'800... 都是整秒。
            from->setDateTime(QDateTime::fromMSecsSinceEpoch(1'700'000'000'000));
            to->setDateTime(QDateTime::fromMSecsSinceEpoch(1'800'000'000'000));
        }
        page.apply_filter();
        check(page.current_filter().from_unix_ms == 1'700'000'000'000,
              "filter: 起始时间 → from_unix_ms");
        check(page.current_filter().to_unix_ms == 1'800'000'000'000,
              "filter: 结束时间 → to_unix_ms");

        // 三个状态维度
        auto *compute = page.findChild<QComboBox *>(QStringLiteral("filter_compute"));
        auto *save = page.findChild<QComboBox *>(QStringLiteral("filter_save"));
        auto *quality = page.findChild<QComboBox *>(QStringLiteral("filter_quality"));
        check(compute != nullptr && save != nullptr && quality != nullptr,
              "filter: 三个状态下拉存在");
        if (compute != nullptr && save != nullptr && quality != nullptr) {
            compute->setCurrentIndex(3); // 失败
            save->setCurrentIndex(2); // 已保存
            quality->setCurrentIndex(3); // 降级（0=全部，1=精确，2=可容忍，3=降级）
        }
        page.apply_filter();
        check(page.current_filter().compute_state == 3, "filter: 计算状态 → compute_state");
        check(page.current_filter().save_state == 2, "filter: 落盘状态 → save_state");
        check(page.current_filter().quality == 2, "filter: 质量 → quality");
    }

    // ---- ② 后端不支持过滤 → 控件禁用 --------------------------------------
    {
        ScriptedCatalog catalog(false);
        catalog.all_ = { make_row(1, 3, 1000) };

        ui::shell::ShellContext ctx;
        ctx.set_results(&catalog);
        ui::shell::ResultsPage page(ctx);

        check(!page.filter_enabled(), "nofilter: 后端不支持时过滤条必须禁用");
        check(page.row_count() == 1, "nofilter: 仍然显示全集（不是空表）");
    }

    // ---- ③ 真实 SQLite 目录：视图 → 数据 ----------------------------------
    {
        TempDir tmp;
        const std::string db_path = (tmp.path / "dva-results.db").string();
        store::StoreError err;
        auto db = store::Database::open(db_path, store::OpenMode::kReadWrite, store::OpenOptions{},
                                        &err);
        check(db != nullptr, "sqlite: 建库");
        if (db) {
            check(store::migrate(*db, store::results_migrations(), &err).to_version
                          == store::results_schema_version(),
                  "sqlite: 迁移");

            for (int i = 0; i < 4; ++i) {
                store::ResultRecord r;
                r.result_id = 10 + i;
                r.test_item_index = (i < 2) ? 3 : 7;
                r.channel_id = 0;
                r.op_id = (i % 2 == 0) ? "feature.analysis" : "spectrum.fft";
                r.quality = 0;
                r.terminal_state = 4;
                r.persistence = 2;
                r.finished_unix_ms = 1'767'225'600'000 + i;
                r.engine_id = "org.dva.engine.m2c";
                r.operator_name = "admin";
                if (i % 2 == 0) {
                    r.feature_id = 1;
                }
                const store::StoreError ins = store::insert(*db, r, tmp.path.u8string());
                check(ins.ok(), "sqlite: 写入结果");
            }

            app::SqliteResultCatalog catalog(*db, tmp.path.u8string());
            check(!catalog.filter_options().test_item_index.empty(),
                  "sqlite: 候选值来自数据（不是写死的 1..13）");

            ui::shell::ShellContext ctx;
            ctx.set_results(&catalog);
            ui::shell::ResultsPage page(ctx);

            check(page.filter_enabled(), "sqlite: 过滤条可用");
            check(page.row_count() == 4, "sqlite: 默认 4 行");

            auto *item = page.findChild<QComboBox *>(QStringLiteral("filter_item"));
            if (item != nullptr) {
                const int index = item->findData(QVariant(7));
                check(index > 0, "sqlite: 下拉里有项目 7");
                item->setCurrentIndex(index);
            }
            page.apply_filter();
            check(page.row_count() == 2, "sqlite: 按项目 7 过滤后 2 行（真的查了库）");

            auto *op = page.findChild<QComboBox *>(QStringLiteral("filter_op"));
            if (op != nullptr) {
                const int index = op->findData(QVariant(QStringLiteral("spectrum.fft")));
                check(index > 0, "sqlite: 下拉里有 spectrum.fft");
                op->setCurrentIndex(index);
            }
            page.apply_filter();
            // 项目 7 且 spectrum.fft：只有 i=3 那一条。
            check(page.row_count() == 1, "sqlite: 两个维度叠加后 1 行");
            // 真库映射：这几列过去在 catalog 里被置空/置 0，真库用例必须咬住。
            // 列序（12 列，无引擎列）：7 试验员、9 特征。
            check(page.cell_text(0, 7) == QStringLiteral("admin"),
                  "sqlite: 试验员来自 results.operator_name");
            check(page.cell_text(0, 9) == QStringLiteral("—"),
                  "sqlite: 非特征结果的 feature_id 显示 —（不适用）");
        }
    }

    std::printf("%s: %d 条失败\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
