// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `ResultCatalogAdapter` 的实现。见头文件。

#include "result_catalog.h"

#include <utility>

namespace dva {
namespace app {

ResultCatalogAdapter::ResultCatalogAdapter(std::string directory) : dir_(std::move(directory))
{
    if (!dir_.empty()) {
        index_ = std::make_unique<ResultIndex>(dir_);
    }
}

ui::shell::ResultCatalogStatus ResultCatalogAdapter::status() const
{
    ui::shell::ResultCatalogStatus out;
    out.configured = index_ != nullptr;
    out.indexed = indexed_;
    out.directory = QString::fromStdString(dir_);
    out.error_code = QString::fromStdString(error_code_);
    out.error_message = QString::fromStdString(error_message_);
    if (index_ != nullptr) {
        out.bad_files = index_->bad_files().size();
        out.entries = index_->size();
        out.scanned_bytes = index_->last_scan_bytes();
    }
    return out;
}

bool ResultCatalogAdapter::rebuild()
{
    if (index_ == nullptr) {
        // 没配目录不是"重建失败"：它是"这条功能没开"。返回 false 但**不写错误码**，
        // 页面靠 `configured == false` 分支说明去哪配。
        indexed_ = false;
        return false;
    }
    std::string err;
    const bool ok = index_->rebuild(&err);
    indexed_ = ok;
    error_code_ = ok ? std::string() : std::string("index_rebuild_failed");
    error_message_ = ok ? std::string() : err;
    return ok;
}

std::vector<ui::shell::ResultRow> ResultCatalogAdapter::rows()
{
    std::vector<ui::shell::ResultRow> out;
    if (index_ == nullptr) {
        return out;
    }
    const std::vector<ResultIndexEntry> entries = index_->list();
    out.reserve(entries.size());
    for (const ResultIndexEntry &e : entries) {
        ui::shell::ResultRow row;
        row.id = e.id;
        row.op_id = QString::fromStdString(e.op_id);
        row.run = e.run;
        row.channel = static_cast<int>(e.channel);
        row.engine_id = QString::fromStdString(e.engine_id);
        row.finished_unix_ms = e.finished_unix_ms;
        row.output_count = static_cast<std::uint32_t>(e.output_count);
        row.bytes = e.bytes;
        out.push_back(std::move(row));
    }
    return out;
}

} // namespace app
} // namespace dva
