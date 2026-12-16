// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// C++/CLI 桥的实机验证（T-MAT-005 的证据来源）。
//
// 这不是单元测试，是**集成验证**：它要真的让 MATLAB 代码跑起来。因此：
//   * 需要 MCR（`DVA_MCR_ROOT` 指向的运行时，或系统已安装）；
//   * 需要 `plotAnalysis.dll` 与本程序同目录（CMake 复制）；
//   * 没有 MCR 时返回 77（ctest 显示 Skipped），不伪装成通过。
//
// 成功时打印 `MCR_CALL_OK feature=<值>` —— `p4_progress.py` 的 S5 探针就找这个标记。

#include "dotnet_bridge.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#if defined(_WIN32)
#  include <windows.h>
#endif

namespace {

/// 这台机器上 MCR 运行时能不能被加载。
///
/// **为什么不用异常文本判断**：桥把捕获到的异常压成一行 `ex->Message`，而
/// `TypeInitializationException` 的外层消息只有
/// `"plotAnalysisNative.plotMethod" 的类型初始值设定项引发异常。`——
/// 真正说明缺什么的那句（`DllNotFoundException: mclmcrrt9_9.dll`）在内层，
/// 桥按设计只回传外层。而且那条消息是**本地化**的（中文 Windows / 英文 Windows
/// 文本不同），按它匹配会在英文机器上失效。
///
/// 所以直接验前置条件本身：`mclmcrrt9_9.dll` 能不能加载。DLL 搜索顺序与 CLR
/// 加载它时一致（exe 目录 → PATH），而 CMake 已把 `MCR_ROOT/runtime/win64`
/// 塞进 ctest 的 `PATH`（见 `tests/CMakeLists.txt` 的 `mcr.bridge` 段）。
bool mcr_runtime_loadable()
{
#if defined(_WIN32)
    HMODULE handle = ::LoadLibraryA("mclmcrrt9_9.dll");
    if (handle == nullptr) {
        return false;
    }
    ::FreeLibrary(handle);
    return true;
#else
    return false; // 这个 target 只在 Windows 上存在（C++/CLI）
#endif
}

/// 兜底：错误文本里出现这几个 MathWorks **固定标识**时，仍按"环境缺失"处理。
///
/// 只收 ASCII 的类名/库名（`mclmcrrt` / `MWMCR` / `MWArray` /
/// `component cache`），**不收本地化的整句**——那会在别的语言环境下失效。
bool error_mentions_runtime(const char *error)
{
    if (error == nullptr) {
        return false;
    }
    static const char *const kMarkers[] = {
        "mclmcrrt",
        "DllNotFoundException",
        "MWMCR",
        "component cache",
    };
    for (const char *marker : kMarkers) {
        if (std::strstr(error, marker) != nullptr) {
            return true;
        }
    }
    return false;
}

} // namespace

int main()
{
    // 前置条件：MCR 运行时。缺了它桥**必然**在托管初始化处抛异常，
    // 而那条异常长得像"桥坏了"。先在这里把它认出来，记 SKIP（工程基线 §11.8：
    // 环境缺失是 not_run，不是 fail）。ctest 侧 `SKIP_RETURN_CODE 77`。
    if (!mcr_runtime_loadable()) {
        std::printf("mcr.bridge: SKIP（找不到 MCR 运行时 mclmcrrt9_9.dll）\n"
                    "  修法：把 MCR 的 runtime/win64 加进 PATH，或在 CMake 里给 -DMCR_ROOT=<MCR "
                    "根目录>\n"
                    "  （当前 MCR_ROOT 见 CMakeCache；ctest 运行时会自动带上）\n");
        return 77;
    }

    const int n = 4096;
    std::vector<double> data(n);
    for (int i = 0; i < n; ++i) {
        data[i] = std::sin(2.0 * 3.14159265358979323846 * 50.0 * i / 1024.0);
    }
    const int segment = 256; // 4096/256 = 16 段
    std::vector<double> feature(64, 0.0);
    char error[512] = {};
    int count = 0;
    const int status = dva_bridge_feature_analysis(data.data(), n, 1024.0, segment, 1,
                                                   feature.data(), static_cast<int>(feature.size()),
                                                   &count, error, sizeof(error));
    if (status == DVA_BRIDGE_DISABLED) {
        std::printf("mcr.bridge: SKIP（本构建未编入 C++/CLI 桥）\n%s\n", error);
        return 77;
    }
    if (status != DVA_BRIDGE_OK) {
        // **缺 MCR ≠ 桥坏了**。这两件事对读结果的人意味着完全不同的下一步动作：
        //   * 缺 MCR / 缓存不可写 → 去配环境，代码没问题；
        //   * 桥坏了 → 查 C++/CLI 封装。
        // 压成同一个 FAIL 会让人去查一个不存在的 bug（2026-11-06 实测踩过）。
        if (error_mentions_runtime(error)) {
            std::printf("mcr.bridge: SKIP（MCR 运行时不完整或组件缓存不可用）\n%s\n", error);
            return 77;
        }
        std::printf("mcr.bridge: FAIL status=%d error=%s\n", status, error);
        return 1;
    }
    if (count != 16) {
        std::printf("mcr.bridge: FAIL 段数 %d != 16\n", count);
        return 1;
    }
    bool finite = true;
    for (int i = 0; i < count; ++i) {
        if (!std::isfinite(feature[i])) {
            finite = false;
        }
    }
    if (!finite) {
        std::printf("mcr.bridge: FAIL 输出含 NaN/Inf\n");
        return 1;
    }
    // 50 Hz 正弦的 RMS 应约为 0.707（feature_id=1 是 RMS 类特征）。
    std::printf("MCR_CALL_OK feature[0]=%.6f count=%d\n", feature[0], count);
    std::printf("mcr.bridge: PASS\n");
    return 0;
}
