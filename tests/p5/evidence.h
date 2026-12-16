// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 证据生成器（P5-S1-09，对应 P5 详细设计 §11.7）
//
// ## 为什么证据要由用例自己写
//
// 门禁只认"存在 `run.json` 且 `result==pass` 且 `skipped==0`"的目录（§11.7 规则 5）。
// 如果 `run.json` 由 CI 脚本事后拼，那么"用例跑了但没留证据"这件事在脚本里
// 是不可见的——脚本只知道退出码。让用例自己写，`run.json` 与断言的执行是
// **同一次运行**的产物，事后补不出来。
//
// ## 三条容易做成假绿的地方，这里都按"会红"的方向处理
//
// 1. **脏工作区**（§11.7 规则 3）：`git_dirty=true` 的运行不得作为门禁证据。
//    所以脏工作区**根本不写目录**，只打印一行原因——写出来再让门禁去拒，
//    会给"目录存在就算有证据"留下口子。
// 2. **`git_commit` 来自 CMake 宏**（配置期取值）。配置期干净、构建后改文件，
//    宏仍说"干净"——这是**假阳性**方向，危险。所以 `p5_gates.py` 在收集证据时
//    必须再核一次 `git status` 与 HEAD（S1-10 落地）。本文件只如实记录宏值。
// 3. **`skipped` 单独计数**（§11.8 纪律 1）：缺 SDK 时整层是 `not_run`，不是
//    `pass`。所以 `finish()` 里 `result` 的取值由 (failures, skipped) 共同决定。
//
// ## 为什么手写 JSON 而不用 nlohmann
//
// 宪法 C-25：只有 `src/json/Json.cpp` 可以 include nlohmann。测试直接 include
// 它就绕过了那条唯一入口。这里需要写的只是一个扁平对象加两个嵌套对象，
// 手写 + 一个转义函数足够，且不引入第二套 JSON 语义。

#pragma once

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

// CMake 在配置期注入（见 tests/CMakeLists.txt）。**没有定义就按"脏"处理**——
// 取不到事实时不能默认"干净"，那是把举证责任推给运气。
#ifndef DVA_GIT_COMMIT
#  define DVA_GIT_COMMIT "unknown"
#endif
#ifndef DVA_GIT_DIRTY
#  define DVA_GIT_DIRTY 1
#endif
#ifndef DVA_EVIDENCE_ROOT
#  define DVA_EVIDENCE_ROOT "docs/status/p5"
#endif
// 由 CMake 按 target 注入（`dva_p5_<x>` → `p5.<x>`）。**没有定义就是空串**，
// 而空串会被 `valid_test_id` 拒掉——"忘了注入"必须表现为"没有证据"，
// 不能表现为"证据写在某个默认目录里"。
#ifndef DVA_TEST_ID
#  define DVA_TEST_ID ""
#endif

namespace dva {
namespace test {

/// 一次运行的数据引用（§11.7 的 `data[]`）。
struct DataRef
{
    std::string id;
    std::string path;
    std::uint64_t size = 0;
    std::string sha256;
};

inline std::string json_escape(const std::string &in)
{
    std::string out;
    out.reserve(in.size() + 8);
    for (const char ch : in) {
        switch (ch) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (static_cast<unsigned char>(ch) < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(ch));
                out += buf;
            } else {
                out += ch;
            }
        }
    }
    return out;
}

/// 平台四元组。取值来自编译期事实（`__GNUC__` / `_MSC_VER` / 位宽），
/// 不从外部命令读——测试不该为了写证据去 fork 一个 `uname`。
inline std::string platform_os()
{
#if defined(_WIN32)
    return "Windows";
#elif defined(__linux__)
    return "Linux";
#else
    return "unknown";
#endif
}

inline std::string platform_compiler()
{
#if defined(_MSC_VER)
    return "MSVC " + std::to_string(_MSC_VER);
#elif defined(__GNUC__)
    return "GCC " + std::to_string(__GNUC__) + "." + std::to_string(__GNUC_MINOR__) + "."
            + std::to_string(__GNUC_PATCHLEVEL__);
#else
    return "unknown";
#endif
}

