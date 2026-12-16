// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 两个库的迁移清单（P7-A1 / T-STORE-017）
//
// ## 事实源是 .sql 文件，不是这里的字符串
//
// v1 的 DDL 写在 `docs/specs/schema-v1-results.sql` / `schema-v1-system.sql`，
// 由 CMake 在 configure 期读进来、生成 `SchemaV1*Sql.h`（raw string），本文件只是
// 把生成物包成 `Migration`。
//
// 为什么不在 C++ 里再抄一份 DDL：抄一份就有两份事实源，而它们一定会漂移——
// 漂移的那天不会报错，只会在某个用户的库上少一列。门禁比对的是 .sql，
// 编译进去的也是 .sql，两者同源。
//
// ## 为什么两个库的迁移清单分开
//
// 账号库与结果库各自独立版本（DEV-037）。把它们塞进一个清单，就会出现
// "结果库升级失败连带账号库停在半路"——而账号库出问题等于登不进去。

#pragma once

#include "dva/store/Migration.h"

#include <vector>

namespace dva {
namespace store {

/// 结果库当前的 schema 版本（= 清单里最后一步的版本号）。
///
/// 测试用它代替写死的 `1`：加一步迁移就改一处，而不是让十几个用例各写一个数字
/// 然后同时过期（v2 落地时踩过——所有断言都写 `== 1`）。
/// 定义在 `Schema.cpp`（那里才看得见生成的 DDL 头）。
int results_schema_version();

/// 结果库（`<结果目录>/dva-results.db`）的迁移清单。
const std::vector<Migration> &results_migrations();

/// 系统库（`config/dva.db`）的迁移清单。
const std::vector<Migration> &system_migrations();

} // namespace store
} // namespace dva
