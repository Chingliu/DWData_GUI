// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chinglu
//
// `NativeDirectoryProbe`（M1 的真实适配器，P5-S2-02）的实测用例。
//
// ## 为什么必须有一条"同一文件 stat 两次结果一样"的断言
//
// 2026-10-28 在 `p5.scenario_s2` 上抓到一次**偶发**红：同一份代码，一次 2 条
// 失败、一次 3 条、一次 1 条。追下去发现不是用例的问题：
//
// `mtime_to_unix_us` 换算纪元用的是"两个时钟的当前值相减"这个 C++17 标准绕法
// （没有 `clock_cast`，`file_time_type` 的纪元未定义）。**每次调用都重新采样
// 那个偏移**，两次 `now()` 之间差几十纳秒，于是同一个**没被改动**的文件两次
// `stat_file` 会报出不同的 mtime。实测抖动 1 µs，单次命中率约 5%。
//
// 后果不是"精度差一点"：`FileAdmission::decide()` 用
// `cand.mtime_unix_ns != observe.mtime_unix_ns` 判断"文件还在变"。抖一次就判
// 还在写，那个文件永远等不到 `quiet_ms`，监控会话处理 0 个文件——与 AUDIT-B1
// 症状相同、原因完全不同。
//
// 修法是把那个纪元差当**平台常量**只采一次（`file_epoch_offset_ns()`）。
// 本用例把这个不变量钉死：连续 64 次 stat 必须逐次相同。
//
// ## 但"恒定"本身是错的，所以还有一条反向断言
//
// 把 mtime 写死成常数也能让上面那条通过，却会让"文件被改写"永远检测不到。
// 所以必须同时断言：**改写之后 mtime 必须变化**。
// 两条合起来才是"稳定且敏感"，任何一条单独都能被假绿。
//
// DVA_MUTATION：
//   * `mtime_to_unix_us` 里恢复成每次重采样纪元差 → "连续 stat 一致" 变红；
//   * `snap_file_epoch_offset_ns` 改回"原样返回" → ⑦ 的噪声断言变红；
//   * `snap_file_epoch_offset_ns` 改成"恒返回 0" → ⑦ 的"非零整秒差"变红；
//   * `mtime_unix_ns` 写死成常数 → "改写后 mtime 变化" 变红；
//   * `list()` 去掉 `std::sort` → "枚举顺序稳定且已排序" 变红；
//   * `stat_file` 对不存在的路径返回 false 而不是 `exists=false` → 对应断言变红。

#include "dva/application/PathText.h"
#include "dva/application/ports/DirectoryProbe.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "evidence.h"

#if defined(_WIN32)
#  include <direct.h>
#  include <windows.h>
#else
#  include <sys/stat.h>
#  include <unistd.h>
#endif

namespace {

using namespace dva::application;

int failures = 0;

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

bool ensure_dir(const std::string &path)
{
#if defined(_WIN32)
    const int rc = _mkdir(path.c_str());
#else
    const int rc = mkdir(path.c_str(), 0777);
#endif
    return rc == 0 || errno == EEXIST;
}

bool write_text(const std::string &path, const std::string &text)
{
    std::FILE *f = std::fopen(path.c_str(), "wb");
    if (f == nullptr) {
        return false;
    }
    const bool ok = text.empty() || std::fwrite(text.data(), 1, text.size(), f) == text.size();
    std::fclose(f);
    return ok;
}

void sleep_ms(int ms)
{
#if defined(_WIN32)
    Sleep(static_cast<DWORD>(ms));
#else
    usleep(static_cast<useconds_t>(ms) * 1000);
#endif
}

std::string join(const std::string &dir, const std::string &name)
{
    if (dir.empty()) {
        return name;
    }
    const char last = dir[dir.size() - 1];
    if (last == '/' || last == '\\') {
        return dir + name;
    }
    return dir + "/" + name;
}

/// 用**宽字符路径**（`std::ofstream` + `fs::path`）建文件。
///
/// 不能用 `fopen(utf8.c_str())`：那会按 ACP 解释 UTF-8 字节，落盘的名字与
/// 我们随后要查的名字不是同一个（DEV-025）。这正是被测的边界。
bool write_bytes_utf8(const std::string &utf8_path, const std::string &content)
{
    const std::filesystem::path p = path_from_utf8(utf8_path);
    if (p.empty()) {
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!out) {
        return false;
    }
    if (!content.empty()) {
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }
    return out.good();
}

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    NativeDirectoryProbe probe;
    const std::string dir = "probe_out";

