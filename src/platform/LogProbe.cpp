// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
#include "dva/platform/LogProbe.h"

#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/spdlog.h>

#include <fstream>

namespace dva {
namespace platform {
std::size_t log_probe_write(const char *path) noexcept
{
    if (path == nullptr || path[0] == '\0') {
        return 0;
    }
    try {
        // 模板参数是**互斥量类型**，不是字符类型：spdlog 的
        // basic_file_sink<Mutex> 继承 base_sink<Mutex>，里面用
        // std::lock_guard<mutex_t> 上锁。写成 <char> 会在实例化时炸在
        // <mutex> 里（Mutex=char → _MyMutex.unlock() 左边不是类）。
        auto sink = std::make_shared<spdlog::sinks::basic_file_sink<std::mutex>>(path, true);
        auto logger = std::make_shared<spdlog::logger>("dva.probe", std::move(sink));
        logger->set_level(spdlog::level::info);
        logger->info("spdlog probe from dva_platform");
        logger->flush();
        // drop 接收的是 logger **名字**，不是指针；用指针会编译不过。
        // 不 drop 的话这个 logger 会留在全局注册表里，下次同名注册会抛异常。
        spdlog::drop("dva.probe");

        // 用 ifstream 而不是 std::FILE*：后者要手动 fclose，泄漏路径不好测，
        // clang-tidy 的 owning-memory 检查也会为此报警。
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        if (!in) {
            return 0;
        }
        const std::streamoff size = in.tellg();
        return size > 0 ? static_cast<std::size_t>(size) : 0;
    } catch (...) {
        // 探针失败必须能被调用方处理，而不是把异常抛过 noexcept 边界（std::terminate）。
        return 0;
    }
}
} // namespace platform
} // namespace dva
