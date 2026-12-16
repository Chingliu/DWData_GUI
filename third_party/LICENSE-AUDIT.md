# 依赖许可登记（dva/third_party）

> 规则：新增依赖的 PR 必须同时改本文件，否则不予合并（`AGENTS.md` §16.3）。
> 本目录的依赖随 **DVA 主程序**分发，许可证 **GPL-3.0-or-later**。
> 算法库（仓库根 `matlab2cpp/`）有自己的一份 `LICENSE-AUDIT.md`，不要混。

| 依赖 | 版本 | 许可 | 条款 | 用途 | 修改过? | 分发形态 | 与 GPL-3.0-or-later |
|---|---|---|---|---|---|---|---|
| **spdlog** | **1.17.0**（vendored，`spdlog-1.17.0/`） | **MIT** | — | 日志引擎（`dva::log` facade 之下） | 否（原样复制，只取 `include/` + `LICENSE`） | 静态编入（header-only） | ✅ 兼容（MIT 可并入 GPL-3.0） |
| **{fmt}** | **12.1.0**（spdlog 捆绑，`spdlog/fmt/bundled/`） | **MIT** | — | 格式化后端（不单独引入） | 否 | 随 spdlog 编入 | ✅ 兼容 |
| **FFTW** | **3.3.10**（vendored，`fftw-3.3.10/`） | **GPL-2.0-or-later** | — | FFT 双后端的第二后端（`engine.m2c`，`M2C_FFT_DUAL`） | 否（原样复制，只删 `doc/ tests/ mpi/ libbench2/ tools/` 与 autotools 链路，C 源码一个字节未改） | 静态编入（`BUILD_SHARED_LIBS=OFF`） | ⚠️ **copyleft**：项目已是 GPL-3.0-or-later，**义务不变**，但**永久关闭闭源商业版**（除非拆包或购商业许可）。见 ADR-0009 复评条件 2 |
| **nlohmann/json** | **3.11.3**（vendored，`nlohmann-json-3.11.3/`） | **MIT** | — | JSON 解析与发射（`dva::json` facade 之下；全仓只有 `src/json/Json.cpp` 引入） | 否（原样复制，只取 `include/nlohmann/json.hpp` + `LICENSE.MIT`） | 静态编入（header-only） | ✅ 兼容（MIT 可并入 GPL-3.0） |
| **SQLite** | **3.45.0**（vendored，`sqlite-3.45.0/`） | **Public Domain** | — | 结果库与账号库的持久化（`dva::sqlite`，P7） | 否（amalgamation 原样复制，`sqlite3.c` 一个字节未改） | 静态编入（独立 `STATIC` 目标，告警全关） | ✅ 兼容（public domain，无附加义务） |
| **Qwt** | **6.3.0**（vendored 源码，`qwt-6.3.0/`） | Qwt License 1.0（= LGPL-2.1 + 例外） | — | 绘图（P6/P9 的图谱与探针） | 否（`src/` 原样，未改一字节） | **动态链接**（`SHARED`，产出 `qwt.dll` / `libqwt.so`） | ✅ 兼容（LGPL 可并入 GPL-3.0；**动态链接义务**：随包分发 `.dll` 与许可原文） |
| **Qwt 7（fork）** | **7.5.2**（vendored 源码，`qwt-7.5.2/`；上游 `czyt1988/QWT` @ **`cab9dd9`**） | core/plot：Qwt License 1.0（= LGPL-2.1 + 例外）；plot3d：**zlib-like**（`COPYING-qwtplot3D`，源自 SciDAVis/qwtplot3d；另内嵌 **gl2ps**，LGPL-2.1+ / GL2PS 双许可） | — | 绘图（分支 `feat/qwt7-3d-waterfall`：2D 走 qwtplot，3D 瀑布走 qwtplot3d） | 否（`src/` 原样，未改一字节） | **动态链接**（三个 `SHARED`：`qwtcore` / `qwtplot` / `qwtplot3d`） | ✅ 兼容（`COPYING` 与 6.3.0 **逐字节相同**，sha256 前 16 位同为 `d8737db330e1eeb4`；动态链接义务不变，但**要分发 3 个库 + 3 份许可原文**） |
| **ElaWidgetTools** | **2.0.0 @ `b05c142`**（git submodule，`Chingliu/ElaWidgetTools_RainbowCandyX`） | **MIT** | — | 主界面控件库（Fluent 风格 Qt Widgets） | 否（原样，不改上游源码；动态构建用 CMake normal 变量绕过 fork 的 FORCE） | 动态链接（SHARED，DvaEla.cmake 强制 normal 变量 OFF） | ✅ 兼容（MIT 可并入 GPL-3.0） |
| **Qt 5.14.2 / 5.15.2** | 系统安装 | LGPL-3.0 / GPL-3.0 双许可 | — | UI 框架 | 否 | 动态链接 | ⏳ 待登记（选 LGPL 分支时的合规动作） |
| **DWDataReader SDK** | 5.0.8 | 专有（Dewesoft 许可） | — | `.dxd` 解析 | 否（原样复制，未改一字节） | 运行期 dlopen（不链接）；`dwdatareader-5.0.8/` 的双平台副本**随仓库分发**（2026-11-07 起，见下节），构建期自动探测注入测试 | ⚠️ **偏离 `AGENTS.md` §16.7**：该条禁止提交专有产物；本次由项目负责人书面确认**已取得再分发授权**后入库。授权撤回即回退（三处同改：`.gitignore`、本文件、`README.dva.md`） |

