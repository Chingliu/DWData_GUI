// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `ITestItemContextSink` 的 SQLite 实现（设计 §7）。
//
// 四张表都在 v2 迁移里（`docs/specs/schema-v2-results.sql`）；本类不做任何
// DDL——表不存在是配置错误（库没升级），如实报 `io`/`constraint`，不静默建表。
//
// ## 快照主键为什么是 `<test_item_id>@<config_digest>`
//
// 可读、可从结果行直接看出"这条结果用的是哪份配置"，且天然幂等：
// 同一项目 + 同一配置摘要 = 同一份快照（M-02），重复 persist 复用旧行。
// `@` 不出现在 ID 字面里（校验只允许小写/数字/下划线/连字符），不会歧义。

#pragma once

#include "dva/application/ports/TestItemContextSink.h"
#include "dva/store/Database.h"

namespace dva {
namespace app {

class TestItemContextStore final : public application::ITestItemContextSink
{
public:
    /// `db` 不拥有：由 `StoreBootstrap` 持有，生命周期长于本对象。
    explicit TestItemContextStore(store::Database &db);

    std::string persist_snapshot(const application::TestItemContext &context,
                                 std::string *err) override;
    std::optional<std::int64_t> begin_monitor_session(const std::string &snapshot_id,
                                                      const std::string &directory,
                                                      std::string *err) override;
    bool end_monitor_session(std::int64_t session_id, const char *state,
                             std::string *err) override;
    std::optional<std::int64_t> begin_offline_batch(const std::string &snapshot_id,
                                                    const std::string &operator_id,
                                                    bool multi_file, std::string *err) override;
    std::optional<std::int64_t> record_occurrence(const application::OccurrenceDraft &draft,
                                                  std::string *err) override;
    std::optional<std::int64_t> find_traced_occurrence(const std::string &identity_key,
                                                       const std::string &snapshot_id,
                                                       std::string *err) override;
    bool mark_occurrence(std::int64_t occurrence_id, const char *state, const std::string &reason,
                         std::string *err) override;
    bool attach_run(std::int64_t occurrence_id, std::int64_t run_id, std::string *err) override;

private:
    store::Database &db_;
};

} // namespace app
} // namespace dva
