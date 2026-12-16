// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// sanitizer 构建的编译期自证（T-ENG-047，AGENTS §17.2）。
// "以为开了其实没开"是最坏的假绿灯：本测试只在 -DDVA_SANITIZE=ON 时构建，
// 两层互相印证——
//   1. DVA_SANITIZE_ACTIVE：CMake 真的把 sanitizer 选项挂上了（构建系统侧事实）；
//   2. __SANITIZE_ADDRESS__：GCC/Clang 在 -fsanitize=address 下自带（编译器侧事实）。
// MSVC 没有 compiler 宏，只有第 1 层——这也是为什么 CI 的 sanitizer 构建跑在 Linux。

#include <cstdio>

#if !defined(DVA_SANITIZE_ACTIVE)
#  error "DVA_SANITIZE_ACTIVE 未定义：sanitizer 选项没有真的进编译命令"
#endif

// Clang 也定义 __GNUC__，但它不定义 __SANITIZE_ADDRESS__（用 __has_feature）。
// 只按 __GNUC__ 判断会让 Clang 构建直接 #error —— 这个坑 2026-10-24 审核时发现。
#if defined(__clang__)
#  if !__has_feature(address_sanitizer)
#    error "__has_feature(address_sanitizer) 为假：-fsanitize=address 没有真的生效"
#  endif
#elif defined(__GNUC__)
#  if !defined(__SANITIZE_ADDRESS__)
#    error "__SANITIZE_ADDRESS__ 未定义：-fsanitize=address 没有真的生效"
#  endif
#endif

int main()
{
    std::printf("sanitizer self-check OK (build system + compiler macros present)\n");
    return 0;
}
