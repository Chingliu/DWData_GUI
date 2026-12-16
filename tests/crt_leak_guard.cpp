// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// CRT 堆检查机制验证（T-ENG-048，AGENTS §17.2，仅 MSVC 构建）。
//
// MSVC 没有 LeakSanitizer，Windows 泄漏靠 CRT 堆 API：_CrtMemCheckpoint 快照 +
// _CrtMemDifference 差分。这个测试验证**机制本身可用**（故意的泄漏被差分看见、
// 正确释放的分配归零），给后续所有测试二进制用同一种泄漏断言打底。
// 适用范围：**仅 Debug 配置**——Release CRT 里这两个函数是空实现（见 main 开头）。
// 夜间 Valgrind（Linux）与 heob（Windows 本地）走 tools/heob_run.sh 与
// .github/workflows/nightly.yml。

#include <cstdio>
#include <cstdlib>

#if defined(_MSC_VER)
#  include <crtdbg.h>
#endif

int main()
{
    // 关键前提：CRT 堆差分**只在 Debug CRT 下有效**。Release CRT（/MD）里
    // _CrtMemCheckpoint/_CrtMemDifference 是空实现——差分永远为 0，
    // 于是"故意泄漏被捕获"这条断言在 Release 下必然失败，而"正确释放后差分为零"
    // 又必然通过：一个永远红、一个永远绿，两个都不含信息量。
    // （2026-10-24 实测：Release 下本测试红、Debug 下绿。）
    // 所以 Release 走 marker 协议显式声明跳过，不打 PASS 骗自己（T-ENG-038）。
#if defined(_MSC_VER) && !defined(_DEBUG)
    std::printf("%s\n",
                "DVA_TEST_SKIP: CRT 堆差分只在 Debug CRT 下有效（Release 的 "
                "_CrtMemCheckpoint 是空实现）；Windows 泄漏由 heob 承担"
                "（tools/heob_run.sh），见 T-ENG-048");
    return 0;
#elif defined(_MSC_VER)
    _CrtMemState before = {};
    _CrtMemState after = {};
    _CrtMemState diff = {};
    int failures = 0;

    _CrtMemCheckpoint(&before);

    // 1) 正确释放：差分必须为 0
    {
        void *p = std::malloc(64);
        if (p == nullptr) {
            std::printf("%s\n", "[FAIL] malloc returned null");
            return 1;
        }
        std::free(p);
    }
    _CrtMemCheckpoint(&after);
    if (_CrtMemDifference(&diff, &before, &after) != 0) {
        // 含中文的消息一律 "%s\n" 两段式（C4819 雷区：中文字节凑对吞转义反斜杠）。
        std::printf("%s%ld\n", "[FAIL] 正确释放后 CRT 差分非零 lUseCount=",
                    static_cast<long>(diff.lCounts[_NORMAL_BLOCK]));
        ++failures;
    } else {
        std::printf("%s\n", "[PASS] 正确释放后 CRT 差分为零");
    }

    // 2) 故意泄漏一块：差分必须看见（验证机制，不是缺陷——不修状态，进程退出）
    _CrtMemCheckpoint(&before);
    void *leaked = std::malloc(128);
    _CrtMemCheckpoint(&after);
    if (leaked != nullptr && _CrtMemDifference(&diff, &before, &after) != 0
        && diff.lCounts[_NORMAL_BLOCK] == 1) {
        std::printf("%s\n", "[PASS] 故意泄漏被 CRT 差分捕获（机制可用）");
    } else {
        std::printf("%s\n", "[FAIL] 故意泄漏未被 CRT 差分捕获——检查机制本身坏了");
        ++failures;
    }

    if (failures != 0) {
        return 1;
    }
    std::printf("crt leak guard PASS\n");
    return 0;
#else
    // 非 MSVC 平台的泄漏回归在夜间 Valgrind（ctest -T memcheck），此处无 CRT API。
    // 同样走 marker：什么都不检查却打 PASS，就是假绿灯（T-ENG-038）。
    std::printf("%s\n",
                "DVA_TEST_SKIP: 本平台无 MSVC CRT 堆 API；泄漏检查走夜间 Valgrind"
                "（.github/workflows/nightly.yml 的 ctest -T memcheck）");
    return 0;
#endif
}
