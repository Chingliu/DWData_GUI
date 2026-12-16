# Qwt 7.5.2（vendored 源码，fork 快照）

## 这是**非官方**的 Qwt 7

必须写在最前面，因为它决定依赖风险等级：

| 项 | 值 |
|---|---|
| 上游 | `czyt1988/QWT` 的 fork，镜像为 `Chingliu/QWT` |
| 版本号 | **7.5.2** —— **fork 自有编号**，不是上游发版 |
| 固定 commit | `cab9dd980ad29642cbfcbeef772b73f9dc30c691`（`v7.5.2-12-gcab9dd9`） |
| 官方现状 | Qwt 官方稳定版仍是 **6.3.0**（`qwt.sourceforge.io`），见 `../qwt-6.3.0/` |
| tag / release | **都没有**。没有发布节奏，没有上游安全承诺 |
| 目录内容 | `src/{core,plot,plot3d}/`、`COPYING`、`COPYING-qwtplot3D` |
| 未收录 | `examples/ playground/ docs/ tests/ bindings/ tools/ src-amalgamate/ designer/` |
| 许可 | core/plot：**Qwt License 1.0**（= LGPL-2.1 + 例外）；plot3d：**zlib-like**（`COPYING-qwtplot3D`，源自 SciDAVis/qwtplot3d，另内嵌 gl2ps） |

**`COPYING` 的 sha256 前 16 位是 `d8737db330e1eeb4`，与 `qwt-6.3.0/COPYING` 完全相同**
——两个版本的许可正文逐字节一致，GPL-3.0-or-later 仍然兼容，动态链接义务不变。

**因此本目录必须固定 commit，并在 `LICENSE-AUDIT.md` 登记 fork URL 与 commit。**
把它当"官方升级"来评估会严重低估风险。

## 与 6.3.0 的结构差异（决定构建方式）

| | 6.3.0 | 7.5.2 |
|---|---|---|
| 布局 | 扁平 `src/*.cpp` | `src/core`（25 头/23 源）、`src/plot`（157 头/131 源）、`src/plot3d`（37 头/29 源） |
| 产物 | 1 个 `qwt.dll` | `qwtcore.dll` + `qwtplot.dll` + `qwtplot3d.dll` |
| 导出宏 | `QWT_DLL` / `QWT_MAKEDLL` | 三对：`QWTCORE_*` / `QWT_*` / `QWT3D_*` |
| 构建文件 | `third_party/qwt.cmake` | `third_party/qwt7.cmake` |

`src/plot/` 里有 22 个 **4 行转发垫片**（如 `qwt_series_data.h` → `#include "../core/qwt_series_data.h"`），
与 `src/core/` 同名。所以 include 路径上 `src/core` 与 `src/plot` 的先后顺序**不影响正确性**，
但 `src/`（`qwt_global.h` / `qwt_version_info.h`）必须在路径上。

## 行尾：**必须是 LF**

上游仓库里存的是 LF。本机 `core.autocrlf=true` 时直接 `git archive` 会得到 CRLF
（2026-11-24 实测：435/436 个文件变成 CRLF，`COPYING` 的 sha256 也随之变）。
`.gitattributes` 的 `dva/third_party/** -text` 只保证 **checkout 时不转换**，
不保证**入库时是原样**——所以提取时必须显式关掉转换：

```bash
git -c core.autocrlf=false archive HEAD src COPYING COPYING-qwtplot3D | tar -x -C <目标>
```

验证：`grep -rlU $'\r' qwt-7.5.2 | wc -l` 必须是 **0**。

## 编译约定（都在 `qwt7.cmake` 里，细节见该文件头）

- 三个 `*_DLL` **PUBLIC** + 三个 `*_MAKEDLL` **PRIVATE**（同 6.3.0 的理由，只是拆成三份）。
- `AUTOMOC ON`；告警全关（`/W0` 或 `-w`）。
- **`qwt_simd_argminmax_avx2.cpp` 必须单独带 AVX2**（`/arch:AVX2` 或 `-mavx2`）。
  漏了不报错，只是每次调用慢约 330 ns（上游实测）。
- plot3d 依赖 `OpenGL::GLU` + gl2ps。系统没有 gl2ps 时用内嵌 `3rdparty/gl2ps/gl2ps.c`（C 源）。
  **麒麟缺 `libglu1-mesa-dev` 时 3D 编不过**，`apt install libglu1-mesa-dev` 即可。
- 使用方（MSVC）必须带 `/utf-8`：本目录有 117 个含非 ASCII 字节的头文件，
  不加会刷 C4819，且中文注释会把后一行吃掉（症状是莫名的 `C2065`）。

## 为什么 vendored 而不是 submodule

与 `qwt-6.3.0/` 保持一致：`git clone` 之后只要装了 Qt 就能配，不需要
`git submodule update --init`（麒麟那台机器从 vboxsf 读不了、也不方便走网络）。
代价是仓库大 5.1 MB，换来的是"新克隆能直接构建"。

**没有收录预编译产物**：`.dll`/`.so` 为特定 Qt + 编译器 + 架构生成，进 git 既不可重建、
也会把 LGPL 的动态链接姿态变成"提交二进制"。

## 升级

换 `src/` → 更新本文件的固定 commit → 改 `qwt7.cmake` 的 `_dva_qwt7_ver` →
改 `licenses.json` 的 sha 与版本探针 → 跑 `tools/check_licenses.py`。
**换版本后 `tests/p6/real/` 的 22 张视觉基线必须重生成并人工复核**（见 `qwt7.cmake` 末尾）。
