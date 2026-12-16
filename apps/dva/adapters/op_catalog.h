// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `application::IOpCatalog` 的生产实现（T-UI-013，规格：P9 详细设计 §8.7.2）
//
// ## 为什么在 `apps/` 而不是 `src/application/`
//
// `application.may_include` 只有 domain/application/store/std。本适配器要读
// `ops/catalog.json`（经 `dva::json`）并持有 `bridge::OpCatalog`，两样都不在白名单里。
// `OpCatalog.h` 的头注释已经把这条边界写死："适配器在 `apps/dva/adapters`"。
//
// ## 为什么 caps 要自己解析
//
// `domain::OpSpecView` 不承载 `caps`（T-APP-026 未落地），而 `bridge::OpCatalog` 的
// 公开面只有 `specs()` / `find()` / `output_units()`——**没有 caps**。改 bridge 等于动
// P4 的契约；在适配器里再解析一遍 100 KB 的 JSON 代价可忽略。T-APP-026 落地后这段删掉。
//
// 同一份自解析还负责两件 `OpSpecView` 也拿不到的事：
//   * `impl`（→ 引擎 id 的映射来源，§8.7.2 的显式表）；
//   * **参数类型**与**输出类型**。`OpParamSpec` 只有 `name` + `required`，类型被丢掉了，
//     而 `IEngineLease::invoke` 只给"名字未知的数组"，适配器必须知道哪个参数是
//     `f64_vec`、哪路输出是 `utf8`，否则既拼不出 `bridge::value`，也分配不出缓冲。
//
// ## 三条判据（§8.7.2 的"最重要的部分"）
//
//   `loaded()`      解析成功 **且** `bridge::OpCatalog::size() > 0`
//   `find()`        目录有该 op **且** 有 caps **且** `output_units() != nullptr`
//                   —— 缺 caps 返回 `nullopt`，**不得**造一个默认能力条目
//   `has_backend()` `find` 成功 **且** impl 能映射到引擎 **且** 该引擎此刻可用

#pragma once

#include "dva/application/ports/OpCatalog.h"

#include "settings.h"
#include "dva/bridge/OpCatalog.h"

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dva {
namespace app {

/// 一个参数的完整声明（`OpSpecView::OpParamSpec` 只有 `name` + `required`，
/// 类型与校验条件都被 bridge 丢掉了——而表单必须按类型生成控件，见 S4a 的 D2）。
struct ParamDecl
{
    std::string name;
    std::string type; ///< "f64" / "f64_vec" / "utf8"
    bool required = true;
    bool has_default = false;
    double default_value = 0.0;
    bool has_gt = false; ///< `gt` 条件（`fs > 0` 这类）
    double gt = 0.0;
    bool finite = false;
    int min_len = 0; ///< `f64_vec` 的最短长度（表单不生成控件，但要校验）
};

/// 自解析出来的、`OpSpecView` 不承载的元数据。
struct OpMeta
{
    /// 全部参数声明，**保持目录顺序**（表单按这个顺序排）。
    std::vector<ParamDecl> params;
    application::OpCaps caps;
    std::string title;              ///< 目录的 `title`（中文，方法卡显示用）
    std::string impl;               ///< 目录的 `impl`，如 `m2c::bode_plot`
    std::string algorithm_version;  ///< 目录的 `algorithm_version`
    /// `type == "f64_vec"` 的参数名，**保持目录顺序**——`IEngineLease::invoke` 的
    /// `inputs[i]` 按这个顺序取名字。
    std::vector<std::string> array_params;
    /// 每路输出的名字与"是不是文本"。顺序与 `outputs[]` 严格一致（含 `diagnostics`）。
    std::vector<std::string> output_names;
    std::vector<bool> output_is_text;
    /// 文本输出的字节容量（目录的 `max_bytes`；缺省 8192）。只有 `output_is_text[i]`
    /// 为真的位置有意义——`bridge::value::writable_utf8` 需要显式容量。
    std::vector<std::uint32_t> output_text_bytes;
};

class OpCatalogAdapter final : public application::IOpCatalog
{
public:
    /// 从目录 JSON **文本**加载。失败返回 false 并填 `error`（中文，可直接上屏），
    /// 且保持"未加载"状态（旧的已加载内容会被清空——半个目录比没有目录更危险）。
    bool load(std::string_view json_text, std::string *error);

    std::optional<application::CatalogEntry> find(const std::string &op_id) const override;
    bool has_backend(const std::string &op_id) const override;
    /// 带作用域的重载：离线页传 `kOffline`，在线页将来传 `kOnline`（**不用再改签名**）。
    bool has_backend(const std::string &op_id, EngineScope scope) const;
    bool loaded() const override;

    /// 自解析的元数据（供引擎适配器拼 `bridge::value`）。未加载或没有该 op 时返回 nullptr。
    const OpMeta *meta(const std::string &op_id) const;

    /// `impl` 前缀 → 引擎 id 的**唯一**映射点（§8.7.2 的显式表）。
    /// 无映射返回空串——**不要**退化成"取 impl 第一段"：`plugin_ref::id()` 返回的是
    /// manifest 的 `id`（实测 `org.dva.engine.m2c`），与 `impl` 前缀之间没有通用约定。
    static std::string engine_id_for(const std::string &impl);

    /// "这个算子在某个作用域下能不能算"的注入点（T-UI-020）。
    ///
    /// 为什么不在这里解析引擎：解析要做 `ops → scopes → default` + 能力校验，
    /// 那是 `EngineRouter` 的职责。目录适配器只负责"问一句"——两份实现必然分叉。
    /// 未注入时退回旧行为（`impl` 前缀 → 引擎 → `available()`），测试 fake 用得到。
    void set_backend_probe(std::function<bool(const std::string &, EngineScope)> fn);

    /// 引擎可用性查询的注入点。
    ///
    /// 为什么是 `std::function` 而不是直接持 `IEngineFacade&`：两个适配器互相需要
    /// （目录要问"这个引擎在不在"，引擎要问"这个 op 的参数名"），直接互相持有会成环。
    /// 目录侧只需要一个只读谓词，注入函数把环断在这里。
    void set_engine_available(std::function<bool(const std::string &)> fn);

    /// 目录里的算子个数（诊断用）。
    std::size_t size() const;

    /// 全部 op_id，**保持目录顺序**。
    ///
    /// 为什么放在适配器而不是端口：`IOpCatalog` 的冻结契约只有
    /// `find/has_backend/loaded`（单查，没有枚举）。S4a 的方法卡需要枚举，
    /// 但"给端口加枚举"是改 application 的契约（§0.3 第 7 条），所以枚举留在
    /// 适配器上，由 `main.cpp` 经 `ShellContext` 注入给页面。
    std::vector<std::string> op_ids() const;

private:
    bridge::OpCatalog bridge_;
    std::map<std::string, OpMeta> meta_;
    std::function<bool(const std::string &)> engine_available_;
    std::function<bool(const std::string &, EngineScope)> backend_probe_;
};

} // namespace app
} // namespace dva
