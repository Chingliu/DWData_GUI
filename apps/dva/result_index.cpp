// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `ResultIndex` 的实现。

#include "result_index.h"

#include "adapters/dvres_store.h"

#include "dva/application/PathText.h"

#include <algorithm>
#include <filesystem>
#include <system_error>

namespace dva {
namespace app {

namespace {

bool has_suffix(const std::string &name, const std::string &suffix)
{
    return name.size() > suffix.size()
            && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
}

/// 文件名里的数字部分 → `ResultId`。`DvresResultStore::path_of` 的逆运算。
///
/// 解析不出来就返回 0（由调用方决定怎么处理）。**不从文件名反推 op/run**：
/// 那些事实在文件里，猜错了会造出"索引说 A、内容是 B"的条目。
application::ResultId id_from_name(const std::string &name)
{
    const std::string stem = name.substr(0, name.size() - std::string(".dvres").size());
    if (stem.empty()) {
        return 0;
    }
    for (const char c : stem) {
        if (c < '0' || c > '9') {
            return 0;
        }
    }
    try {
        const unsigned long long v = std::stoull(stem);
        if (v == 0 || v > 0xFFFFFFFFull) {
            return 0;
        }
        return static_cast<application::ResultId>(v);
    } catch (...) {
        return 0;
    }
}

} // namespace

ResultIndex::ResultIndex(std::string directory) : dir_(std::move(directory)) { }

bool ResultIndex::rebuild(std::string *err)
{
    entries_.clear();
    bad_.clear();
    last_scan_bytes_ = 0;
    if (err != nullptr) {
        err->clear();
    }
    if (dir_.empty()) {
        if (err != nullptr) {
            *err = "empty_directory";
        }
        return false;
    }

    std::error_code ec;
    std::filesystem::directory_iterator it(application::path_from_utf8(dir_), ec);
    if (ec) {
        // 目录不存在 = 还没有历史。**不是错误**（首次启动就属于这种）。
        return true;
    }

    for (const auto &entry : it) {
        std::error_code fec;
        if (!entry.is_regular_file(fec) || fec) {
            continue;
        }
        const std::string name = application::path_to_utf8(entry.path().filename());
        if (!has_suffix(name, ".dvres")) {
            continue;
        }
        const application::ResultId id = id_from_name(name);
        if (id == 0) {
            // 名字不是 `<数字>.dvres`：不是我们写的文件，如实记一笔。
            bad_.push_back(ResultIndexBadFile{ name, "invalid_id" });
            continue;
        }

        application::AnalysisResult r;
        std::string read_err;
        if (!DvresResultStore::read_file(application::path_to_utf8(entry.path()), &r, &read_err)) {
            // 坏文件**留在索引里**：它证明"这里曾经有过一次分析"，
            // 静默丢掉会让历史看起来比实际少，而少了哪一条没人知道。
            const std::string code = read_err.substr(0, read_err.find(':'));
            bad_.push_back(ResultIndexBadFile{ name, code.empty() ? read_err : code });
            continue;
        }

        ResultIndexEntry e;
        e.id = r.result_id != 0 ? r.result_id : id;
        e.op_id = r.op_id;
        e.run = r.test_run_id;
        e.channel = r.channel_id;
        e.engine_id = r.engine_id;
        e.finished_unix_ms = r.finished_unix_ms;
        e.output_count = r.outputs.size();
        std::error_code sec;
        const auto sz = std::filesystem::file_size(entry.path(), sec);
        e.bytes = sec ? 0 : static_cast<std::uint64_t>(sz);
        last_scan_bytes_ += e.bytes;
        entries_.push_back(std::move(e));
    }

    std::sort(entries_.begin(), entries_.end(),
              [](const ResultIndexEntry &a, const ResultIndexEntry &b) {
                  if (a.finished_unix_ms != b.finished_unix_ms) {
                      return a.finished_unix_ms > b.finished_unix_ms;
                  }
                  return a.id > b.id;
              });
    std::sort(bad_.begin(), bad_.end(),
              [](const ResultIndexBadFile &a, const ResultIndexBadFile &b) {
                  return a.name < b.name;
              });
    return true;
}

std::vector<ResultIndexEntry> ResultIndex::list(const ResultFilter &filter) const
{
    std::vector<ResultIndexEntry> out;
    out.reserve(entries_.size());
    for (const ResultIndexEntry &e : entries_) {
        if (!filter.op_id.empty() && e.op_id != filter.op_id) {
            continue;
        }
        if (filter.run.has_value() && e.run != *filter.run) {
            continue;
        }
        if (filter.channel.has_value() && e.channel != *filter.channel) {
            continue;
        }
        out.push_back(e);
    }
    return out;
}

} // namespace app
} // namespace dva
