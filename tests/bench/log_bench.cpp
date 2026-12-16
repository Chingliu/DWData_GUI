// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// LOG-DESIGN §5.2 独立基准。非默认 CTest；Release 下运行，固定 100k 样本，报告 p50/p95/p99。
// 用法：dva_log_bench [N]，默认 N=100000。

#include "dva/platform/Log.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <fstream>
#include <filesystem>
#include <string>
#include <vector>

#ifndef DVA_TEST_TMP_DIR
#  define DVA_TEST_TMP_DIR "."
#endif

namespace {
using clock_type = std::chrono::steady_clock;
using ns = std::chrono::nanoseconds;

void report(const char *name, std::vector<long long> samples)
{
    std::sort(samples.begin(), samples.end());
    const auto percentile = [&samples](double p) -> long long {
        const std::size_t i = static_cast<std::size_t>(p * static_cast<double>(samples.size() - 1));
        return samples[i];
    };
    std::printf("%s n=%zu p50=%lldns p95=%lldns p99=%lldns\n", name, samples.size(),
                percentile(0.50), percentile(0.95), percentile(0.99));
}

std::vector<long long> measure(std::size_t n, const std::function<void(std::size_t)> &fn)
{
    std::vector<long long> out;
    out.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        const auto begin = clock_type::now();
        fn(i);
        const auto end = clock_type::now();
        out.push_back(std::chrono::duration_cast<ns>(end - begin).count());
    }
    return out;
}
} // namespace

int main(int argc, char **argv)
{
    const std::size_t n =
            argc > 1 ? static_cast<std::size_t>(std::strtoull(argv[1], nullptr, 10)) : 100000u;
    if (n < 100000u) {
        std::fprintf(stderr, "sample count must be >= 100000\n");
        return 2;
    }
    const std::string root = std::string(DVA_TEST_TMP_DIR) + "/dva_log_bench";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);

    dva::log::config cfg;
    cfg.log_dir = root.c_str();
    cfg.queue_capacity = n + 1024;
    // 用 size_t 字面量起头：`1024u * 1024u * 1024u` 整个在 unsigned int 里算完再
    // 隐式加宽，clang-tidy 的 bugprone-implicit-widening-of-multiplication-result
    // 会判错（容量一大就是真溢出）。Log.h 的 config 注释里已经有同一条提醒。
    cfg.max_file_bytes = std::size_t{ 1024 } * 1024 * 1024;
    cfg.max_files = 1;
    cfg.crash_ring_capacity = 0;
    if (!dva::log::init(cfg)) {
        std::fprintf(stderr, "log init failed\n");
        return 1;
    }

    // warmup
    for (std::size_t i = 0; i < 5000; ++i) {
        dva::log::write(dva::log::level::info, "app", "bench.warmup", "warmup");
    }
    dva::log::shutdown();

    // enabled write path: call-level latency, async sink excludes disk completion.
    if (!dva::log::init(cfg)) {
        return 1;
    }
    auto enabled = measure(n, [](std::size_t) {
        dva::log::write(dva::log::level::info, "app", "bench.enabled", "fixed message");
    });
    report("enabled-write", std::move(enabled));
    dva::log::shutdown();

    // filtered path: level threshold rejects info before serialization/queue.
    if (!dva::log::init(cfg)) {
        return 1;
    }
    dva::log::set_default_level(dva::log::level::warn);
    auto filtered = measure(n, [](std::size_t) {
        dva::log::write(dva::log::level::info, "app", "bench.filtered", "fixed message");
    });
    report("filtered-info", std::move(filtered));
    dva::log::shutdown();

    // Queue-overrun path：较小队列 + N 条快速提交，报告提交 p 分位与实际丢弃计数。
    dva::log::config overflow_cfg = cfg;
    overflow_cfg.queue_capacity = 1024;
    if (!dva::log::init(overflow_cfg))
        return 1;
    auto overflow = measure(n, [](std::size_t) {
        dva::log::write(dva::log::level::info, "app", "bench.overflow", "fixed message");
    });
    report("queue-overrun-submit", std::move(overflow));
    std::printf("queue-overrun dropped=%llu submitted=%llu\n",
                static_cast<unsigned long long>(dva::log::dropped_count()),
                static_cast<unsigned long long>(dva::log::submitted_count()));
    dva::log::shutdown();

#if defined(_MSC_VER)
    const char *compiler = "MSVC";
#elif defined(__clang__)
    const char *compiler = __clang_version__;
#else
    const char *compiler = __VERSION__;
#endif
    std::string cpu = "unknown";
#if defined(DVA_OS_WINDOWS)
    const char *processor = std::getenv("PROCESSOR_IDENTIFIER");
    if (processor != nullptr)
        cpu = processor;
    const char *os = "windows";
#else
    const char *os = "linux";
    std::ifstream cpuinfo("/proc/cpuinfo");
    std::string line;
    while (std::getline(cpuinfo, line)) {
        if (line.rfind("model name", 0) == 0) {
            const std::size_t colon = line.find(':');
            if (colon != std::string::npos)
                cpu = line.substr(colon + 2);
            break;
        }
    }
#endif
    std::printf("meta commit=%s config=%s compiler=%s os=%s cpu=%s samples=%zu\n",
#ifdef DVA_BENCH_COMMIT
                DVA_BENCH_COMMIT,
#else
                "unknown",
#endif
#ifdef DVA_BENCH_BUILD_TYPE
                DVA_BENCH_BUILD_TYPE,
#else
                "unknown",
#endif
                compiler, os, cpu.c_str(), n);
    return 0;
}
