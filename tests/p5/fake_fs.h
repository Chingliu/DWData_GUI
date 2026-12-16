// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 测试用的内存文件系统（P5-S6，供 M1 `MonitorSession` 的注入层用例使用）
//
// ## 为什么不直接用真实临时目录
//
// 三条理由，每条都独立成立：
//
//  1. **mtime 要能精确控制**。SC-01 要求 200 份文件的 mtime 分布在 120 天内
//     （150 份在 90 天内、50 份在外），F-39 要求"复制进来但保留旧 mtime"。
//     真实文件系统上造这些 mtime 要 `utime`（Windows 上还有 FAT/UTC 差异），
//     而"mtime 差 1 秒导致断言翻转"是最难查的一类不稳定。
//  2. **目录要能被"移走再放回"**（F-01）。真实目录上这要 `rename` 两次，
//     还要处理"枚举到一半被移走"的竞态——那测的是文件系统，不是 M1。
//  3. **201 个文件要能在一个 60 s 的 `fast` 用例里跑完**。真实 I/O 上
//     201 次 `stat` + 201 次 `open/close` 在 Windows 上约 1–2 s，
//     乘以每个用例的多次扫描就超预算，然后用例被标 skip——那比没有用例更糟。
//
// ## 边界说清：这**不是**"跑过真实数据"
//
// M1 的被测性质（时间窗、七态、三步入队、journal 恢复）与字节内容无关；
// 真实 `.dxd` 的读取由 S2 的 `p5.scenario_s2` 覆盖（它真的打开 109 MB 文件）。
// 所以本头只服务 `fast` 标签的用例，**不得**用它去声称 SC-01 的数据层结论。

#pragma once

#include "dva/application/ports/DirectoryProbe.h"

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace dva {
namespace test {

/// 内存目录：键是**文件名**（不含目录前缀）。
///
/// 为什么按文件名而不是全路径：`MonitorSession` 用 `dir + "/" + name` 拼路径，
/// 而 `dir` 由用例决定。按文件名索引让"同一个文件被移进另一个目录"这类场景
/// 只需改目录名，不用同步改所有键。
struct FakeEntry
{
    std::uint64_t size = 1024;
    std::int64_t mtime_unix_ns = 0;
    bool readable = true;
};

class FakeDirectoryProbe final : public dva::application::IDirectoryProbe
{
public:
    bool exists(const std::string &dir, std::string *err) override
    {
        ++exists_calls;
        if (!present_) {
            if (err != nullptr)
                *err = "目录不存在：" + dir;
            return false;
        }
        if (!dir_readable_) {
            if (err != nullptr)
                *err = "权限拒绝：" + dir;
            return false;
        }
        return true;
    }

    std::vector<std::string> list(const std::string &dir, std::string *err) override
    {
        ++list_calls;
        if (on_list)
            on_list();
        if (!present_ || !dir_readable_) {
            if (err != nullptr)
                *err = "目录不可访问：" + dir;
            return {};
        }
        std::vector<std::string> names;
        names.reserve(files_.size());
        for (const auto &kv : files_)
            names.push_back(kv.first);
        return names;
    }

    bool stat_file(const std::string &path, dva::application::FileStat *out,
                   std::string *err) override
    {
        ++stat_calls;
        if (!present_ || !dir_readable_) {
            if (err != nullptr)
                *err = "目录不可访问";
            return false;
        }
        const std::string name = basename(path);
        const auto it = files_.find(name);
        if (it == files_.end()) {
            // "查清楚了，它不在"——不是错误（见端口头的区分）。
            if (out != nullptr)
                *out = dva::application::FileStat{};
            return true;
        }
        if (out != nullptr) {
            out->exists = true;
            out->size = it->second.size;
            out->mtime_unix_ns = it->second.mtime_unix_ns;
            out->creation_unix_ns = it->second.mtime_unix_ns;
        }
        return true;
    }

    bool try_open_read(const std::string &path, std::string *err) override
    {
        ++open_calls;
        if (!present_ || !dir_readable_) {
            if (err != nullptr)
                *err = "目录不可访问";
            return false;
        }
        const auto it = files_.find(basename(path));
        if (it == files_.end()) {
            if (err != nullptr)
                *err = "文件不存在";
            return false;
        }
        if (!it->second.readable) {
            if (err != nullptr)
                *err = "无法打开文件（被占用）";
            return false;
        }
        return true;
    }

    // ---- 造数据 ----

    void add(const std::string &name, std::uint64_t size, std::int64_t mtime_unix_ns,
             bool readable = true)
    {
        files_[name] = FakeEntry{ size, mtime_unix_ns, readable };
    }
    void remove(const std::string &name) { files_.erase(name); }
    void set_readable(const std::string &name, bool readable)
    {
        const auto it = files_.find(name);
        if (it != files_.end())
            it->second.readable = readable;
    }
    void set_present(bool present) { present_ = present; }
    void set_dir_readable(bool readable) { dir_readable_ = readable; }
    void clear() { files_.clear(); }

    std::size_t file_count() const { return files_.size(); }
    const std::map<std::string, FakeEntry> &files() const { return files_; }

    std::uint64_t list_calls = 0;
    std::uint64_t stat_calls = 0;
    std::uint64_t open_calls = 0;
    std::uint64_t exists_calls = 0;

    /// 每次 `list()` 之前调用。F-01 用它把目录"移走再放回"——
    /// 唯一能造出"枚举到一半目录没了"而又不依赖真实文件系统时序的办法。
    std::function<void()> on_list;

private:
    static std::string basename(const std::string &path)
    {
        const std::size_t pos = path.find_last_of("/\\");
        return pos == std::string::npos ? path : path.substr(pos + 1);
    }

    std::map<std::string, FakeEntry> files_;
    bool present_ = true;
    bool dir_readable_ = true;
};

} // namespace test
} // namespace dva
