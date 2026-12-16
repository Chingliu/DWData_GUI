// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果页目录的 SQLite 实现（P7-A4 / A4-7）。

#include "sqlite_result_catalog.h"

#include "sqlite_result_query.h"

#include "dva/store/ResultQuery.h"
#include "dva/store/RunRepository.h"

namespace dva {
namespace app {
namespace {

using ui::shell::ResultFilterOptions;
using ui::shell::ResultFilterView;
using ui::shell::ResultRow;

/// 页面视图 → 端口过滤。`-1` / 空串是"全部"，端口那边用空 vector 表达。
application::ResultFilter to_port_filter(const ResultFilterView &view)
{
    application::ResultFilter filter;
    if (view.test_item_index >= 0) {
        filter.test_item_index.push_back(view.test_item_index);
    }
    if (!view.file_id.isEmpty()) {
        filter.file_ids.push_back(view.file_id.toStdString());
    }
    if (!view.batch_id.isEmpty()) {
        bool ok = false;
        const qulonglong id = view.batch_id.toULongLong(&ok);
        if (ok) {
            filter.batch_ids.push_back(static_cast<application::BatchId>(id));
        }
        // 填了非数字：**不过滤**（而不是过滤成空集）。空集会让用户以为"没有这样的批次"，
        // 而真相是输入不合法——那应该在控件上提示，不该由查询层静默吞掉。
    }
    if (!view.op_id.isEmpty()) {
        filter.op_ids.push_back(view.op_id.toStdString());
    }
    if (view.channel_index >= 0) {
        filter.channel_index.push_back(view.channel_index);
    }
    if (view.from_unix_ms > 0) {
        filter.created_from_unix_ns = view.from_unix_ms * 1'000'000;
    }
    if (view.to_unix_ms > 0) {
        filter.created_to_unix_ns = view.to_unix_ms * 1'000'000;
    }
    if (view.compute_state >= 0) {
        filter.compute_state.push_back(
                static_cast<application::ResultComputeState>(view.compute_state));
    }
    if (view.save_state >= 0) {
        filter.save_state.push_back(static_cast<application::ResultSaveState>(view.save_state));
    }
    if (view.quality >= 0) {
        filter.qualities.push_back(static_cast<domain::QualityLevel>(view.quality));
    }
    return filter;
}

ResultRow to_ui_row(const application::ResultRow &row)
{
    ResultRow ui;
    ui.id = row.id;
    ui.op_id = QString::fromStdString(row.op_id);
    ui.run = row.run_id;
    ui.channel = row.channel_index;
    // 库里查到的就如实映射：以前这里把引擎置空、输出数置 0，用户看到的是
    // "没跑引擎 / 没有输出"，而库里两者都在（见评审稿 §2③）。
    ui.engine_id = QString::fromStdString(row.engine_id);
    ui.started_unix_ms = row.started_unix_ms;
    ui.finished_unix_ms = row.created_at_unix_ns / 1'000'000;
    ui.output_count = row.output_count;
    ui.operator_name = QString::fromStdString(row.operator_name);
    ui.file_display_name = QString::fromStdString(row.file_display_name);
    ui.feature_id = row.feature_id.value_or(0);
    ui.bytes = row.payload_bytes;
    ui.test_item_name = QString::fromStdString(row.test_item_name);
    ui.test_item_id = QString::fromStdString(row.test_item_id);
    // 来源（设计 §7.5）：端口行没有来源事件时保持 -1（历史/导入行显示 `—`）。
    ui.origin = row.origin.has_value() ? *row.origin : -1;
    ui.occurrence_state = QString::fromStdString(row.occurrence_state);
    return ui;
}

} // namespace

SqliteResultCatalog::SqliteResultCatalog(store::Database &db, std::string result_dir_utf8)
    : db_(db), result_dir_(std::move(result_dir_utf8))
{
}

ui::shell::ResultCatalogStatus SqliteResultCatalog::status() const
{
    ui::shell::ResultCatalogStatus status;
    status.configured = true;
    status.indexed = true; // 查库不需要建索引
    status.directory = QString::fromStdString(result_dir_);
    status.error_code = QString();
    status.error_message = QString();
    status.bad_files = 0; // 库里的行都是成功写入的；坏载荷由恢复协议标记在 payload_state
    status.entries = 0;
    status.scanned_bytes = 0;
    return status;
}

bool SqliteResultCatalog::rebuild()
{
    // 见头注释：查库没有"重建索引"这个动作。返回 true = 没有失败。
    return true;
}

std::vector<ui::shell::ResultRow> SqliteResultCatalog::rows()
{
    return rows(ResultFilterView{});
}

std::vector<ui::shell::ResultRow> SqliteResultCatalog::rows(const ResultFilterView &filter)
{
    SqliteResultQuery query(db_);
    const auto page = query.list(to_port_filter(filter), "", 500);
    std::vector<ResultRow> out;
    out.reserve(page.rows.size());
    for (const application::ResultRow &row : page.rows) {
        out.push_back(to_ui_row(row));
    }
    return out;
}

ui::shell::ResultFilterOptions SqliteResultCatalog::filter_options()
{
    ResultFilterOptions options;
    store::StoreError err;

    auto collect_ints = [&](const char *sql, std::vector<int> *out) {
        auto stmt = db_.prepare(sql, &err);
        if (!stmt) {
            return;
        }
        for (;;) {
            store::StoreError step_err;
            if (!stmt->step(&step_err) || !step_err.ok()) {
                break;
            }
            out->push_back(static_cast<int>(stmt->column_int64(0)));
        }
    };

    collect_ints("SELECT DISTINCT test_item_index FROM results"
                 " WHERE test_item_index >= 0 ORDER BY 1",
                 &options.test_item_index);
    collect_ints("SELECT DISTINCT channel_id FROM results ORDER BY 1", &options.channels);

    {
        auto stmt = db_.prepare("SELECT DISTINCT op_id FROM results ORDER BY 1", &err);
        if (stmt) {
            for (;;) {
                store::StoreError step_err;
                if (!stmt->step(&step_err) || !step_err.ok()) {
                    break;
                }
                options.op_ids.push_back(QString::fromStdString(stmt->column_text(0)));
            }
        }
    }

    {
        auto stmt = db_.prepare(
                "SELECT identity_key, display_name FROM files ORDER BY discovered_unix_ns DESC"
                " LIMIT 200",
                &err);
        if (stmt) {
            for (;;) {
                store::StoreError step_err;
                if (!stmt->step(&step_err) || !step_err.ok()) {
                    break;
                }
                options.files.emplace_back(QString::fromStdString(stmt->column_text(0)),
                                           QString::fromStdString(stmt->column_text(1)));
            }
        }
    }
    return options;
}

} // namespace app
} // namespace dva
