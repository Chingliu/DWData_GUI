// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 页面可用的**窄接口**（设计 §2.2 / §8.4）。
//
// 三条"不做什么"：
//   * **不暴露** `store` / `bridge` / 插件——页面只认识 `application` 的端口；
//   * **不拥有**服务生命周期——服务由 `apps/dva/main.cpp` 建、活过所有页面
//     （设计 §4.8.2 纪律 2：页面销毁不得带走仍在运行的任务所依赖的服务）；
//   * 不做权限（P9 无权限模型）。

#pragma once

#include "OfflineWorkflow.h"
#include "BatchView.h"
#include "PipelineView.h"
#include "ResultView.h"
#include "UserSession.h"
#include "SettingsPanel.h"

#include "dva/application/ports/EngineFacade.h"
#include "dva/application/ports/FeatureQuery.h"
#include "dva/application/ports/OpCatalog.h"
#include "dva/ui/PlotBindingTable.h"

#include <QString>

#include <string>
#include <vector>

namespace dva {
namespace ui {
namespace shell {

/// 服务就绪状态（设计 §8.2 五态的第一层：装配是否完成）。
enum class ServiceState {
    kNotAssembled, ///< 目录或引擎没装上——全部分析入口禁用
    kReady, ///< 都装上了
};

class ShellContext
{
public:
    ShellContext() = default;

    /// 目录端口。**可以为 nullptr**（未装配），页面必须处理这种情况。
    void set_catalog(const application::IOpCatalog *catalog) { catalog_ = catalog; }
    const application::IOpCatalog *catalog() const { return catalog_; }

    /// 引擎门面。可以为 nullptr。
    void set_engine(const application::IEngineFacade *engine) { engine_ = engine; }
    const application::IEngineFacade *engine() const { return engine_; }

    /// 装配结论。由 `main.cpp` 在装配完成后写一次，页面只读。
    void set_service_state(ServiceState state) { state_ = state; }
    ServiceState service_state() const { return state_; }

    /// 顶栏/健康卡用的一句话状态。**由装配方给出**，不由页面拼。
    void set_status_text(const QString &text) { status_text_ = text; }
    const QString &status_text() const { return status_text_; }

    /// 采集流水线（S1）。可以为 nullptr——页面据此走"服务未装配"。
    void set_pipeline(IPipeline *p) { pipeline_ = p; }
    IPipeline *pipeline() const { return pipeline_; }

    /// 在线批次（S2）。可以为 nullptr——页面据此走"服务未装配"。
    ///
    /// 与 `pipeline()` 分开的两个接口，因为它们回答两个问题：
    /// "文件进来没有"（`IPipeline`）与"进来的文件算完没有"（`IBatchQuery`）。
    /// 合成一个接口会让"只装配了采集、没装配分析"这种真实状态无法表达。
    void set_batches(IBatchQuery *b) { batches_ = b; }
    IBatchQuery *batches() const { return batches_; }

    /// 结果历史（S3b）。可以为 nullptr——页面据此走"服务未装配"。
    void set_results(IResultCatalog *r) { results_ = r; }
    IResultCatalog *results() const { return results_; }

    /// 结果明细的特征序列查询。可以为 nullptr——双击行时如实提示未装配，
    /// 不把"没有明细服务"伪装成"这条结果没有特征"。
    void set_feature_query(application::IFeatureQuery *q) { feature_query_ = q; }
    application::IFeatureQuery *feature_query() const { return feature_query_; }

    /// 当前用户会话（P7-B2）。**可空**：UI 探针不登录，页面必须能处理 nullptr。
    void set_user_session(IUserSession *s) { user_session_ = s; }
    IUserSession *user_session() const { return user_session_; }

    /// 离线闭环的工作流（S4a）。可以为 nullptr——页面据此走"服务未装配"。
    void set_offline_workflow(IOfflineWorkflow *w) { workflow_ = w; }
    IOfflineWorkflow *offline_workflow() const { return workflow_; }

    /// 方法卡的**显示摘要**（op_id + 中文标题 + 耗时提示）。
    ///
    /// 为什么由外部注入而不是从端口取：`IOpCatalog` 的冻结契约没有枚举
    /// （只有 `find/has_backend/loaded`）。枚举来自 app 层的目录适配器，
    /// 在 `main.cpp` 里映射成这个中性结构再交给页面——`ui` 层不认识 `adapters`。
    struct OpSummary
    {
        std::string op_id;
        QString title;
        std::uint32_t cost_hint_ms = 0;
    };
    void set_op_summaries(std::vector<OpSummary> v) { ops_ = std::move(v); }
    const std::vector<OpSummary> &op_summaries() const { return ops_; }

    /// 绘图绑定表（`ops/plot-bindings.json`）。可以为 nullptr。
    ///
    /// 由 `main.cpp` 加载后注入——**解析器在 app 层**（`apps/dva/plot_bindings.*`），
    /// `ui` 层只吃结构体（`ui.may_include` 不含 json）。探针与 dva.exe 共用同一份。
    void set_plot_bindings(const ui::PlotBindingTable *t) { bindings_ = t; }
    const ui::PlotBindingTable *plot_bindings() const { return bindings_; }

    /// 设置页的窄接口。可以为 nullptr（未装配 → 页面显示"服务未装配"）。
    void set_settings_panel(ISettingsPanel *panel) { settings_ = panel; }
    ISettingsPanel *settings_panel() const { return settings_; }

    /// 试验项目条目（设计 D-1：项目选择是 UI 的职责，UI 却不认识 TestItemsCatalog
    /// ——同 `OpSummary` 的套路：app 层映射成中性结构再注入）。
    struct TestItemEntry
    {
        int index = -1; ///< 旧索引（传给 `select_test_item` / `load_file`）
        QString id; ///< 稳定 ID（tooltip；页面**不**拿它当显示名）
        QString name; ///< 显示名
    };
    void set_test_items(std::vector<TestItemEntry> v) { test_items_ = std::move(v); }
    const std::vector<TestItemEntry> &test_items() const { return test_items_; }

    /// 按旧索引取显示名；查不到返回空串（**不猜**，调用方显示 `—`）。
    QString test_item_name(int index) const
    {
        for (const TestItemEntry &e : test_items_) {
            if (e.index == index) {
                return e.name;
            }
        }
        return QString();
    }

    /// `has_backend` 的安全包装：没有目录时返回 false（而不是崩）。
    bool has_backend(const std::string &op_id) const
    {
        return catalog_ != nullptr && catalog_->has_backend(op_id);
    }

private:
    std::vector<TestItemEntry> test_items_;
    const application::IOpCatalog *catalog_ = nullptr;
    const application::IEngineFacade *engine_ = nullptr;
    ServiceState state_ = ServiceState::kNotAssembled;
    QString status_text_;
    IOfflineWorkflow *workflow_ = nullptr;
    IPipeline *pipeline_ = nullptr;
    IBatchQuery *batches_ = nullptr;
    IResultCatalog *results_ = nullptr;
    application::IFeatureQuery *feature_query_ = nullptr;
    IUserSession *user_session_ = nullptr;
    ISettingsPanel *settings_ = nullptr;
    const ui::PlotBindingTable *bindings_ = nullptr;
    std::vector<OpSummary> ops_;
};

} // namespace shell
} // namespace ui
} // namespace dva
