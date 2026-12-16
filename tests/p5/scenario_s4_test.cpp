// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 批次与特征场景（P5-S4-05 / S4-04，对应 §11.3 SC-04③、§8.5 REC-02、附录 B-8）
//
// ## SC-04b 真正在防的是什么
//
// 不是"3 项失败了"——那谁都能数出来。是**两件更难的事**：
//   ① 3 项失败各有**独立**诊断（`op_id` + `error_code` + 中文原因）。只留一个
//      `first_error_code` 的话，用户知道"有 3 项没算"，但不知道是哪 3 项、为什么。
//   ② **没有任何一项被写到别人的 `FeatureId` 上**。旧系统
//      `FormResultRecord.cs:1183` 用 `cbb_FeatureList.SelectedIndex + 1` 当列号，
//      当可见子集不是"前 20 项"时（12/13 个项目如此）整行错位。这里断言
//      32 个结果的 `feature_id` 与它自己的任务请求逐项相同，且互不重复。
//
// ## REC-02 的对账口径
//
// 旧系统因 `33.34` / `22.26` 两处少逗号，各少算 2 项。新系统不"修好"配置，
// 而是：可见子集如实 18 项 + 把可能丢失的编号记成**候选** + 注册表里 4 项都在。
// 对账差异因此是"旧系统缺失 4 项（两个项目各 2 项）"，而不是"新系统少算 4 项"。
//
// DVA_MUTATION:
//   * 把 `BatchCoordinator::expand_locked()` 里 `feature_id` 从 `item.feature.value`
//     改成 `record.cursor`（用提交序号当编号）→ "32 个结果的 feature_id 与请求一致"红；
//   * 把 `child_failures` 的 push 删掉 → "3 项各有独立诊断"红；
//   * 把 `parse_test_items_ini` 的 `malformed_candidates` 去掉 → REC-02 红。

#include "dva/application/BatchCoordinator.h"
#include "dva/application/Feature.h"
#include "dva/application/Result.h"
#include "dva/application/RunRepository.h"
#include "dva/application/Types.h"
#include "dva/application/ports/ResultStore.h"

#include <algorithm>
#include <cstdio>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "evidence.h"

#ifndef DVA_LEGACY_CONFIG_DIR
#  error "DVA_LEGACY_CONFIG_DIR 未注入（tests/CMakeLists.txt）"
#endif
#ifndef DVA_LEGACY_CONFIG_PINNED_DIR
#  error "DVA_LEGACY_CONFIG_PINNED_DIR 未注入（tests/CMakeLists.txt）"
#endif

