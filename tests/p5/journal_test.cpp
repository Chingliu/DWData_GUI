// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 入队待处理清单（P5-S0-12，对应 P5 详细设计 §10.1、F-41）
//
// 两条降级路径必须各有单测：只读介质 → kUnavailable（会话失败，不降级成"能跑但会丢"）；
// 文件损坏 → kCorrupt（不当作空清单继续）。第三种"不存在"是首次启动，空清单是正确结果。
//
// DVA_MUTATION: 把 load() 里 `if (!decode(line, key))` 改成 `continue` → 损坏用例变红。

#include "dva/application/Journal.h"

#include "evidence.h"
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#ifndef DVA_TEST_TMP_DIR
#  error "DVA_TEST_TMP_DIR 未定义（由 CMake 传入构建目录）"
#endif

namespace {

using namespace dva::application;

int failures = 0;

/// §11.7 证据：`main` 返回时落 `run.json`。`DVA_TEST_ID` 由 CMake 按 target
/// 注入（`dva_p5_x` → `p5.x`），与本用例的 ctest 名是同一个字符串。
dva::test::Evidence evidence(DVA_TEST_ID);

void check(bool ok, const char *what)
{
    // 断言计数必须进证据：run.json 的 assertions 字段原先恒为 0，
    // 读者会以为"一条断言都没做"（N-03/A-1 要抓的正是这个形态）。
    evidence.add_assertions(1);
    if (!ok) {
        std::printf("[FAIL] %s\n", what);
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

std::filesystem::path tmp_root()
{
    return std::filesystem::path(DVA_TEST_TMP_DIR) / "p5_journal";
}

DiscoveryKey key_of(const std::string &path, std::uint64_t size, std::int64_t mtime)
{
    return make_discovery_key("src", path, size, mtime);
}

} // namespace

int main()
{
    std::error_code ec;
    std::filesystem::remove_all(tmp_root(), ec);

    // ---- 编码/解码：路径里的 | % 与换行必须能原样往返 ------------------------
    {
        const DiscoveryKey key = key_of("C:/data/a|b%c\nd.dxd", 12345, 1'700'000'000'000'000'000LL);
        DiscoveryKey back;
        check(FileAdmissionJournal::decode(FileAdmissionJournal::encode(key), back),
              "encode/decode 往返成功");
        check(back.canonical_path == key.canonical_path, "含 | % 换行的路径逐字符一致");
        check(back.size == key.size && back.mtime_unix_ns == key.mtime_unix_ns, "size/mtime 一致");
    }

    // ---- 正常路径：append → load → remove → load -----------------------------
    {
        FileAdmissionJournal journal((tmp_root() / "ok").string());
        check(journal.open() == JournalStatus::kOk, "open 成功");

        const DiscoveryKey a = key_of("C:/d/a.dxd", 10, 100);
        const DiscoveryKey b = key_of("C:/d/b.dxd", 20, 200);
        check(journal.append(a) && journal.append(b), "append 两条");
        check(journal.flush(), "flush 成功");

        {
            const JournalLoadResult loaded = journal.load();
            check(loaded.status == JournalStatus::kOk, "load 状态 kOk");
            check(loaded.entries.size() == 2, "load 读到 2 条");
        }

        check(journal.remove(a), "remove 一条");
        {
            const JournalLoadResult loaded = journal.load();
            check(loaded.entries.size() == 1, "remove 后只剩 1 条");
            check(loaded.entries[0].same_file_as(b), "剩下的是 b");
        }
        check(journal.remove(a), "重复 remove 幂等成功");
    }

    // ---- 降级 1：目录不可建（父路径是普通文件）→ kUnavailable ----------------
    {
        const std::filesystem::path blocker = tmp_root() / "blocked";
        std::filesystem::create_directories(tmp_root(), ec);
        {
            std::ofstream f(blocker);
            f << "not a directory\n";
        }

        FileAdmissionJournal journal((blocker / "sub").string());
        check(journal.open() == JournalStatus::kUnavailable,
              "父路径是文件 → kUnavailable（不得降级成能跑但会丢）");
    }

    // ---- 降级 2：文件损坏 → kCorrupt（不当作空清单）-------------------------
    {
        const std::filesystem::path dir = tmp_root() / "corrupt";
        std::filesystem::create_directories(dir, ec);
        FileAdmissionJournal journal(dir.string());
        {
            std::ofstream f(journal.path(), std::ios::trunc | std::ios::binary);
            f << "v1|C:/d/a.dxd|10|100\n";
            f << "v1|only-two-fields\n"; // 字段数不对
        }
        const JournalLoadResult loaded = journal.load();
        check(loaded.status == JournalStatus::kCorrupt, "损坏行 → kCorrupt");
        check(loaded.entries.empty(), "损坏时不得返回半份清单");
        check(!loaded.detail_zh.empty(), "损坏必须带可读原因");
    }

    // ---- 不存在 = 首次启动，空清单是正确结果 --------------------------------
    {
        FileAdmissionJournal journal((tmp_root() / "fresh").string());
        std::filesystem::create_directories(tmp_root() / "fresh", ec);
        const JournalLoadResult loaded = journal.load();
        check(loaded.status == JournalStatus::kOk && loaded.entries.empty(),
              "journal 不存在 → kOk + 空清单");
    }

    std::filesystem::remove_all(tmp_root(), ec);

    evidence.set_failures(failures);
    if (failures == 0) {
        std::printf("\nP5_JOURNAL_PASSED\n");
        return 0;
    }
    std::printf("\nP5_JOURNAL_FAILED: %d\n", failures);
    return 1;
}