    // **先清干净 ④ 要数文件的目录。** ④ 断言 `list()` 恰好返回 4 个文件，而
    // `probe_out` 是构建树里的固定路径；上一轮（或旧版本用例）留下的残留文件
    // 会让计数变成 5，于是判红。这不是假想：麒麟上复用旧构建目录时第一次跑
    // 就红在 `[FAIL] ④ 枚举到 4 个文件`，清干净后再跑就绿。
    // **测试不能依赖"构建树恰好干净"**——复用工作区的 CI runner 必然踩到。
    //
    // 只清 `listing` 而不是整个 `probe_out`：只有这个目录的文件数被断言，多删
    // 只会白白付删除开销（实测整目录删除让本用例从 ~150 ms 涨到 400+ ms）。
    {
        std::error_code ignored;
        std::filesystem::remove_all(join(dir, "listing"), ignored);
    }

    // 工作目录是构建树；不建目录就让"文件写不进去"看起来像"probe 坏了"。
    if (!ensure_dir(dir)) {
        std::printf("[SKIP] 工作目录不可用：%s\n", dir.c_str());
        evidence.add_skipped(1); // 跳过必须记账：skipped>0 → not_run，不得写成 pass
        return 77;
    }

    const std::string file = join(dir, "sample.bin");

    // ---- ① 同一文件连续 stat：mtime 与 size 必须逐次相同 -------------------
    //
    // 64 次是为了压住概率：单次抖动约 5%，64 次几乎不可能漏。
    if (!write_text(file, std::string(4096, 'A'))) {
        std::printf("[SKIP] 无法写入样本文件：%s\n", file.c_str());
        evidence.add_skipped(1); // 跳过必须记账：skipped>0 → not_run，不得写成 pass
        return 77;
    }
    {
        FileStat first;
        std::string err;
        const bool got_first = probe.stat_file(file, &first, &err);
        check(got_first, "① 能 stat 到刚写的文件");
        check(first.exists, "① exists == true");
        check(first.size == 4096, "① size == 4096");

        std::size_t jittered = 0;
        std::size_t size_changed = 0;
        for (int i = 0; i < 64; ++i) {
            FileStat st;
            std::string e;
            if (!probe.stat_file(file, &st, &e)) {
                ++jittered;
                break;
            }
            if (st.mtime_unix_ns != first.mtime_unix_ns) {
                ++jittered;
                std::printf("       jitter: %lld -> %lld\n",
                            static_cast<long long>(first.mtime_unix_ns),
                            static_cast<long long>(st.mtime_unix_ns));
                break;
            }
            if (st.size != first.size) {
                ++size_changed;
            }
        }
        check(jittered == 0,
              "① 连续 64 次 stat 的 mtime 完全一致（纪元换算不抖——抖了稳定性判定永远不过）");
        check(size_changed == 0, "① 连续 64 次 stat 的 size 完全一致");
    }

    // ---- ② 反向断言：改写之后 mtime 必须变 --------------------------------
    //
    // 没有这一条，"把 mtime 写死成常数"也能让 ① 通过。
    //
    // **等待时间不能写死成 2 ms。** 这里踩过一个真实的坑：麒麟的内核把时间戳
    // 量化到 **4 ms**（`CONFIG_HZ=250` 的粗粒度时钟），实测同一秒内连续两次写入
    // 得到完全相同的 mtime（`.656284873 → .656284873`），而下一跳正好是
    // `.660 / .664 / .668`。原实现只等 2 ms，于是"改写后 mtime 变化"在麒麟上
    // **间歇性判红**（`--repeat until-fail:40` 一次就抓到）。
    // 那不是产品缺陷，是**量化精度**；但断言也不该假设微秒粒度。
    //
    // 改成有界重试：最多 500 ms，每 5 ms 重写一次，直到 mtime 变化。
    // 判据没有放宽——mtime 若被写死成常数，重试到超时也不会变，照样红。
    {
        FileStat before;
        std::string err;
        probe.stat_file(file, &before, &err);

        FileStat after;
        std::string err2;
        bool got = false;
        bool changed = false;
        bool advanced = false;
        bool wrote = true;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (true) {
            sleep_ms(5);
            if (!write_text(file, std::string(8192, 'B'))) {
                wrote = false;
                break;
            }
            got = probe.stat_file(file, &after, &err2);
            if (got) {
                changed = after.mtime_unix_ns != before.mtime_unix_ns;
                // 单列 `advanced`：mtime 若**倒退**，changed 为真而这条为假，
                // 两条断言各有各的抓法，不是重复。
                advanced = after.mtime_unix_ns > before.mtime_unix_ns;
            }
            if (changed || std::chrono::steady_clock::now() >= deadline) {
                break;
            }
        }
        if (!wrote) {
            std::printf("[SKIP] 无法改写样本文件\n");
            evidence.add_skipped(1); // 跳过必须记账：skipped>0 → not_run，不得写成 pass
            return 77;
        }

        check(got, "② 改写后还能 stat");
        check(after.size == 8192, "② size 跟着变（8192）");
        check(changed, "② 改写后 mtime 变化（不能靠写死常数换取 ① 的稳定）");
        check(advanced, "② mtime 单调前进（不是随机值）");
    }

