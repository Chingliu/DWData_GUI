// spdlog 1.17.0 header-only 可用性探针：异步 + 轮转文件 + 环形缓冲（崩溃上下文）
#define SPDLOG_ACTIVE_LEVEL SPDLOG_LEVEL_TRACE
#include <spdlog/spdlog.h>
#include <spdlog/async.h>
#include <spdlog/sinks/ringbuffer_sink.h>
#include <spdlog/sinks/rotating_file_sink.h>

#include <cstdio>
#include <memory>
#include <vector>

int main() {
    std::vector<spdlog::sink_ptr> sinks;
    sinks.push_back(std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
        "probe.log", 1024 * 1024, 3));
    sinks.push_back(std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(500));

    spdlog::init_thread_pool(8192, 1);
    auto logger = std::make_shared<spdlog::async_logger>(
        "dva", sinks.begin(), sinks.end(), spdlog::thread_pool(),
        spdlog::async_overflow_policy::overrun_oldest);
    spdlog::register_logger(logger);
    logger->set_pattern(
        R"({"ts":"%Y-%m-%dT%H:%M:%S.%eZ","lvl":"%l","cat":"%n","msg":"%v"})");

    SPDLOG_LOGGER_INFO(logger, "op.finish n_in={} ms={}", 120000, 187);
    logger->flush();
    std::printf("PROBE_OK spdlog=%d.%d.%d fmt=%d\n", SPDLOG_VER_MAJOR,
                SPDLOG_VER_MINOR, SPDLOG_VER_PATCH, FMT_VERSION);
    return 0;
}
