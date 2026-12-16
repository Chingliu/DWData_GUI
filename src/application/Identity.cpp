// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 身份三层（P5-S0-10，对应 P5 详细设计 §8.3.2）

#include "dva/application/Identity.h"

#include <algorithm>

namespace dva {
namespace application {

std::string DiscoveryKey::str() const
{
    // 顺序固定、分隔符固定、**不含哈希段**：GATE-P5-21 用 grep 断言这里没有
    // "hash"/"sha"/"blake" 之类的字样，也断言全仓没有第二处拼这个串。
    return "v" + std::to_string(static_cast<unsigned>(key_version)) + "|" + canonical_path + "|"
            + std::to_string(size) + "|" + std::to_string(mtime_unix_ns);
}

bool DiscoveryKey::same_file_as(const DiscoveryKey &other) const noexcept
{
    return key_version == other.key_version && canonical_path == other.canonical_path
            && size == other.size && mtime_unix_ns == other.mtime_unix_ns;
}

bool DiscoveryKey::operator==(const DiscoveryKey &other) const noexcept
{
    return same_file_as(other) && stable_source_id == other.stable_source_id;
}

std::string FileIdentity::trace_id() const
{
    if (!has_content_hash()) {
        return key.str() + "|nohash";
    }
    return key.str() + "|" + content.algo + ":" + content.value;
}

std::string canonicalize_path(const std::string &raw_path)
{
    std::string s = raw_path;
    // 分隔符统一成 '/'：Windows 上同一文件可能以 `\` 或 `/` 出现，
    // 不统一会让去重键分裂成两个（F-47 的反面）。
    std::replace(s.begin(), s.end(), '\\', '/');

    // 折叠重复分隔符与 "./" 段。不做 realpath：跟随符号链接会让"同一文件的
    // 两个链接"变成两个身份，与去重目标相反。
    //
    // 前缀必须保留：UNC 的 "//server/share" 与相对路径 "server/share" 是
    // 两个不同的位置，折叠成一个会让它们共用一个去重键。
    std::string prefix;
    std::size_t i = 0;
    if (s.size() >= 2 && s[0] == '/' && s[1] == '/') {
        prefix = "//";
        i = 2;
    } else if (!s.empty() && s[0] == '/') {
        prefix = "/";
        i = 1;
    }

    std::string body;
    body.reserve(s.size());
    while (i < s.size()) {
        if (s[i] == '/') {
            if (!body.empty() && body.back() != '/') {
                body.push_back('/');
            }
            while (i < s.size() && s[i] == '/') {
                ++i;
            }
            continue;
        }
        const std::size_t begin = i;
        while (i < s.size() && s[i] != '/') {
            ++i;
        }
        const std::string seg = s.substr(begin, i - begin);
        if (seg == ".") {
            continue;
        }
        body += seg;
        if (i < s.size()) {
            body.push_back('/');
        }
    }
    // 去掉末尾多余分隔符（根除外）
    while (body.size() > 1 && body.back() == '/') {
        body.pop_back();
    }
    if (body == "/") {
        body.clear();
    }
    return prefix + body;
}

DiscoveryKey make_discovery_key(std::string stable_source_id, std::string canonical_path,
                                std::uint64_t size, std::int64_t mtime_unix_ns)
{
    DiscoveryKey k;
    k.stable_source_id = std::move(stable_source_id);
    k.canonical_path = std::move(canonical_path);
    k.size = size;
    k.mtime_unix_ns = mtime_unix_ns;
    k.key_version = 1;
    return k;
}

} // namespace application
} // namespace dva

// ---------------------------------------------------------------- SeenSet

namespace dva {
namespace application {

AdmissionStage SeenSet::stage_of(const DiscoveryKey &key) const
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = entries_.find(key.str());
    return it == entries_.end() ? AdmissionStage::kDiscovered : it->second.stage;
}

void SeenSet::mark_baseline(const DiscoveryKey &key)
{
    std::lock_guard<std::mutex> lock(mu_);
    entries_[key.str()].stage = AdmissionStage::kBaseline;
}

void SeenSet::mark_pending_admission(const DiscoveryKey &key)
{
    std::lock_guard<std::mutex> lock(mu_);
    entries_[key.str()].stage = AdmissionStage::kPendingAdmission;
}

void SeenSet::mark_enqueued(const DiscoveryKey &key)
{
    std::lock_guard<std::mutex> lock(mu_);
    entries_[key.str()].stage = AdmissionStage::kEnqueued;
}

void SeenSet::mark_processed(const DiscoveryKey &key)
{
    std::lock_guard<std::mutex> lock(mu_);
    entries_[key.str()].stage = AdmissionStage::kProcessed;
}

void SeenSet::mark_admission_rejected(const DiscoveryKey &key, AdmissionRejectReason reason)
{
    (void)reason;
    std::lock_guard<std::mutex> lock(mu_);
    Entry &e = entries_[key.str()];
    e.stage = AdmissionStage::kRejected;
    // attempts 只在这里涨。**不在 mark_pending_admission 里涨**：那个是 M1 的
    // 入队重试（队列满），与 M2 的准入判决是两个计数器（§10.1.1 末表）。
    ++e.attempts;
}

std::uint32_t SeenSet::admission_attempts(const DiscoveryKey &key) const
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = entries_.find(key.str());
    return it == entries_.end() ? 0u : it->second.attempts;
}

void SeenSet::mark_abandoned(const DiscoveryKey &key)
{
    std::lock_guard<std::mutex> lock(mu_);
    entries_[key.str()].stage = AdmissionStage::kAbandoned;
}

std::map<AdmissionStage, std::uint64_t> SeenSet::stage_counts() const
{
    std::map<AdmissionStage, std::uint64_t> counts;
    // 七态全部列出（含恒为 0 的 `kDiscovered`）：这样"七态之和"在调用侧
    // 永远是七项相加，不会因为某个键缺席而变成六项——少一项的求和看起来
    // 照样"有值"，而 I-12 恰恰是在数"是不是每个文件都被算进去了"。
    counts[AdmissionStage::kDiscovered] = 0;
    counts[AdmissionStage::kPendingAdmission] = 0;
    counts[AdmissionStage::kEnqueued] = 0;
    counts[AdmissionStage::kRejected] = 0;
    counts[AdmissionStage::kProcessed] = 0;
    counts[AdmissionStage::kBaseline] = 0;
    counts[AdmissionStage::kAbandoned] = 0;

    std::lock_guard<std::mutex> lock(mu_);
    for (const auto &kv : entries_) {
        ++counts[kv.second.stage];
    }
    return counts;
}

std::size_t SeenSet::size() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return entries_.size();
}

bool SeenSet::contains(const DiscoveryKey &key) const
{
    std::lock_guard<std::mutex> lock(mu_);
    return entries_.find(key.str()) != entries_.end();
}

void SeenSet::clear()
{
    std::lock_guard<std::mutex> lock(mu_);
    entries_.clear();
}

} // namespace application
} // namespace dva
