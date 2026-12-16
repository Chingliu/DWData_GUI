// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `ops/plot-bindings.json` → `PlotBindingTable` 的解析器（P6-S2，S4a 起共享）
//
// **为什么在 apps 而不在 src/ui**：`ui` 层的 `may_include` 不含 `json`
// （dependency-rules.json）。分层不是洁癖：绑定表格式变化只影响这一个文件，
// ui 层只吃结构体。
//
// **S4a 起它不再属于探针**：原先在 `apps/plot_probe/binding_loader.*`，
// 于是离线页只能写死一条 binding（复制一份解析器必然漂移）。现在它是
// `dva_app_adapters` 的一部分，探针与 `dva.exe` 共用同一份实现。

#pragma once

#include "dva/ui/PlotBindingTable.h"

#include <string>
#include <string_view>

namespace dva {
namespace app {

/// `bindings_json`：plot-bindings.json 的全文；
/// `catalog_json`：ops/catalog.json 的全文——用来把 claim 的输出名换成**目录下标**
/// （`ResultAssembler` 从不写 `OutputDesc::output_id`，按名字匹配在今天不可能）。
bool load_bindings(std::string_view bindings_json, std::string_view catalog_json,
                   ui::PlotBindingTable *out, std::string *err);

} // namespace app
} // namespace dva