namespace {

using namespace dva::application;
namespace domain = dva::domain;

int failures = 0;

dva::test::Evidence evidence(DVA_TEST_ID);

void check(bool ok, const char *what)
{
    // 断言计数必须进证据：run.json 的 assertions 字段原先恒为 0，
    // 读者会以为"一条断言都没做"（N-03/A-1 要抓的正是这个形态）。
    evidence.add_assertions(1);
    if (!ok) {
        std::printf("[FAIL] %s\n", what);
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

bool has_non_ascii(const std::string &text)
{
    for (const char ch : text) {
        if (static_cast<unsigned char>(ch) >= 0x80) {
            return true;
        }
    }
    return false;
}

constexpr double kFs = 25600.0;

TestRunId add_run(InMemoryRunRepository &repo, ChannelId id)
{
    ParsedRun parsed;
    parsed.run_id = 0;
    domain::Channel channel;
    channel.id = id;
    channel.native_index = id;
    channel.name = "测点" + std::to_string(id);
    channel.unit = "g";
    channel.role = domain::ChannelRole::vibration;
    channel.kind = domain::ChannelKind::sync;
    domain::UniformTimeAxis axis;
    axis.sample_rate_hz = kFs;
    channel.axis = domain::AxisSpec::make_uniform_time(axis);
    channel.sample_count = 100000;
    parsed.run.channels.push_back(channel);
    return repo.add(std::move(parsed));
}

struct RecordingSubmit
{
    TaskId next_task_id = 5000;
    std::vector<AnalysisRequest> requests;

    BatchSubmitResult operator()(const AnalysisRequest &request)
    {
        requests.push_back(request);
        BatchSubmitResult result;
        result.ok = true;
        result.task_id = next_task_id++;
        return result;
    }
};

double feature_of(const AnalysisRequest &request)
{
    const auto it = request.parameters.find("feature_id");
    return it == request.parameters.end() ? -1.0 : it->second.scalar;
}

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    // ==================================================== SC-04b 一通道 3 项失败
    {
        InMemoryRunRepository repo;
        RecordingSubmit submit;
        BatchCoordinator coordinator(repo, [&](const AnalysisRequest &r) { return submit(r); });
        // `M_batch = 16` 是"暂缓展开"的节流阀（Q-03），默认值会让 35 项只先提交 16 项。
        // SC-04b 测的是**终局记账**，不是节流，所以这里把上限调高到能一次装下整批；
        // 节流本身由 `p5.batch_coordinator` 的 M_batch 用例负责。
        coordinator.set_max_in_flight(64);

        const TestRunId run = add_run(repo, 0);

        BatchPlan plan;
        plan.run = run;
        plan.channels.push_back(0);
        for (std::uint32_t i = 1; i <= 35; ++i) {
            plan.feature_ids.push_back(i);
        }
        // ★ **故意倒序**：如果按 1..35 的顺序给，`提交序号` 与 `FeatureId` 恰好相等，
        //   于是"用序号当编号"这个缺陷（旧系统 `SelectedIndex + 1` 的病根）
        //   在本用例里**完全看不出来**。第一版就是这么写的，把 mutation 跑了一遍
        //   才发现它没变红。倒序之后第 1 个提交的项是 35，序号与编号立刻分家。
        std::reverse(plan.feature_ids.begin(), plan.feature_ids.end());
        plan.common_params["l"] = ParamValue::make_f64(2000.0);

        const BatchCoordinator::StartResult started = coordinator.start(plan);
        check(started.ok, "SC-04b 批次创建成功");
        check(started.outcome.planned == 35, "SC-04b planned == 35（一通道 × 35 项）");
        check(started.outcome.accepted == 35, "SC-04b 35 个子任务全部接受");

        // ★ 锚点必须在**产品之外**：`plan.feature_ids` 是调用方要求的顺序，
        //   `submit.requests[i]` 是协调器实际构造出来的请求。两者逐项相同，
        //   才证明"编号来自 FeatureId 而不是提交序号"。
        //   只用请求自己去推一切（例如从请求建 task→feature 再反过来查），
        //   在"序号当编号"的实现上仍然自洽——那样断言就抓不到任何东西。
        bool order_matches = submit.requests.size() == plan.feature_ids.size();
        if (order_matches) {
            for (std::size_t i = 0; i < plan.feature_ids.size(); ++i) {
                if (feature_of(submit.requests[i]) != static_cast<double>(plan.feature_ids[i])) {
                    order_matches = false;
                    break;
                }
            }
        }
        check(order_matches,
              "SC-04b 提交顺序与 BatchPlan 的 feature_ids 逐项一致（编号不是提交序号）");

        // 从**请求**里取 task_id → feature_id：这是产品构造出来的映射，
        // 不是测试自己算的。
        std::map<TaskId, std::uint32_t> feature_of_task;
        for (const AnalysisRequest &request : submit.requests) {
            check(feature_of(request) >= 1.0 && feature_of(request) <= 35.0,
                  "SC-04b 请求里的 feature_id 在 1..35");
        }
        for (std::size_t i = 0; i < started.outcome.children.size(); ++i) {
            feature_of_task[started.outcome.children[i]] =
                    static_cast<std::uint32_t>(feature_of(submit.requests[i]));
        }
        check(feature_of_task.size() == 35, "SC-04b 35 个子任务各有唯一 FeatureId");

        // 让特征 5 / 12 / 30 失败，各带不同的稳定码与中文原因
        struct Failure
        {
            std::uint32_t feature;
            const char *code;
            const char *message;
        };
        const Failure wanted[3] = {
            { 5, "engine_error", "引擎在执行该特征时返回错误" },
            { 12, "capability_exceeded", "该特征要求的分段长度超出能力上限" },
            { 30, "timeout", "该特征计算超时" },
        };

        std::vector<TaskId> failed_ids;
        for (const auto &kv : feature_of_task) {
            const std::uint32_t feature = kv.second;
            const Failure *hit = nullptr;
            for (const Failure &candidate : wanted) {
                if (candidate.feature == feature) {
                    hit = &candidate;
                }
            }
            if (hit != nullptr) {
                failed_ids.push_back(kv.first);
                coordinator.on_child_terminal(kv.first, TaskState::kFailed, hit->code,
                                              hit->message);
            } else {
                coordinator.on_child_terminal(kv.first, TaskState::kSucceeded);
            }
        }

        BatchOutcome outcome;
        check(coordinator.find(started.id, &outcome), "SC-04b 批次可查");
        check(outcome.state == BatchState::kPartiallySucceeded,
              "SC-04b ③ 批次终态是 PartiallySucceeded（不是 Succeeded，也不是 Failed）");
        check(outcome.succeeded == 32, "SC-04b ③ 32 项成功");
        check(outcome.failed == 3, "SC-04b ③ 3 项失败");
        check(outcome.failed_tasks.size() == 3, "SC-04b 3 个失败任务可单独重试");

        // ---- ① 3 项各有独立诊断 ----
        check(outcome.child_failures.size() == 3, "SC-04b 3 项各有独立诊断（不是只有一个错误码）");
        bool op_ok = true;
        bool code_ok = true;
        bool message_ok = true;
        bool feature_ok = true;
        std::vector<std::uint32_t> failed_features;
        for (const ChildFailure &failure : outcome.child_failures) {
            if (failure.op_id != "feature.analysis") {
                op_ok = false;
            }
            if (failure.error_code.empty()) {
                code_ok = false;
            }
            if (!has_non_ascii(failure.error_message)) {
                message_ok = false;
            }
            if (!failure.feature.valid()) {
                feature_ok = false;
            }
            failed_features.push_back(failure.feature.value);
        }
        check(op_ok, "SC-04b 每条诊断都带 op_id");
        check(code_ok, "SC-04b 每条诊断都带稳定 error_code");
        check(message_ok, "SC-04b 每条诊断都带中文原因（不是空串）");
        check(feature_ok, "SC-04b 每条诊断都指明是哪个 FeatureId 失败");

        std::sort(failed_features.begin(), failed_features.end());
        const std::vector<std::uint32_t> expected_failed = { 5, 12, 30 };
        check(failed_features == expected_failed,
              "SC-04b 失败项恰好是 5 / 12 / 30（诊断没有错位到别的特征上）");

        std::vector<std::string> codes;
        for (const ChildFailure &failure : outcome.child_failures) {
            codes.push_back(failure.error_code);
        }
        std::sort(codes.begin(), codes.end());
        const bool distinct_codes = std::adjacent_find(codes.begin(), codes.end()) == codes.end();
        check(distinct_codes, "SC-04b 三条诊断的错误码互不相同（不是同一个原因复制三份）");

        // ---- ② 32 项结果可检索，且没有一项写到别人的 FeatureId 上 ----
        InMemoryResultStore store;
        std::vector<std::uint32_t> stored_features;
        bool all_committed = true;
        for (std::size_t i = 0; i < started.outcome.children.size(); ++i) {
            const TaskId task = started.outcome.children[i];
            const std::uint32_t feature = feature_of_task[task];
            if (std::find(expected_failed.begin(), expected_failed.end(), feature)
                != expected_failed.end()) {
                continue; // 失败项不产出结果
            }
            AnalysisResult result;
            result.result_id = 700 + i;
            result.task_id = task;
            result.test_run_id = run;
            result.channel_id = 0;
            result.op_id = "feature.analysis";
            result.parameters["feature_id"] = ParamValue::make_f64(static_cast<double>(feature));
            result.quality = QualityLevel::kTolerated;
            result.terminal_state = TaskState::kSucceeded;
            result.persistence = PersistenceState::kCommitted;
            result.batch_id = started.id;
            std::string err;
            if (!store.commit(result, &err)) {
                all_committed = false;
            }
            stored_features.push_back(feature);
        }
        check(all_committed, "SC-04b ③ 32 项结果全部发布成功");
        check(store.size() == 32, "SC-04b ③ 32 项结果可检索");

        std::sort(stored_features.begin(), stored_features.end());
        check(std::adjacent_find(stored_features.begin(), stored_features.end())
                      == stored_features.end(),
              "SC-04b ③ 32 项结果的 FeatureId 互不重复（没有两项写到同一列）");

        std::vector<std::uint32_t> expected_stored;
        for (std::uint32_t f = 1; f <= 35; ++f) {
            if (std::find(expected_failed.begin(), expected_failed.end(), f)
                == expected_failed.end()) {
                expected_stored.push_back(f);
            }
        }
        check(stored_features == expected_stored,
              "SC-04b ③ 结果集恰好是 1..35 减去 5/12/30（缺的就是失败的，不多不少）");

        // 逐项反查：每个结果里的 feature_id 必须等于它自己任务的请求。
        bool no_cross_write = true;
        for (std::size_t i = 0; i < started.outcome.children.size(); ++i) {
            const TaskId task = started.outcome.children[i];
            const std::uint32_t feature = feature_of_task[task];
            if (std::find(expected_failed.begin(), expected_failed.end(), feature)
                != expected_failed.end()) {
                continue;
            }
            AnalysisResult back;
            if (!store.query(700 + i, &back)) {
                no_cross_write = false;
                continue;
            }
            const auto it = back.parameters.find("feature_id");
            if (it == back.parameters.end()
                || static_cast<std::uint32_t>(it->second.scalar) != feature) {
                no_cross_write = false;
            }
            if (back.task_id != task) {
                no_cross_write = false;
            }
        }
        check(no_cross_write,
              "SC-04b ③ 没有任何一项被写到别人的 FeatureId 上（逐项反查 task↔feature）");
    }

    // ============================================ REC-02 20 项交集逐项对账
    {
        // 读仓库里的固定副本（`bin/Debug/Config/` 是构建输出目录，不在仓库里，
        // CI 上没有 → 2026-10-29 因它红 8 条）。
        const std::string ini = std::string(DVA_LEGACY_CONFIG_PINNED_DIR) + "/TestItems.ini";
        const TestItemsCatalog catalog = load_test_items_ini(ini);
        check(catalog.ok, "REC-02 TestItems.ini 可解析");

        // ---- 项目 4：G-6 确认 `33.34` 是少写逗号，配置已修 → 20 项、无候选 ----
        // 缺夹具时（虚拟机上没有旧系统目录）`policies` 是空的，直接下标会段错误。
        // **"崩溃"不是"失败"**（§11.8 纪律 1）：用空策略兜底，让断言红、进程活着。
        static const FeaturePolicy kNoPolicy{};
        auto policy_at = [&catalog](std::size_t i) -> const FeaturePolicy & {
            return i < catalog.policies.size() ? catalog.policies[i] : kNoPolicy;
        };
        const FeaturePolicy &policy4 = policy_at(4);
        check(policy4.feature_ids.size() == 20, "REC-02 项目 4 的可见子集是 20 项（已修配置）");
        check(policy4.malformed_candidates.empty(),
              "REC-02 项目 4 没有「可能丢失」候选（`33,34` 已是合法整数项）");

        std::vector<std::uint32_t> visible4;
        for (const FeatureId id : policy4.feature_ids) {
            visible4.push_back(id.value);
        }
        std::sort(visible4.begin(), visible4.end());
        const std::vector<std::uint32_t> expected_candidates4 = { 34, 35 };
        check(std::includes(visible4.begin(), visible4.end(), expected_candidates4.begin(),
                            expected_candidates4.end()),
              "REC-02 项目 4 现在包含 FeatureId 34/35（旧的「丢失的两项」已补回）");

        // ---- 项目 10：同样 20 项，含 23/27 ----
        const FeaturePolicy &policy10 = policy_at(10);
        std::vector<std::uint32_t> visible10;
        for (const FeatureId id : policy10.feature_ids) {
            visible10.push_back(id.value);
        }
        std::sort(visible10.begin(), visible10.end());
        const std::vector<std::uint32_t> expected_candidates10 = { 23, 27 };
        check(policy10.feature_ids.size() == 20 && policy10.malformed_candidates.empty()
                      && std::includes(visible10.begin(), visible10.end(),
                                       expected_candidates10.begin(), expected_candidates10.end()),
              "REC-02 项目 10 有 20 项，含 FeatureId 23/27（`22,26`）");

        // ---- 4 项"旧系统缺失"在新系统里必须存在（差异登记在案）----
        bool all_present = true;
        for (const std::uint32_t id : { 23u, 27u, 34u, 35u }) {
            if (find_feature(FeatureId(id)) == nullptr) {
                all_present = false;
            }
        }
        check(all_present, "REC-02 旧系统缺失的 4 项（23/27/34/35）在注册表里都存在");

        // ---- 顺序与文件一致 ----
        bool ascending4 = true;
        for (std::size_t i = 1; i < policy4.feature_ids.size(); ++i) {
            if (!(policy4.feature_ids[i - 1] < policy4.feature_ids[i])) {
                ascending4 = false;
            }
        }
        check(ascending4, "REC-02 项目 4 的可见子集顺序与文件一致（严格递增）");

        // ---- ★ 可见下标 ≠ 旧库列号（旧缺陷的正面反例）----
        //
        // 项目 4 的第 11 项（position 10）是 FeatureId 17。旧系统
        // `FormResultRecord.cs:1183` 用 `SelectedIndex + 1` 当列号，会把第 11 项
        // 当成 `ResultValue11`（峭度）——而它其实是"均方根振幅倾斜"。
        const int position = policy4.position_of(FeatureId(17));
        const int column = legacy_result_value(FeatureId(17));
        check(position == 10, "REC-02 FeatureId 17 在项目 4 的显示位置是 10");
        check(column == 17, "REC-02 FeatureId 17 的旧库列号是 17");
        check(position != column - 1,
              "REC-02 显示位置 ≠ 列号-1（旧系统用下标当列号会读成 ResultValue11）");

        // ---- 所有项目的子集都来自文件、无重复、列号互不相同 ----
        bool no_dup = true;
        bool columns_distinct = true;
        bool all_known = true;
        for (const FeaturePolicy &policy : catalog.policies) {
            std::vector<std::uint32_t> ids;
            for (const FeatureId id : policy.feature_ids) {
                ids.push_back(id.value);
                if (find_feature(id) == nullptr) {
                    all_known = false;
                }
            }
            std::vector<std::uint32_t> sorted = ids;
            std::sort(sorted.begin(), sorted.end());
            if (std::adjacent_find(sorted.begin(), sorted.end()) != sorted.end()) {
                no_dup = false;
            }
            std::vector<int> cols;
            for (const FeatureId id : policy.feature_ids) {
                cols.push_back(legacy_result_value(id));
            }
            std::sort(cols.begin(), cols.end());
            if (std::adjacent_find(cols.begin(), cols.end()) != cols.end()) {
                columns_distinct = false;
            }
        }
        check(no_dup, "REC-02 13 个项目的可见子集都没有重复项");
        check(columns_distinct, "REC-02 每个项目的列号互不相同（不会两列写同一个特征）");
        check(all_known, "REC-02 所有可见项都能在注册表里查到（没有野编号）");

        // ---- 差异总数：G-6 修完配置后归零 ----
        std::size_t total_candidates = 0;
        for (const FeaturePolicy &policy : catalog.policies) {
            total_candidates += policy.malformed_candidates.size();
        }
        check(total_candidates == 0,
              "REC-02 修完 `33,34` / `22,26` 后不再有对账差异（旧口径是 4 项）");
    }

    evidence.set_failures(failures);
    if (failures == 0) {
        std::printf("\nP5_SCENARIO_S4_PASSED\n");
        return 0;
    }
    std::printf("\nP5_SCENARIO_S4_FAILED: %d\n", failures);
    return 1;
}
