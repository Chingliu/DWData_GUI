// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 用例定位插件产物的**唯一**位置（DVA-BTL-001 B 的续篇）。p9 与 p7 共用。
//
// ## 为什么不能再按 "Release/ + .dll" 拼
//
// 六个用例各写一份 `DVA_P9_PLUGIN_DIR + "/<插件>/Release/<target>.dll"`。
// 这在 MSVC（多配置生成器）上成立，在麒麟（Unix Makefiles，单配置）上**一条都不成立**：
//
//   * 产物名带 `lib` 前缀、扩展名是 `.so`：`libdva_io_dxd.so`；
//   * 没有 `Release/` 子目录（单配置生成器没有配置子目录）。
//
// 2026-11-07 首次在麒麟上 `DVA_BUILD_UI=ON` 全量跑 ctest：六条 p9 用例全部
// 因为"找不到插件"而 SKIP/FAIL——而 SKIP 的形态看起来像"环境不具备"，
// 掩盖了"路径拼错"这个真实原因。
//
// ## 现在的做法
//
// 路径由 CMake 用 `$<TARGET_FILE:dva_io_dxd>` / `$<TARGET_FILE:dva_engine_m2c>`
// 注入**完整产物路径**：扩展名、`lib` 前缀、配置子目录全由生成器决定，用例不猜。
//
// 旧的插件根宏（`DVA_P9_PLUGIN_DIR`）已删除：没人再用它，留着只会继续诱导
// 下一个人去拼 `<root>/<插件>/<cfg>/<dll>`。

#ifndef DVA_TESTS_PLUGIN_PATHS_H
#define DVA_TESTS_PLUGIN_PATHS_H

#include <fstream>
#include <string>

#ifndef DVA_P9_IO_PLUGIN_PATH
#  define DVA_P9_IO_PLUGIN_PATH ""
#endif
#ifndef DVA_P9_ENGINE_PLUGIN_PATH
#  define DVA_P9_ENGINE_PLUGIN_PATH ""
#endif

namespace dva_test {

inline bool file_exists(const std::string &path)
{
    return !path.empty() && std::ifstream(path, std::ios::binary).good();
}

/// io.dxd 插件的完整路径；不存在时返回空串（调用方据此 SKIP，不据此 FAIL）。
inline std::string io_plugin()
{
    const std::string p = DVA_P9_IO_PLUGIN_PATH;
    return file_exists(p) ? p : std::string();
}

/// engine.m2c 插件的完整路径；不存在时返回空串。
inline std::string engine_plugin()
{
    const std::string p = DVA_P9_ENGINE_PLUGIN_PATH;
    return file_exists(p) ? p : std::string();
}

/// 兼容旧调用点（`find_plugin("io.dxd", "dva_io_dxd")`）的薄包装。
///
/// `dir` 只区分两个插件；`target` 参数已无用处，保留是为了让旧调用点不必全部改签名
/// ——它不是"以后可能用得上"，而是"这次不打算顺手改六个文件的签名"。
inline std::string find_plugin(const char *dir, const char *)
{
    return std::string(dir) == "io.dxd" ? io_plugin() : engine_plugin();
}

// ---------------------------------------------------------------- 样本数据
//
// `data/dxd/my_data_zhongjian.dxd` 走 **git-lfs**。没装 `git lfs` 的机器
// （CI 的 `gcc:9.3` 容器、麒麟客机的 bundle 克隆）拿到的不是 109 MB 的样本，
// 而是一个 134 字节的指针文件：
//
//   version https://git-lfs.github.com/spec/v1
//   oid sha256:335a374f...
//   size 109086208
//
// **指针文件存在，但不是样本**。2026-11-07 CI 实测：厂商运行时入库之后，
// `io.dxd` 能加载了，于是插件去读那个指针文件，报"文件损坏或格式不识别"——
// 用例从 SKIP 变成 FAIL。那不是产品缺陷，是"样本没取回"，必须当 SKIP 处理
// （不是 PASS，也不是 FAIL）。
//
// 判据只用指针文件的固定前缀（LFS 规范规定的第一行），不按大小猜：
// 小的合法 `.dxd` 是存在的，按大小判会把它们误杀。

inline bool is_lfs_pointer(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    std::string first;
    std::getline(in, first);
    // 去掉行尾 \r：指针文件在 Windows checkout 上可能是 CRLF。
    if (!first.empty() && first.back() == '\r') {
        first.pop_back();
    }
    return first == "version https://git-lfs.github.com/spec/v1";
}

/// 找到的**可用**样本路径；候选全不存在、或都存在但是 LFS 指针时返回空串。
///
/// `note` 非空时写一句人读的原因（"是 LFS 指针，先 `git lfs pull`"），
/// 让 SKIP 的输出能直接指向补救动作，而不是只留一句"缺样本"。
inline std::string find_sample(std::string *note = nullptr)
{
    static const char *kCands[] = {
        "../data/dxd/my_data_zhongjian.dxd",
        "data/dxd/my_data_zhongjian.dxd",
        "../data/my_data_zhongjian.dxd",
        "data/my_data_zhongjian.dxd",
    };
    bool saw_pointer = false;
    for (const char *c : kCands) {
        if (!file_exists(c)) {
            continue;
        }
        if (is_lfs_pointer(c)) {
            saw_pointer = true;
            continue;
        }
        return c;
    }
    if (note != nullptr && saw_pointer) {
        *note = "样本是 git-lfs 指针文件（不是内容），先 `git lfs pull` 或 scp 真文件过去";
    }
    return {};
}

} // namespace dva_test

#endif // DVA_TESTS_PLUGIN_PATHS_H
