// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 临时目录由 tests/CMakeLists.txt 用 -D 注入；没注入时退回当前目录。
#ifndef DVA_TEST_TMP_DIR
#  define DVA_TEST_TMP_DIR "."
#endif

#include "dva/platform/LogProbe.h"
#include "dva/platform/Version.h"

#include <cstdio>

namespace {
int failures = 0;

void check(bool ok, const char *what)
{
    if (!ok) {
        std::printf("[FAIL] %s\n", what);
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

// 用固定缓冲而不是 std::string：main 不该有异常逃逸路径（clang-tidy 的
// bugprone-exception-escape 会为此报错），而且这里不需要动态分配。
void tmp_path(char *out, unsigned capacity, const char *name)
{
    std::snprintf(out, capacity, "%s/%s", DVA_TEST_TMP_DIR, name);
}
} // namespace

int main()
{
    // 1) 版本号来自 CMake，不是源码字面量
    const char *v = dva::platform::version();
    check(v != nullptr && v[0] != '\0', "platform::version() 非空");
    check(dva::platform::version_major() == 0 && dva::platform::version_minor() == 1,
          "platform 版本号与 project(dva VERSION 0.1.0) 一致");
    std::printf("     version = %s\n", v);

    // 2) spdlog 在产品构建里可编译、可链接、可运行（骨架接线验收）
    // 不用 `= { }` 花括号初始化：不同 clang-format 版本对 `{}` 与 `{ }` 的偏好不一致，
    // 显式清零两端都稳定。
    char path[512];
    path[0] = '\0';
    tmp_path(path, sizeof(path), "dva_platform_smoke.log");
    std::remove(path);
    const std::size_t bytes = dva::platform::log_probe_write(path);
    check(bytes > 0, "log_probe_write 写入了内容（spdlog 在产品构建中可用）");
    std::printf("     bytes = %zu\n", bytes);

    // 3) 契约：坏输入返回 0 而不是崩溃
    check(dva::platform::log_probe_write(nullptr) == 0, "空路径返回 0");
    check(dva::platform::log_probe_write("") == 0, "空串返回 0");
    // 用"父路径是普通文件"构造必然失败。
    //
    // **不能用 `__FILE__`**：Ninja 传的是相对路径（`../tests/platform_smoke.cpp`），
    // 而 ctest 的工作目录是构建目录，换个工作目录它就不指向真实文件了。更糟的是
    // spdlog 的 `file_helper::open` 会先 `os::create_dir(dir_name(fname))` **递归建目录**
    // ——父路径不存在时它照样写成功，于是这条断言反而失败。
    // 2026-10-27 实测：ctest 下该断言红，并在构建目录里真的建出了
    // `platform_smoke.cpp/not-a-directory/dva.log` 这棵树（与上面注释里 Windows 上
    // 建出 `D:\nonexistent-dir-xyz` 是同一个坑，只是换了个触发方式）。
    //
    // 改用上面刚写成功的那份日志文件当父路径：它此刻确实是普通文件、路径由
    // `DVA_TEST_TMP_DIR` 给出，两端都是 ENOTDIR，且与工作目录无关。
    // 缓冲比 `path` 多留 32 字节：GCC 会按 `path` 的实际数组宽度算最坏情况，
    // 目标缓冲与 `path` 同宽时 `-Werror=format-truncation` 直接报错
    // （"output may be truncated writing 24 bytes into a region of size between 1 and 512"）。
    char under_file[sizeof(path) + 32];
    under_file[0] = '\0';
    (void)std::snprintf(under_file, sizeof(under_file), "%s/not-a-directory/dva.log", path);
    check(dva::platform::log_probe_write(under_file) == 0, "父路径不是目录时返回 0（不抛异常）");

    std::remove(path);
    if (failures != 0) {
        std::printf("platform smoke FAIL (%d)\n", failures);
        return 1;
    }
    std::printf("platform smoke PASS\n");
    return 0;
}
