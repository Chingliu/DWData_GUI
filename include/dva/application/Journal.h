// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 入队待处理清单（P5-S0-12，对应 P5 详细设计 §10.1 / ADR-P5-P）
//
// 为什么需要它：v2.1 只靠"下一轮重新发现"，对 `kBackfill` 不成立（文件滑出时间窗
// 就再也发现不了），对 `kOnlyNew` 也不成立（重启后变成"启动前已存在"）。所以
// `kPendingAdmission` 的键必须落盘，下次启动先 `resume_pending()` 再 `mark_baseline`。
//
// 三条边界：
//   - 它只存 **L1 `DiscoveryKey`**（约 100 B/文件），不写业务库（§0.3 非目标）；
//   - 只读介质 → `kUnavailable`，会话以 `SessionStartFailed{journal_unavailable}` 失败，
//     **不得**降级成"能跑但会丢"（F-41）；
//   - 文件损坏 → `kCorrupt`，同样不是"当作空清单继续"。

#pragma once

#include "dva/application/Identity.h"

#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

namespace dva {
namespace application {

enum class JournalStatus {
    kOk = 0,
    kUnavailable = 1, // 目录不可建/不可写（只读介质、权限）
    kCorrupt = 2, // 存在无法解析的行
};

const char *to_string(JournalStatus status) noexcept;

struct JournalLoadResult
{
    JournalStatus status = JournalStatus::kOk;
    std::vector<DiscoveryKey> entries;
    std::string detail_zh;
};

/// 旁路 journal 的端口。M1 只依赖这个接口，测试用内存实现注入故障。
struct IAdmissionJournal
{
    virtual ~IAdmissionJournal() = default;

    virtual JournalStatus open() = 0;
    virtual bool append(const DiscoveryKey &key) = 0;
    virtual bool remove(const DiscoveryKey &key) = 0;
    virtual JournalLoadResult load() = 0;
    virtual bool flush() = 0;
};

/// 文件实现：`<dir>/pending_admission.journal`，一行一条记录。
///
/// 行格式（`|` 分隔，路径里的 `%`/`|`/换行做百分号转义）：
///   `v1|<escaped canonical_path>|<size>|<mtime_ns>`
/// 不用 JSON：应用层不允许 include `dva/json`（C-25 / dependency-rules.json），
/// 而这里只需要"能重读、能判损坏"。
class FileAdmissionJournal final : public IAdmissionJournal
{
public:
    explicit FileAdmissionJournal(std::string dir);

    JournalStatus open() override;
    bool append(const DiscoveryKey &key) override;
    bool remove(const DiscoveryKey &key) override;
    JournalLoadResult load() override;
    bool flush() override;

    /// 编码/解码单条记录。公开是为了让"损坏行"能被单测直接构造。
    static std::string encode(const DiscoveryKey &key);
    static bool decode(const std::string &line, DiscoveryKey &out);

    std::string path() const;

private:
    bool rewrite(const std::vector<DiscoveryKey> &entries);

    std::string dir_;
    std::ofstream out_;
    JournalStatus status_ = JournalStatus::kUnavailable;
};

} // namespace application
} // namespace dva
