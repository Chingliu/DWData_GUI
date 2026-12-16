# Dewesoft DWDataReader 运行时 5.0.8（随仓库分发）

> 2026-11-07 起本目录的 `*.dll` / `*.so` **纳入仓库**，不再是"机器本地自备"。
> 改动依据：再分发授权由项目负责人书面确认（登记口径见
> `dva/third_party/LICENSE-AUDIT.md` 的"DWDataReader 入库的依据"一节）。
> 此前这里是"被 .gitignore 忽略、不入库"——那条规则已删除。

## 这是什么

Dewesoft 官方 **DWDataReader v5.0.8**（2026-05-18 发布，dewesoft.com
developer-downloads）的两份运行时，供 `io.dxd` 插件运行期 dlopen：

| 文件 | 平台 | sha256 |
|---|---|---|
| `windows-x64/DWDataReaderLib64.dll` | Windows x64 | `9f41cea183e989c05db82990f7c954f248b1dd8d324eb71fcb18e2dfdad484c4` |
| `linux-x64/DWDataReaderLib64.so` | Linux x86-64（ELF，glibc 动态链接） | `3a28a54de56ab163de90a048beb055ac6b21d815992910b932adb4ffe141438a` |

插件要求 **>= 5.0.8**（`io.dxd/src/sdk_binding.cpp` 的版本闸），5.0.8 恰好
是最低可用版本。旧全局 API（`DWInit` / `DWOpenDataFile` / …）与新实例 API
并存，产品代码只用旧 API。

## 怎么来的

官方 zip（`DWDataReader_v5_0_8.zip`）的 `binaries/` 原样拷贝，**未做任何修改**。
同一批文件在麒麟 V10 SP1（glibc 2.31）上做过三端位级对账：
麒麟 + .so vs Windows + DLL 5.0.8 vs Windows + 旧 4.2.0.31，
`example_complex.dxd` 24,951 行逐字节一致——
证据：`测试验证结果/dxd_tdms_跨平台解析/报告.md`（及 `dxd_golden_*.txt`）。

**入库时必须保留二进制逐字节原样**：根 `.gitattributes` 的 `dva/third_party/** -text`
已经禁止行尾转换；校验方式是上表的 sha256，不是肉眼对比。

## 怎么被用上（无需手工配置）

`dva/CMakeLists.txt` 在配置期探测本目录：按平台取 `DWDataReaderLib64.dll`
或 `.so` 的**完整文件路径**存进 `DVA_DWREADER_RUNTIME`。若测试配置项
`DVA_DXD_SDK` 未显式给出，就默认用它注入各 dxd 测试的
`DVA_DXD_SDK_PATH`（ctest 不继承 shell 环境，见 `tests/CMakeLists.txt`
头部注释——P3-S5 的教训）。所以：

- 全新 clone → dxd 测试直接可跑（不用再手工放二进制）；
- 显式 `-DDVA_DXD_SDK=<别的路径>` → 用你指定的那份；
- 目录被清空或二进制缺失 → 配置期打一行 STATUS，相关测试因缺运行时
  **跳过**（返回 77），不会假失败。

## 许可

Dewesoft 专有许可，非自由软件。仓库以 GPL-3.0-or-later 发布**同时包含**
本目录的两个二进制，依据是项目负责人确认的再分发授权（见 `LICENSE-AUDIT.md`）。
它们与 `io.dxd` 插件之间是**运行期 dlopen** 的边界，不链接、不改字节，
不构成衍生作品声明。

**授权撤回时的回退**（三处同改后提交）：根 `.gitignore` 加回三条忽略规则、
`LICENSE-AUDIT.md` 的 DWDataReader 两节改回"不随开源分发"、本文件改回"机器本地"。
回退后 dxd 测试自动变成 SKIP（77），不会假装通过。
