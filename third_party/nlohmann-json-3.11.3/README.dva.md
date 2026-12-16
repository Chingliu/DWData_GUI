# nlohmann/json 3.11.3（vendored）

本目录是 **原样复制**的第三方代码，**不得就地修改**。改动要么升级版本，要么在
`dva::json` facade 层做包装（见 `docs/architecture/engineering-baseline.md` §3.3）。

| 项 | 值 |
|---|---|
| 上游 | https://github.com/nlohmann/json |
| 版本 | **3.11.3**（`include/nlohmann/json.hpp` 内 `NLOHMANN_JSON_VERSION_MAJOR 3 / MINOR 11 / PATCH 3`） |
| 许可 | **MIT**（见同目录 `LICENSE.MIT`，sha256 前 16 位 `86b998c792894ccb`） |
| 引入日期 | 2026-10-25 |
| 来源 | `https://github.com/nlohmann/json/releases/download/v3.11.3/json.hpp`（单头，919,975 B）+ `LICENSE.MIT`（1,076 B） |
| 文件数 | 2（`include/nlohmann/json.hpp` + `LICENSE.MIT`）+ 本文件 |
| 分发形态 | 静态编入（header-only） |

## 为什么 vendor 而不是用系统包 / FetchContent

- 构建**不得**依赖开发者机器路径，也不得在构建期联网（麒麟 VM 无外网、CI 需可复现）；
- 版本钉死在仓库里，不会出现"同事 3.11.2、CI 3.12.0"这种只有换机器才暴露的差异；
- 与 spdlog 的引入方式一致（`third_party/<lib>.cmake` 提供 `dva::<lib>` 接口目标）。

## 用法约束（项目规则，违反即缺陷）

1. **全仓只有 `src/json/Json.cpp` 一个翻译单元可以 `#include <nlohmann/json.hpp>`。**
   这条由 `dependency-rules.json` 的 **C-25**（path 级白名单）强制，
   并由 `dva/p0/tests/arch/selftest.py` 的正负 fixture 证明它真的会报错。
2. 业务代码只许 `#include <dva/json/Json.h>`（facade）。**第三方类型不得出现在任何对外头文件里**
   （`engineering-baseline.md` §1.4）。
3. 解析必须**判重复键**：nlohmann 默认"后者覆盖"，与 `MANIFEST-SCHEMA-V0.md` §3.2 冲突，
   facade 用 `parser_callback` 补守卫（见 `src/json/Json.cpp` 注释）。
4. 升级流程：整文件替换 → 更新本文件的版本与 sha256 → 更新 `licenses.json` 与
   `LICENSE-AUDIT.md` → 跑 `check_licenses.py` 与 `json_corpus` 等价性测试。

## 已知代价

- 编译时间：单个 TU 约 +1.5–3 s（`json.hpp` 919 KB 模板）。**只允许一个 TU 引入**，这是规则的另一半理由。
- 供应链：多一个需要跟踪 CVE 的依赖（header-only，攻击面限于解析不可信输入，风险低但非零）。
