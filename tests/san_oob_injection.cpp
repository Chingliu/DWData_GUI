// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 故意注入堆越界（T-ENG-047 的负向验证）。
//
// 问题不是"能不能抓越界"，而是"我们这套 sanitizer 构建到底会不会真的拦"——
// 选项写对了但链接丢了运行时、或队列里排错顺序，都会变成静默不拦。
// 本测试写入 malloc(8) 的第 9 个字节：
//   - ASan 生效 → 进程被拦截，非零退出 → ctest 的 WILL_FAIL 把它判为"预期失败"；
//   - ASan 没生效 → 程序正常返回 0 → WILL_FAIL 判红，说明 sanitizer 是假的。
// 因此本 target 只在 -DDVA_SANITIZE=ON 时构建；普通构建绝不注册它。

#include <cstdlib>

int main()
{
    char *p = static_cast<char *>(std::malloc(8));
    if (p == nullptr) {
        return 0;
    }
    p[8] = 1; // heap-buffer-overflow：ASan 在这里拦截
    std::free(p);
    return 0; // 走到这里 = sanitizer 没拦住
}