inline std::string platform_arch()
{
#if defined(_M_X64) || defined(__x86_64__)
    return "x64";
#elif defined(_M_ARM64) || defined(__aarch64__)
    return "arm64";
#elif defined(_M_IX86) || defined(__i386__)
    return "x86";
#else
    return "unknown";
#endif
}

/// ISO 8601 UTC（`...Z`）。§11.7 的样例写的是 `+08:00`，这里统一用 UTC：
/// 带时区偏移的本地时间需要自己算偏移，而"证据里的时间戳"唯一的要求是
/// **无歧义**，`Z` 比手算偏移更不容易错。
inline std::string iso8601_utc(std::time_t t)
{
    std::tm tm{};
#if defined(_WIN32)
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    // 缓冲区按**最坏情况**取，不是按"正常年份 4 位"取：GCC 的
    // `-Wformat-truncation` 按 `int` 全域算上界（`%04d`/`%02d` 各可达 11 字符，
    // 即符号 + 10 位数字），6 个字段 + 5 个分隔符 + 结尾 `Z` + 终止符 = 73 字节。
    // 写 32 字节时 GCC 9.3 在 `DVA_WERROR=ON` 下直接报错（MSVC 无此检查，
    // 所以本机一直没暴露），CI 于 2026-10-28 因此红过一次。
    char buf[80];
    const int n =
            std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ", tm.tm_year + 1900,
                          tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    // 上界 73 < 80，截断不该发生；真发生了宁可返回空串，让证据里的时间戳
    // **明显缺失**，也不要静默写半截时间。
    if (n < 0 || static_cast<std::size_t>(n) >= sizeof(buf)) {
        return {};
    }
    return buf;
}

/// 一次运行的证据。构造即开始计时，`finish()` 落盘。
///
/// 用法（每个用例两行，见各 `tests/p5/*_test.cpp` 的 `main`）：
/// ```cpp
/// dva::test::Evidence ev("p5.scheduler");
/// ... 跑用例 ...
/// ev.set_failures(failures);
/// ev.finish();
/// ```
class Evidence
{
public:
    explicit Evidence(std::string test_id, std::string root = DVA_EVIDENCE_ROOT,
                      bool git_dirty = (DVA_GIT_DIRTY != 0),
                      std::string git_commit = DVA_GIT_COMMIT)
        : test_id_(std::move(test_id)),
          root_(std::move(root)),
          git_dirty_(git_dirty),
          git_commit_(std::move(git_commit)),
          started_at_(std::time(nullptr)),
          t0_(std::chrono::steady_clock::now())
    {
    }

    void set_failures(int n) { failures_ = n; }
    void add_skipped(int n = 1) { skipped_ += static_cast<std::uint64_t>(n); }
    void add_assertions(int n = 1) { assertions_ += static_cast<std::uint64_t>(n); }
    void set_command(std::vector<std::string> cmd) { command_ = std::move(cmd); }
    void set_seed(std::uint64_t seed) { seed_ = seed; }
    void add_data(DataRef ref) { data_.push_back(std::move(ref)); }
    void set_sdk(std::string name, std::string version, std::string sha256)
    {
        sdk_name_ = std::move(name);
        sdk_version_ = std::move(version);
        sdk_sha256_ = std::move(sha256);
    }

    /// 落盘。返回 false 表示**没有写成**（脏工作区 / test_id 非法 / IO 失败），
    /// 原因见 `error()`。调用方不该把它当致命错误——证据缺失由门禁去判，
    /// 用例自身的通过与否由退出码表达。
    bool finish()
    {
        if (written_) {
            return ok_;
        }
        written_ = true;
        ok_ = write_impl();
        return ok_;
    }

    bool written() const { return written_; }
    bool ok() const { return ok_; }
    const std::string &error() const { return error_; }
    /// 本次证据的目录（未写成为空）。
    const std::string &dir() const { return dir_; }

