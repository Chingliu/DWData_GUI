// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `IResultCatalog` 的生产实现：`ResultIndex`（扫 `.dvres`）→ 页面结构。
//
// 只在结果目录已配置时构造索引；目录为空时 `status().configured == false`，
// 页面据此说"去设置里配目录"而不是"还没有结果"。

#pragma once

#include "ResultView.h"

#include "result_index.h"

#include <memory>
#include <string>
#include <vector>

namespace dva {
namespace app {

class ResultCatalogAdapter final : public ui::shell::IResultCatalog
{
public:
    /// `directory` 为空 = 未配置（不构造索引，不扫任何目录）。
    explicit ResultCatalogAdapter(std::string directory);

    ui::shell::ResultCatalogStatus status() const override;
    bool rebuild() override;
    std::vector<ui::shell::ResultRow> rows() override;

private:
    std::string dir_;
    std::unique_ptr<ResultIndex> index_;
    bool indexed_ = false;
    std::string error_code_;
    std::string error_message_;
};

} // namespace app
} // namespace dva
