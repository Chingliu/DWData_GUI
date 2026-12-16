# platform 层

- 职责：平台能力层——日志（`dva::log`）、崩溃转储、版本/构建标识。叶子依赖：被所有层依赖，不依赖任何人。
- 公开接口：
  - `include/dva/platform/Log.h` —— 全项目唯一日志入口；spdlog 只出现在 `Log.cpp` 一个 TU。
  - `include/dva/platform/Crash.h` —— 崩溃转储安装、最后遗言、外部转储（Win）。
  - `include/dva/platform/Version.h` —— 版本号（CMake 注入）与 build id（git sha 注入）。
  - `include/dva/platform/LogProbe.h` —— 测试探针（spdlog 在产品构建里可用的证据）。
- 依赖：`dva::spdlog`（vendored，仅 Log.cpp）、dbghelp（Windows，仅 Crash.cpp）。
- 禁止：include 任何其它层的头；在崩溃路径上调用 `dva::log`（只有 Win32/fd 直接写）。
- 测试：`platform.smoke`、`platform.log`（41+ 断言：schema/脱敏/分级/丢弃计数）、
  `platform.crt_leak`（**仅 Debug 有效**：Release CRT 的 `_CrtMemCheckpoint` 是空实现，
  该配置下打 `DVA_TEST_SKIP` marker）、`platform.watchdog`（一次性转储 / 挂死检测 /
  正常退出三条路径）、`crash.drill`（故意崩溃 → dump 模块表可解析 + build id 对齐）；
  夜间 Valgrind（`ctest -T memcheck -L memcheck`）+ heob 本地。
- 已知限制：MSVC ASan 无 LeakSanitizer（用 CRT 差分 + heob 偿还）；本层 shutdown 排空
  的等待判据曾出偶发（2026-10-23 修），任何新增"等待"必须有静止判据测试。