    /// **关闭本进程的证据写入。子进程专用。**
    ///
    /// 用例为了验"崩溃 / 两段式打开"会 `fork` + `execv` 自己（`scenario_s2` 的
    /// `--open`/`--probe`、`dvres_store` 的 `--verify`）。子进程继承了文件级
    /// 全局 `Evidence`，退出时照样落盘——于是产出一份 `assertions:0,
    /// result:pass` 的 `run.json`。**那是谎言**：子进程只做了一次打开，一条断言
    /// 都没跑，却和真跑完全套断言的父进程长得一模一样。
    ///
    /// 这与"跳过写成 pass"是同一类，只是撒谎的是子进程。实测证据：修之前
    /// `p5.scenario_s2` 一个用例写了 3 份 run.json（1 份 70 断言 + 2 份 0 断言）。
    void disable(std::string why)
    {
        disabled_ = true;
        disabled_reason_ = std::move(why);
    }
    bool disabled() const { return disabled_; }

    ~Evidence() { (void)finish(); }

    Evidence(const Evidence &) = delete;
    Evidence &operator=(const Evidence &) = delete;

private:
    /// test_id 只允许 `[A-Za-z0-9._-]`：它是路径的一段，`..` 或 `/` 会把证据写到
    /// 目录外面去。这不是洁癖——门禁按目录名找证据，一个 `../` 就能让它找错地方。
    static bool valid_test_id(const std::string &id)
    {
        if (id.empty() || id.size() > 64) {
            return false;
        }
        for (const char ch : id) {
            const bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')
                    || (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == '-';
            if (!ok) {
                return false;
            }
        }
        return id != "." && id != "..";
    }

    std::string result_string() const
    {
        if (failures_ > 0) {
            return "fail";
        }
        if (skipped_ > 0) {
            return "not_run"; // §11.8 纪律 1：有跳过就不是 pass
        }
        return "pass";
    }

    bool write_impl()
    {
        if (disabled_) {
            // 子进程模式：不写、不静默。打印一行让"本该有的证据没了"可见，
            // 免得下次有人以为是 IO 失败。
            error_ = "disabled: " + disabled_reason_;
            std::printf("[evidence] 未写：%s\n", error_.c_str());
            return false;
        }
        if (!valid_test_id(test_id_)) {
            error_ = "invalid test_id: " + test_id_;
            std::printf("[evidence] 未写：%s\n", error_.c_str());
            return false;
        }
        if (git_dirty_) {
            // §11.7 规则 3：脏工作区的结论不可复现。**不写目录**——写了就会被
            // "目录存在即证据"的读法当成证据。
            error_ = "working tree dirty (§11.7 rule 3)";
            std::printf("[evidence] 未写：%s（clean 之后重跑才算证据）\n", error_.c_str());
            return false;
        }

        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now() - t0_)
                                     .count();

        char stamp[32];
        std::tm tm{};
        std::time_t started = started_at_;
#if defined(_WIN32)
        localtime_s(&tm, &started);
#else
        localtime_r(&started, &tm);
#endif
        std::snprintf(stamp, sizeof(stamp), "%04d%02d%02d-%02d%02d%02d", tm.tm_year + 1900,
                      tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);

        const std::filesystem::path dir =
                std::filesystem::path(root_) / test_id_ / std::string(stamp);
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (ec) {
            error_ = "create_directories failed: " + ec.message();
            std::printf("[evidence] 未写：%s\n", error_.c_str());
            return false;
        }

        std::string json;
        json += "{\n";
        json += "  \"test_id\": \"" + json_escape(test_id_) + "\",\n";
        json += "  \"started_at\": \"" + iso8601_utc(started_at_) + "\",\n";
        json += "  \"duration_ms\": " + std::to_string(elapsed) + ",\n";
        json += "  \"git_commit\": \"" + json_escape(git_commit_) + "\",\n";
        json += "  \"git_dirty\": false,\n";
        json += "  \"platform\": {\"os\": \"" + json_escape(platform_os()) + "\", \"compiler\": \""
                + json_escape(platform_compiler()) + "\", \"qt\": \"\", \"arch\": \""
                + json_escape(platform_arch()) + "\"},\n";
        json += "  \"sdk\": {\"name\": \"" + json_escape(sdk_name_) + "\", \"version\": \""
                + json_escape(sdk_version_) + "\", \"sha256\": \"" + json_escape(sdk_sha256_)
                + "\"},\n";
        json += "  \"data\": [";
        for (std::size_t i = 0; i < data_.size(); ++i) {
            if (i != 0) {
                json += ", ";
            }
            json += "{\"id\": \"" + json_escape(data_[i].id) + "\", \"path\": \""
                    + json_escape(data_[i].path) + "\", \"size\": " + std::to_string(data_[i].size)
                    + ", \"sha256\": \"" + json_escape(data_[i].sha256) + "\"}";
        }
        json += "],\n";
        json += "  \"command\": [";
        for (std::size_t i = 0; i < command_.size(); ++i) {
            if (i != 0) {
                json += ", ";
            }
            json += "\"" + json_escape(command_[i]) + "\"";
        }
        json += "],\n";
        json += "  \"seed\": " + std::to_string(seed_) + ",\n";
        json += "  \"result\": \"" + result_string() + "\",\n";
        json += "  \"assertions\": " + std::to_string(assertions_) + ",\n";
        json += "  \"skipped\": " + std::to_string(skipped_) + "\n";
        json += "}\n";

        const std::filesystem::path file = dir / "run.json";
        if (!write_file(file, json)) {
            return false;
        }
        // DVA-BTL-001 D：同一份内容再写一份 latest/run.json（覆盖式）。
        //
        // 时间戳目录是历史——docs/ROADMAP.md 有 18 处引用指向它们；latest/
        // 是"本轮门禁读的那一份"。只写 latest/ 会丢历史，只写时间戳则"本轮
        // 是哪一份"要靠扫目录才答得出来。
        //
        // latest/ 写失败不算证据失败：它是便利视图，时间戳目录才是事实源。
        const std::filesystem::path latest_dir = std::filesystem::path(root_) / test_id_ / "latest";
        std::error_code latest_ec;
        std::filesystem::create_directories(latest_dir, latest_ec);
        if (!latest_ec) {
            (void)write_file(latest_dir / "run.json", json);
        }
        dir_ = dir.string();
        return true;
    }

