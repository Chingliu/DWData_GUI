# SQLite 3.45.0（vendored amalgamation）

## 来源

| 项 | 值 |
|---|---|
| 上游 | <https://www.sqlite.org/2024/sqlite-amalgamation-3450000.zip> |
| 版本 | **3.45.0**（2024-01-15） |
| `SQLITE_SOURCE_ID` | `2024-01-15 17:01:13 1066602b2b1976fe58b5150777cced894af17c803e068f5918390d6915b46e1d` |
| 文件 | `sqlite3.c`、`sqlite3.h`、`sqlite3ext.h`（**未改一字节**） |
| 许可 | Public Domain（作者放弃版权，见 `sqlite3.h` 头部的 dedication 段） |

## 校验和（sha256）

```
sqlite3.c   7956a38f236a6be6c0bb30c96ba4f85f19e5a69f6beb6d2c62c9d246972a6775
sqlite3.h   0c207567adc631521a353e067cfbc5044ebf11868f3c3fbf3178d6990409740e
```

**升级时**：换文件 → 改本表与 `licenses.json` 的 sha → 改 `sqlite.cmake` 里的版本宏 →
跑 `tools/check_licenses.py` 与 `p7.store_schema`（后者证明 schema 仍能在新版本上建起来）。

## 为什么不改一字节

`sqlite3.c` 是生成物（amalgamation）。改它等于让"上游版本"变成一个说不清的东西——
下次升级时没人能判断差异是上游的还是我们加的。需要调行为一律走**编译宏**
（见 `../sqlite.cmake`），需要补丁就等上游。

## 为什么用 3.45 而不是更新的版本

P7 只用到 3.45 之前就有的特性：`STRICT`（3.37）、`RETURNING`（3.35）、
`json_group_array`（3.38）、部分索引。选一个**已发布一段时间**的版本，
比选最新版更容易在麒麟（gcc 9.3）和 MSVC 2017 上都编过。
