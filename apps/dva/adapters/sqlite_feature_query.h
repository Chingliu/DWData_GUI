// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `IFeatureQuery` 的 SQLite + 载荷兜底实现。
// 放 app 层：要同时看见 store 的 SQL、application 的端口和目录适配器
// （目录名是载荷兜底的唯一定位依据）。

#pragma once

#include "dva/application/ports/FeatureQuery.h"
#include "dva/store/Database.h"

namespace dva {
namespace application {
struct IResultStore;
}
namespace app {

class OpCatalogAdapter;

class SqliteFeatureQuery final : public application::IFeatureQuery
{
public:
    SqliteFeatureQuery(store::Database &db, application::IResultStore &results,
                       const OpCatalogAdapter &catalog);

    application::FeatureQueryPage list(const application::FeatureQueryFilter &filter) override;
    application::FeatureSummary summary(const application::FeatureQueryFilter &filter) override;

private:
    std::vector<application::FeaturePointRow> from_payload(application::ResultId id) const;

    store::Database &db_;
    application::IResultStore &results_;
    const OpCatalogAdapter &catalog_;
};

} // namespace app
} // namespace dva