    // ---- ③ 不存在的路径：exists == false 且**不是错误** --------------------
    //
    // 这条区分很重要：文件被删除是**正常结果**，取不到元数据才是错误。
    // 混在一起会让 M3 把"读不到元数据"报成"文件变了"（changed_since_admission）。
    {
        FileStat st;
        std::string err;
        const bool ok = probe.stat_file(join(dir, "definitely_absent.bin"), &st, &err);
        check(ok, "③ 不存在的文件不算错误（返回 true）");
        check(!st.exists, "③ 不存在的文件 exists == false");
        check(err.empty(), "③ 不存在的文件不产生错误文本");
    }

    // ---- ④ 目录枚举：只列普通文件、顺序稳定且已排序 -------------------------
    {
        const std::string sub = join(dir, "listing");
        ensure_dir(sub);
        // 故意乱序创建：枚举顺序依赖文件系统，断言必须建立在"排序后"。
        const char *names[4] = { "c.bin", "a.bin", "d.bin", "b.bin" };
        bool made = true;
        for (const char *n : names) {
            made = made && write_text(join(sub, n), "x");
        }
        check(made, "④ 4 个样本文件已就位");

        std::string err;
        const std::vector<std::string> once = probe.list(sub, &err);
        check(once.size() == 4, "④ 枚举到 4 个文件");
        bool sorted = true;
        for (std::size_t i = 1; i < once.size(); ++i) {
            if (!(once[i - 1] < once[i])) {
                sorted = false;
            }
        }
        check(sorted, "④ 枚举结果已排序（目录顺序不保证稳定，M1 的时间窗断言依赖它）");

        std::string err2;
        const std::vector<std::string> twice = probe.list(sub, &err2);
        check(once == twice, "④ 连续两次枚举结果完全相同");
    }

    // ---- ⑤ try_open_read：存在但读不到要能答"不" --------------------------
    {
        std::string err;
        check(probe.try_open_read(file, &err), "⑤ 正常文件可读");

        std::string err2;
        check(!probe.try_open_read(join(dir, "definitely_absent.bin"), &err2),
              "⑤ 不存在的文件 try_open_read 返回 false");
        check(!err2.empty(), "⑤ 并给出原因（不是静默 false）");
    }

    // ---- ⑥ 中文目录 / 中文文件名（DEV-025 的端到端靶子） -------------------
    //
    // 这条用例存在的理由：本工程 `/utf-8` 下窄字符串是 UTF-8，而
    // `fs::path(const std::string&)` / `fopen` 按 ACP 解释。某些中文字节序列在
    // GBK 下非法 → CRT `__fastfail` → 进程 0xC0000409；合法的那些则会落到
    // **另一个名字**上。两种都不报错，所以只能用"名字逐字节相等"来判。
    //
    // 判据落在 `list()` 的**返回值**上：它必须是 UTF-8，且能原样喂回
    // `stat_file` / `try_open_read`。若 `list()` 退回 `path().string()`（ACP），
    // 第一条断言立刻红。
    {
        const std::string cn_dir = join(dir, "中文目录");
        const std::string cn_name = "耐久性试验_2025_06_09.dxd";
        const std::string cn_path = join(cn_dir, cn_name);

        check(write_bytes_utf8(cn_path, "0123456789"),
              "⑥ 中文目录 + 中文文件名可创建（宽字符路径）");

        std::string err;
        check(probe.exists(cn_dir, &err), "⑥ 中文目录 exists() 返回 true");

        std::vector<std::string> names = probe.list(cn_dir, &err);
        check(names.size() == 1, "⑥ 中文目录里枚举到 1 个文件");

        // 判据分两层，避免把"分隔符风格"混进"编码"里：
        //   ① 文件名逐字节等于写入时的 UTF-8 名字（编码对了）；
        //   ② 整条路径与写入路径指向**同一个文件**（分隔符/相对路径不影响语义）。
        // 只断言整串相等会把 `/` 与 `\` 的差异误报成编码错误。
        const bool name_is_utf8 =
                !names.empty() && path_to_utf8(path_from_utf8(names[0]).filename()) == cn_name;
        check(name_is_utf8, "⑥ list() 返回的文件名是 UTF-8（与写入时逐字节相同）");

        std::error_code eq_ec;
        check(!names.empty()
                      && std::filesystem::equivalent(path_from_utf8(names[0]),
                                                     path_from_utf8(cn_path), eq_ec)
                      && !eq_ec,
              "⑥ list() 返回的路径与写入路径指向同一个文件");

        if (name_is_utf8) {
            FileStat st;
            std::string stat_err;
            check(probe.stat_file(names[0], &st, &stat_err) && st.exists && st.size == 10,
                  "⑥ 用 list() 的返回值 stat_file：存在且 size=10");
            std::string open_err;
            check(probe.try_open_read(names[0], &open_err),
                  "⑥ 用 list() 的返回值 try_open_read 成功");
        } else {
            // 没有这条分支的话，`name_is_utf8` 一红后面几条就"跳过"了，
            // 而跳过在证据里与通过长得一样（本仓记过的第一类假绿）。
            check(false, "⑥ list() 返回的路径不是 UTF-8，后续断言无法进行");
            check(false, "⑥ （同上）stat_file 未验证");
            check(false, "⑥ （同上）try_open_read 未验证");
        }
    }