    /// 把一份 JSON 原样写到 file。两个落点（时间戳目录、latest/）共用它，
    /// 避免"只在一处修了写失败处理"。
    bool write_file(const std::filesystem::path &file, const std::string &json)
    {
        std::FILE *fp = std::fopen(file.string().c_str(), "wb");
        if (fp == nullptr) {
            error_ = "cannot open " + file.string();
            std::printf("[evidence] 未写：%s\n", error_.c_str());
            return false;
        }
        const std::size_t n = std::fwrite(json.data(), 1, json.size(), fp);
        std::fclose(fp);
        if (n != json.size()) {
            error_ = "short write: " + file.string();
            std::printf("[evidence] 未写：%s\n", error_.c_str());
            return false;
        }
        std::printf("[evidence] %s\n", file.string().c_str());
        return true;
    }

    std::string test_id_;
    std::string root_;
    bool git_dirty_ = true;
    std::string git_commit_;
    std::time_t started_at_ = 0;
    std::chrono::steady_clock::time_point t0_{};
    int failures_ = 0;
    std::uint64_t skipped_ = 0;
    std::uint64_t assertions_ = 0;
    std::uint64_t seed_ = 0;
    std::vector<std::string> command_;
    std::vector<DataRef> data_;
    std::string sdk_name_;
    std::string sdk_version_;
    std::string sdk_sha256_;
    bool written_ = false;
    bool ok_ = false;
    bool disabled_ = false;
    std::string disabled_reason_;
    std::string dir_;
    std::string error_;
};

} // namespace test
} // namespace dva
