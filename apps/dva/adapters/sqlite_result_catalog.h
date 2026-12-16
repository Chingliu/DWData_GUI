// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果页的 SQLite 目录实现（P7-A4 / A4-7）
//
// ## 为什么这个类不在 `dva_app_adapters` 里
//
// 它同时要 Qt（`IResultCatalog` 用 QString）与 store（SQLite）。而
// `dva_app_adapters` 在**不带 Qt 的构建里也要编**（CI 的无头 job）。
// 所以它单独成一个 target，只在 `DVA_BUILD_UI=ON` 时存在。
//
// ## `rebuild()` 在这里是空操作
//
// 旧实现（`.dvres` 目录）必须扫盘重建索引，所以页面上有"重建索引"按钮。
// 查库不需要重建——`rebuild()` 返回 true 且 `status().indexed = true`。
// 按钮保留（不破坏页面），但点了什么也不会发生，`status().error_code` 为空
// 说明"没有失败"。

#pragma once

#include "ResultView.h"
#include "dva/application/ports/ResultQuery.h"
#include "dva/store/Database.h"

#include <string>

namespace dva {
namespace app {

class SqliteResultCatalog final : public ui::shell::IResultCatalog
{
public:
    SqliteResultCatalog(store::Database &db, std::string result_dir_utf8);

    ui::shell::ResultCatalogStatus status() const override;
    bool rebuild() override;
    std::vector<ui::shell::ResultRow> rows() override;
    std::vector<ui::shell::ResultRow> rows(const ui::shell::ResultFilterView &filter) override;
    ui::shell::ResultFilterOptions filter_options() override;

private:
    store::Database &db_;
    std::string result_dir_;
};

} // namespace app
} // namespace dva