    // ---- ⑦ 纪元差必须对齐到整秒（跨进程身份稳定） -------------------------
    //
    // ①③ 只钉住"**同一进程内**连续 stat 一致"。2026-11-09 实测发现那还不够：
    // 纪元差是每个进程各采一次的，采样误差 ~1 µs 会让**同一个没改动的文件**
    // 在两个进程里得到相差 1 µs 的 mtime（`…567000` / `…566000`，磁盘真值
    // `…567100`），`DiscoveryKey` 随之分裂——"最近文件"里同一个文件变成两行。
    //
    // 判据用**纯函数**而不是再 stat 一次：跨进程行为在这里造不出来，而
    // "±300 ms 的采样噪声必须落到同一个整秒"是可直接断言的等价类。
    {
        const std::int64_t sec = 1000000000LL;
        // 用**小的**整秒差做基准，不用 Windows 的 1601→1970（11644473600 s）：
        // 那个值换成纳秒是 1.16e19，**超出 int64**（上限 9.22e18），常量本身就
        // 溢出——写测试时踩过一次。对齐函数的定义域是"实际测到的偏移"，它在
        // 本机就是 0（libstdc++ 与 MSVC 的 file_clock 都按 1970 起算）。
        const std::int64_t truth = 7LL * sec;

        check(snap_file_epoch_offset_ns(truth) == truth,
              "⑦ 精确值原样返回（对齐不引入偏移）");

        // 实测抖动 ~1 µs，这里给 300 ms：两个方向的噪声都必须被吸收。
        check(snap_file_epoch_offset_ns(truth + 300000000LL) == truth,
              "⑦ +300 ms 噪声落到同一个整秒");
        check(snap_file_epoch_offset_ns(truth - 300000000LL) == truth,
              "⑦ −300 ms 噪声落到同一个整秒");

        // 1 µs 才是真实量级，必须也稳（这条是给"改回不对齐"的变异留的红灯）。
        check(snap_file_epoch_offset_ns(truth + 1000LL) == truth,
              "⑦ +1 µs 噪声落到同一个整秒");

        // 结果必须是整秒的整数倍——这是"跨进程取到同一个值"的充分条件。
        const std::int64_t snapped = snap_file_epoch_offset_ns(truth + 123456789LL);
        check(snapped % sec == 0, "⑦ 对齐结果恒为整秒的整数倍");

        // 反向：别把"对齐"做成"恒等于 0"（本机的真实偏移就是 0，写成常数也能过
        // 上面几条）。一个偏移了 7 秒的输入必须得到 7 秒，而不是 0。
        check(snap_file_epoch_offset_ns(truth + 7 * sec) == truth + 7 * sec,
              "⑦ 非零的整秒差不会被抹成 0");
        // 再反向：别把"对齐"做成"恒等于入参"（那就是没对齐）。
        check(snap_file_epoch_offset_ns(truth + 300000000LL) != truth + 300000000LL,
              "⑦ 噪声不会被原样放行（对齐真的发生了）");
    }

    evidence.set_failures(failures);
    if (failures == 0) {
        std::printf("\nP5_DIRECTORY_PROBE_PASSED\n");
        return 0;
    }
    std::printf("\nP5_DIRECTORY_PROBE_FAILED: %d\n", failures);
    return 1;
}
