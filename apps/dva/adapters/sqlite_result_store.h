// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `IResultStore` 的 SQLite 实现（P7-A2 / T-STORE-020/021）
//
// ## 为什么在 apps 而不是 store
//
// 两条硬约束（DEV-039、C-25）：
//   * `store` 的 include 白名单是 `domain/store/third_party/std`，**没有 application**
//     —— 它看不见 `AnalysisResult`；
//   * 只有 `src/json/Json.cpp` 能引 nlohmann，上层要用 JSON 只能经 `dva::json` 门面。
//
// 所以"翻译"必须落在同时能看见两者的一层：`apps/dva/adapters/`。
// store 那边只把 `axis`/`dims`/`parameters`/`diagnostics`/`input_ranges` 当**不透明 TEXT**。
//
// ## JSON 列的形状（与 `docs/specs/schema-v1-results.sql` 的列注释对应）
//
// | 列 | 形状 | 备注 |
// |---|---|---|
// | `axis` | `{"kind":1,"sample_rate_hz":25600,"t0_s":0.5}` | **六种 kind 全覆盖**，见下 |
// | `dims` | `[1024]` | u64 |
// | `dim_labels` | `["t","x"]` | 字符串 |
// | `parameters` | `{"fs":25600,"l":1024,"feature_id":11}` | `ParamValue` 三态：f64 / f64_vec / utf8 |
// | `diagnostics` | `[{"code":"…","message":"…","truncated":false,"missing":false}]` | |
// | `input_ranges` | `[{"start":0,"count":0,…}]` | 定长结构，用 JSON 只因"通常 1 条" |
//
// ## axis 的六种 kind 必须全覆盖
//
// `.dvres` 的二进制编码只写了 `uniform_time` 一种（`dvres_store.cpp:372-375`），
// 其余五种 kind 的字段**静默丢失**、读回来是默认值且不报错。这里是同一个坑的第二次机会：
// 编码器只有一处实现、按 kind 全覆盖，且用例逐个 kind 往返。
//
// ## 精度
//
// `dva::json::Writer::value(double)` 用 `%.17g`（最短往返），所以 `1.0/3.0` 这类值
// 序列化再解析回来**逐位相等**。这是 P4/P5"与 expected 逐位一致"这条锚点的前提；
// 若哪天有人把它换成 `std::to_string`（6 位小数），这条锚点会当场失效。

#pragma once

#include "dva/application/Result.h"
#include "dva/application/ports/ResultStore.h"
#include "dva/application/ports/DiagnosticsSink.h"
#include "dva/store/Database.h"

#include <memory>
#include <string>

namespace dva {
namespace app {

class SqliteResultStore final : public application::IResultStore
{
public:
    /// `result_dir_utf8` 是**结果目录**（载荷落在它下面的 `payloads/`）。
    SqliteResultStore(store::Database &db, std::string result_dir_utf8,
                       application::IDiagnosticsSink *diag = nullptr);

    bool commit(const application::AnalysisResult &result, std::string *err,
                application::ResultId *canonical = nullptr) override;
    std::optional<application::ResultId> find_by_cache_key(std::string_view key) override;
    bool query(application::ResultId id, application::AnalysisResult *out) override;
    std::shared_ptr<const application::AnalysisResult> acquire(application::ResultId id) override;
    bool erase(application::ResultId id, std::string *err) override;
    std::size_t size() const override;

    /// 写库时注入的操作员（§5.5）。登录/换人时由 `main.cpp` 调一次。
    void set_operator(std::int64_t user_id, std::string name);

private:
    store::Database &db_;
    std::string result_dir_;
    std::int64_t operator_id_ = 0;
    std::string operator_name_;
    application::IDiagnosticsSink *diag_ = nullptr;
};

} // namespace app
} // namespace dva