## DWDataReader 入库的依据（2026-11-07）

- **再分发授权**：由项目负责人（仓库所有者 Chingliu）在 2026-11-07 明确确认
  "已取得 Dewesoft 的再分发授权"，并据此要求把 `dwdatareader-5.0.8/` 下的
  双平台运行时纳入仓库。此前本文件与 `README.dva.md` 记录的是"包内无再分发条款文本、
  只能每台机器本地自备"——**那条记录描述的是当时的认知，不是授权本身**；
  授权依据在仓库之外（与 Dewesoft 的书面往来），本文件只登记"谁在何时确认过"。
- **入库范围**：只有两个文件，逐字节原样，未做任何修改：

  | 文件 | sha256 |
  |---|---|
  | `linux-x64/DWDataReaderLib64.so` | `3a28a54de56ab163de90a048beb055ac6b21d815992910b932adb4ffe141438a` |
  | `windows-x64/DWDataReaderLib64.dll` | `9f41cea183e989c05db82990f7c954f248b1dd8d324eb71fcb18e2dfdad484c4` |

- **许可证正文**：厂商 zip **未附带独立的许可文本**，所以 `licenses.json` 里没有
  `license_file` / `license_sha256_16` 两个字段（`check_licenses.py` 对缺这两个字段的
  条目只跳过文件校验，不判红）。若将来拿到官方许可全文，补进本目录并在
  `licenses.json` 里加上这两个字段。
- **为什么不构成衍生作品**：`io.dxd` 插件与厂商库之间是**运行期 dlopen** 的边界
  （`sdk_binding.cpp`），不链接、不包含头文件、不改一字节——我方代码与厂商库各自独立。
  GPL-3.0-or-later 覆盖的是我方代码，不外溢到厂商二进制。
- **回退**：授权到期或被撤回时，三处同改后提交——
  `.gitignore`（加回 `dva/third_party/dwdatareader-5.0.8/**/*.{dll,so,dylib}`）、
  本行、`dwdatareader-5.0.8/README.dva.md`；随后 dxd 测试因缺运行时返回 77（SKIP），
  不会假装通过。

## SQLite 的登记依据（P7-A1 / T-STORE-015）

- 版本事实源：`sqlite-3.45.0/sqlite3.h` 的 `SQLITE_VERSION "3.45.0"` 与
  `SQLITE_SOURCE_ID "2024-01-15 17:01:13 1066602b…"`。
- 许可：**public domain**。作者在 `sqlite3.h` 头部写明 dedication（"the author disclaims
  copyright…"）。**没有单独的 LICENSE 文件**，所以 `licenses.json` 的 `license_file`
  指向 `sqlite3.h`、`license_sha256_16` 就是它的哈希——同一个文件既是许可依据又是版本探针，
  两者不可能各自漂移。
- 引入方式：`third_party/sqlite.cmake`（`dva::sqlite`，STATIC），编译宏的每一条都在文件里写了理由。
- 升级流程：`sqlite-3.45.0/README.dva.md`（换文件 → 改两处 sha → 跑 `check_licenses.py`
  与 `p7.store_schema`）。
- 边界：**只有 `store` 层与它的 apps 适配器可以链接 `dva::sqlite`**；`domain`/`application`
  不许出现 `sqlite3.h`（`dependency-rules.json` 的 store 白名单 + `arch_check`）。

## nlohmann/json 的登记依据（ADR-0008）

- 版本事实源：`nlohmann-json-3.11.3/include/nlohmann/json.hpp` 内的
  `NLOHMANN_JSON_VERSION_MAJOR 3 / MINOR 11 / PATCH 3`。
- 许可原文：`nlohmann-json-3.11.3/LICENSE.MIT`（MIT），sha256 前 16 位 `86b998c792894ccb`。
- 引入方式与升级流程：`nlohmann-json-3.11.3/README.dva.md`；CMake 接口目标 `dva::nlohmann_json`
  见 `third_party/nlohmann.cmake`。
- 用途边界：**只用于 JSON 解析/发射**，且**全仓只有 `src/json/Json.cpp` 一个 TU 引入**
  （`dependency-rules.json` 的 C-25 path 级白名单 + `p0/tests/arch/selftest.py` 的正负 fixture）。
- 待验证：MSVC 19.29 与麒麟 GCC 9.3 的编译时间与 `-Werror` 兼容性（T-ENG-052 的 S0 步骤）。

## spdlog 的登记依据

