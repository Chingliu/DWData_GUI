// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `IBatchQuery` 的生产实现：`BatchCoordinator` → 页面结构。
//
// 只做"POD 快照 → 界面结构"的翻译，不做判断：状态中文名、失败明细的截断
// 上限都在这里定，页面不重复解释。

#pragma once

#include "BatchView.h"

#include "dva/application/BatchCoordinator.h"

#include <cstddef>
#include <vector>

namespace dva {
namespace app {

class BatchQueryAdapter final : public ui::shell::IBatchQuery
{
public:
    /// `batches` 可空（未装配 → `recent()` 返回空、`stats()` 全 0）。
    /// 生命周期由装配方保证（`main.cpp` 里它与窗口同级）。
    explicit BatchQueryAdapter(application::BatchCoordinator *batches) : batches_(batches) { }

    std::vector<ui::shell::BatchRow> recent(std::size_t limit) override;
    ui::shell::BatchStats stats() override;

    /// 失败明细最多带几条（页面自己再显示"另有 N 项"）。
    static constexpr std::size_t kMaxFailureRows = 8;

private:
    application::BatchCoordinator *batches_ = nullptr;
};

} // namespace app
} // namespace dva
