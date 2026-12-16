# spdlog 1.17.0（vendored）

本目录是 **原样复制**的第三方代码，**不得就地修改**。改动要么升级版本，要么在
`dva::log` facade 层做包装。

| 项 | 值 |
|---|---|
| 上游 | https://github.com/gabime/spdlog |
| 版本 | **1.17.0**（`include/spdlog/version.h`：`SPDLOG_VER_MAJOR 1 / MINOR 17 / PATCH 0`） |
| 许可 | **MIT**（见同目录 `LICENSE`，sha256 前 16 位 `d678c20826e13925`） |
| 捆绑依赖 | `{fmt}` **12.1.0**（`SPDLOG_FMT_EXTERNAL` 未定义时用捆绑版，**不需要单独引入 fmt**） |
| 引入日期 | 2026-10-23 |
| 来源 | 复用团队已有副本 `D:\svn\cgn_gate_2800\include\spdlog-1.17.0\include`（**只拷 `include/` 与 `LICENSE`**；上游的 tests/bench/example/docs 未拷，减少仓库体积） |
| 文件数 | 106（`include/spdlog/**` + `LICENSE` + 本文件） |

## 为什么 vendor 而不是引用外部路径

构建**不得**依赖 `D:\svn\...` 这类开发者机器路径（对应 `T-ENG-016`「干净目录构建测试」）。
vendor 之后，干净 clone 就能构建，且版本被钉死在仓库里——不会出现"同事机器上是 1.16、
CI 上是 1.17"这种只有换机器才暴露的问题。

## 用法约束（踩过的坑，别重复踩）

1. **头文件模式**：不定义 `SPDLOG_COMPILED_LIB` 即为 header-only，无需编译 `.cpp`。
   若将来要编译库，必须同时定义 `SPDLOG_COMPILED_LIB`，二者不能混。
2. **不要 `#include <spdlog/fmt/std.h>`**：它会把 `std::filesystem` 拖进来，
   **GCC 9.x 链接需要额外 `-lstdc++fs`**。本项目不需要格式化 `std::filesystem::path`。
3. 业务代码**不许**直接 `#include <spdlog/...>`，只许经 `dva::log` facade
   （见 `docs/architecture/engineering-baseline.md` §3.1）。
4. 升级流程：整目录替换 → 更新本文件的版本与 sha256 → 跑 `T-ENG-049` 的日志契约测试
   → 在 `LICENSE-AUDIT.md` 更新版本。

## 已验证 / 未验证

| 平台 | 结论 | 证据 |
|---|---|---|
| Windows / MSVC 2019 16.11（v142），`/std:c++17 /W4 /permissive-` | **通过** | 2026-10-23 探针编译运行成功：`PROBE_OK spdlog=1.17.0 fmt=120100`，异步 + 轮转文件 + 环形缓冲均工作，输出合法 JSONL |
| 麒麟 V10 SP1 / g++ 9.3.0（-10kylin2），CMake 3.16.3 | **通过（2026-10-23）** | 0 warning、`ctest` 1/1、输出合法 JSONL。证据：`dva/p0/docs/status/spdlog-probe-20261023-linux.log` |

> **第一次在麒麟上跑是链接失败的**：`undefined reference to 'pthread_create'`。
> 原因不在 spdlog，而在 `dva/third_party/spdlog.cmake`——异步 logger 用 `std::thread`，
> GCC 下 `pthread_create` 不在默认链接集里，接口目标必须传播 `Threads::Threads`。
> 这个缺陷在 Windows 上完全看不出来（MSVC 没有独立的 pthread 库），
> 是典型的「单平台探针通过 ≠ 跨平台通过」。已在 `spdlog.cmake` 修掉并复验两端。

> 静态排查结论：`include/` 内**没有** `std::bit_cast`、`#include <format>`、无条件 `std::filesystem`；
> `is_constant_evaluated` 有 C++17 回退分支（`fmt` 自实现）。C++17 模式下 GCC 9.3 的主要风险
> 只剩编译器自身 bug，需实机确认。