- 版本事实源：`spdlog-1.17.0/include/spdlog/version.h`（`SPDLOG_VER_MAJOR 1 / MINOR 17 / PATCH 0`）。
- 许可原文：`spdlog-1.17.0/LICENSE`（MIT），sha256 前 16 位 `d678c20826e13925`。
- 引入方式与升级流程：`spdlog-1.17.0/README.dva.md`。
- 已验证：MSVC 2019 16.11 与麒麟 g++ 9.3.0 双端编译运行通过（2026-10-23），
  证据 `dva/p0/docs/status/spdlog-probe-20261023-linux.log` 与
  `log-facade-20261023-windows.log`。

## FFTW 的登记依据（T-ANA-026 / ADR-0009）

- 版本事实源：`fftw-3.3.10/configure.ac`（`define(FFTW_MAJOR_VERSION, 3.3)` / `FFTW_MINOR_VERSION, 10`）。
  上游 3.3.10 的 `api/fftw3.h` **不含版本宏**（版本只在配置期从 `configure.ac` 代入 `config.h`），
  所以探针只能落在 `configure.ac` 上——这一点与 spdlog / nlohmann 的探针位置不同，不是疏漏。
- 许可原文：`fftw-3.3.10/COPYING`（GPL-2.0 原文），sha256 前 16 位 `231f7edcc7352d77`。
- 引入方式：`fftw-3.3.10/README.dva.md`（裁剪清单 + 构建参数 + 升级流程）；
  CMake 目标 `dva::fftw` 见 `third_party/fftw.cmake`（**只编 SSE2**，理由见该文件与设计 §6.8.3 前提 3）。
- 用途边界：只服务 `engine.m2c` 的 FFT 后端切换；`M2C_FFT_DUAL=ON` 时常驻，
  `engine.configure` 会话级切换，`diagnostics.fft_backend` 记录实际后端。
- 已验证：172 例金样 × 双后端的 A/B 明细见 `dva/docs/status/P4-fftw-eval.md`（T-ANA-026）。

## ElaWidgetTools 的登记依据（P9 / DVA-DESIGN-P9-001 §2.5）

- 版本事实源：`ElaWidgetTools/ElaWidgetTools/CMakeLists.txt` 的
  `project(ElaWidgetTools VERSION 2.0.0 LANGUAGES CXX)`；锁定的**提交**是
  `b05c142a71ab28db1f5abe8a299437c1f556413c`（`Chingliu/ElaWidgetTools_RainbowCandyX`
  的 `main`；fork 的 `ElaDefVersion` 自称 2.0.2，与 CMake 的 2.0.0 不一致，
  所以版本登记写成 `2.0.0+b05c142`——**认提交，不认自称版本**）。
- 许可原文：`ElaWidgetTools/LICENSE`（MIT，版权行 `Copyright (c) 2024 Liniyous`），
  sha256 前 16 位 `f7150b3db251477b`。
- 引入方式：**git submodule**（`dva/third_party/ElaWidgetTools`），不是 vendored 拷贝。
  这是本目录里唯一的例外，理由与代价见设计 §2.5：
  上游 220 MB（其中 105 MB 是 Example 的 GIF 资源），vendored 进主仓会让每次 clone 都付这笔账；
  代价是**干净 clone 必须 `git submodule update --init`**，所以 CMake 侧有前置检查与
  `-DDVA_ELA_DIR=` 逃生口（无网/内网机器可用 U 盘拷贝的副本），不满足时**配置期报中文错误**，
  不允许落到"编译到一半找不到 ElaWindow.h"。
- 用途边界：只做表现层。`Ela*` 头**只允许**出现在 `src/ui/**` 与 `apps/**`
  （`dependency-rules.json` 的 `Ela` 前缀映射，见设计 §2.3）。
- 分发义务：动态链接，MIT 要求保留版权与许可声明 → 发布包的 `third_party/` 必须带
  `ElaWidgetTools/LICENSE`，与 Qt（LGPL）一起进第三方声明。

## 机器可读登记：licenses.json
上表是给人读的，`licenses.json` 是给 `dva/tools/check_licenses.py` 读的。两份各自演化
必然漂移，所以该脚本做**双向一致性校验**：JSON 里登记而本文没提、本文提到而 JSON 没登记、
带 LICENSE 的新目录未登记——三种情况都让 CI 失败。另核对 LICENSE 的 sha256 前 16 位与
版本探针，换许可文件或换版本都会被抓住。

负向自测见 `dva/tools/tests/test_check_licenses.py`（改校验和、删 LICENSE、版本漂移、
未登记目录、两份文档不同步，各有一条"必须失败"的用例）。

## 为什么 vendor 而不是包管理器拉取

1. 现场与 CI 都可能无外网（客户内网、信创环境），`FetchContent` 会直接失败；
2. 干净 clone 必须能构建（`T-ENG-016`），不能依赖 `D:\svn\...` 这类机器路径；
3. 版本钉死在仓库里，"我机器上能编"与"CI 能编"才是同一件事。
