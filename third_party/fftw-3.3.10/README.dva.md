# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Chingliu
#
# FFTW 3.3.10 的接入说明（DVA 侧）。上游项目：https://www.fftw.org/
#
# 为什么 vendor：见 `dva/third_party/LICENSE-AUDIT.md` 末尾"为什么 vendor 而不是包管理器拉取"。
# 设计依据：`dva/docs/design/P4-DETAILED-DESIGN.md` §6.8（FFT 双后端）。
#
# ## 与上游发布包的差异（只有裁剪，没有任何内容改动）
#
# 上游 `fftw-3.3.10.tar.gz` 的 sha256：见 `dva/docs/status/P4-fftw-eval.md` 的"来源"一节。
# 本目录**删掉了**以下内容（都不参与我们的构建）：
#
# | 删掉的东西 | 为什么 |
# |---|---|
# | `doc/` | 上游手册（HTML/PDF 源），3.5 MB；内容在 fftw.org 上有，且许可文本已由 `COPYING` 保留 |
# | `tests/`、`libbench2/`、`tools/` | 上游自测与基准工具；我们的数值证据是 `matlab2cpp` 的 172 例金样 |
# | `mpi/` | 我们不编 MPI 版 |
# | `configure`、`Makefile.am/in`、`bootstrap.sh`、`aclocal.m4`、`ltmain.sh`、`config.guess/sub`、`compile`、`depcomp`、`install-sh`、`missing`、`config.h.in` | autotools 链路；本目录只用上游自带的 CMake 构建（`CMakeLists.txt`）。**`fftw.pc.in` 要保留**：上游 CMakeLists 的 install 步骤会 configure_file 它，删了直接 configure 失败（2026-10-25 踩到） |
# | `CONVENTIONS`、`ChangeLog`、`INSTALL`、`NEWS`、`TODO`、`README-perfcnt.md` | 过程性文件（`fftw.pc.in` **保留**：上游 CMakeLists 的 install 步骤要读它，删了会 configure 失败） |
#
# **保留**：全部 C 源码与头文件（`api/ kernel/ dft/ rdft/ reodft/ simd-support/ genfft/ support/ threads/`）、
# `CMakeLists.txt`、`cmake.config.h.in`、`FFTW3Config*.cmake.in`、`configure.ac`（版本号的唯一事实源）、
# `m4/`、`COPYING`（GPL-2.0 原文）、`COPYRIGHT`、`AUTHORS`、`README`。
#
# ## 构建参数（两平台必须一致）
#
# 由 `dva/third_party/fftw.cmake` 统一设置，**不允许在别处再写一遍**：
#
# ```
# ENABLE_SSE/SSE2/AVX/AVX2=OFF   # 一个 SIMD 码集都不编（见下）
# ENABLE_FLOAT/LONG_DOUBLE/QUAD_PRECISION=OFF   # 只要 double
# ENABLE_THREADS=OFF    # m2c 目前没有并行路径；开了反而引入"跨机器线程数不同→结果不同"
# BUILD_SHARED_LIBS=OFF # 静态编入 engine.m2c
# BUILD_TESTS=OFF
# ```
#
# **为什么不编任何 SIMD**：设计 §6.8.3 前提 3 要求"两平台用同一套码集"。
# FFTW 的 CMake 用 `check_c_compiler_flag` 探测 `/arch:SSE2`，而 **MSVC x64 不接受这个开关**
# （2026-10-25 实测 `HAVE_SSE2 - Failed`），GCC 9.3 接受 `-msse2`。于是"两平台都编 SSE2"
# 在这套构建下做不到——硬开的结果是 Windows 出标量码、麒麟出 SSE2 码，
# 正是该前提要防的"同一输入在两平台结果不同"。
# 标量是 MSVC 与 GCC 9.3 **都能**产出的唯一共同子集；pocketfft 也不用 SIMD 内在函数，
# 所以两个后端是同一量级的对手。代价（FFTW 慢一截）记入 `P4-fftw-eval.md`。
# 若将来要开 SIMD，唯一正确的做法是在**配置期生成一个补丁文件**打到 vendored 树上，
# 不许直接改 vendored 源码——"原样复制"是许可登记里写着的承诺。
#
# ## 升级流程
#
# 1. 换上游 tarball，按上表裁剪，**一个字节都不要改**；
# 2. 更新 `dva/third_party/licenses.json` 的 `version` / `license_sha256_16` / `version_probe`；
# 3. 更新 `dva/third_party/LICENSE-AUDIT.md` 的表格与登记依据；
# 4. 更新本文件的 sha256 记录；
# 5. 重跑 172 例金样 × 双后端（`dva/tools/run_golden_ci.py`），更新 `P4-fftw-eval.md`。
#
# 第 2、3 步不做会让 `dva/tools/check_licenses.py` 红——这是故意的。
