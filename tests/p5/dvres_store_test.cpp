// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `.dvres` 落盘结果库（P5-S2-07，对应 §8.7、§11.1.3 E2）
//
// ## E2 的四条验收，逐条对上一个断言
//
//   ① 写文件成功            → `commit()` 返回 true 且目录里出现 `1.dvres`
//   ② `kill` 后重启读回      → **另起一个进程**（本可执行文件的 `--verify` 模式）
//                              读同一个文件；不是"再造一个 store 对象"
//   ③ 字段逐个 `==`          → 27 个字段逐条比，包括输出载荷的每一个 double
//   ④ `PersistenceState == kCommitted` → 落盘后读回来的值必须是 committed
//
// ## 为什么"另起一个进程"不能省
//
// 同进程里 new 一个 store 再读，只能证明"文件格式自洽"，证明不了"没有依赖
// 内存里还活着的东西"。真正的 `kill -9` 会带走一切没落盘的缓冲，也会带走
// "上一次打开的文件句柄"。子进程是**唯一**能在单机测试里复现这件事的手段。
//
// ## 为什么错误码要按码断言
//
// 六种坏文件（坏 magic / 坏版本 / 截断 / CRC 不符 / 缺必需字段 / 不存在）
// 若都只说"读取失败"，运维在现场无法判断"是不是磁盘坏了"。稳定码是给
// 修复工具与日志检索用的，不是给人眼看的。
//
// DVA_MUTATION：
//   * 把 CRC 校验整段删掉 → "翻转一个字节 → crc_mismatch" 变红；
//   * 把 `seen_*` 必需字段检查删掉 → `incomplete_file` 用例变红；
//   * 把 `kCommitted` 写成 `kPending` → ④ 变红；
//   * 把 `rename` 改成"直接写目标文件" → 这一条只能靠代码审查，见文件头注释。

#include "adapters/dvres_store.h"

#include "dva/application/Result.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#ifdef _WIN32
#  include <direct.h>
#  include <windows.h>
#else
#  include <sys/wait.h>
#  include <unistd.h>
#endif
#include <string>
#include <vector>

#include "evidence.h"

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

// ---------------------------------------------------------------- 独立 CRC32
//
// 测试自己实现一遍，**不复用实现里的那份**：复用就变成"用实现校验实现"，
// 而 CRC 正是"文件被改过"的唯一判据，它自己必须被独立验证。

std::uint32_t crc32_ref(const std::uint8_t *data, std::size_t n)
{
    std::uint32_t c = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < n; ++i) {
        c ^= data[i];
        for (int k = 0; k < 8; ++k) {
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
    }
    return c ^ 0xFFFFFFFFu;
}

void put_u32(std::vector<std::uint8_t> &b, std::uint32_t v)
{
    for (int i = 0; i < 4; ++i) {
        b.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu));
    }
}

bool write_bytes(const std::string &path, const std::vector<std::uint8_t> &b)
{
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) {
        return false;
    }
    if (!b.empty()) {
        f.write(reinterpret_cast<const char *>(b.data()), static_cast<std::streamsize>(b.size()));
    }
    return f.good();
}

std::vector<std::uint8_t> read_bytes(const std::string &path)
{
    std::ifstream f(path, std::ios::binary);
    std::vector<std::uint8_t> b;
    if (!f) {
        return b;
    }
    f.seekg(0, std::ios::end);
    const std::streamoff n = f.tellg();
    f.seekg(0, std::ios::beg);
    b.resize(static_cast<std::size_t>(n < 0 ? 0 : n));
    if (!b.empty()) {
        f.read(reinterpret_cast<char *>(b.data()), n);
    }
    return b;
}

std::string temp_dir(const char *name)
{
    // 用当前目录下的固定子目录：ctest 的工作目录是构建目录，可写。
    // **不用环境变量**（TMPDIR 在 Win/麒麟 上名字不同），也不用 `<filesystem>`。
    return std::string("dvres_test_") + name;
}

void clean_dir(const std::string &dir)
{
    // 只删本用例自己造的文件；目录留空即可（`commit` 会复用）。
    const char *names[] = { "1.dvres", "2.dvres", "1.dvres.tmp", "bad.dvres" };
    for (const char *n : names) {
        std::remove((dir + "/" + n).c_str());
    }
}

// ---------------------------------------------------------------- 造一条完整结果

AnalysisResult make_result(ResultId id)
{
    AnalysisResult r;
    r.result_id = id;
    r.task_id = 42;
    r.request_id = 7;
    r.test_run_id = 3;
    r.channel_id = 1;
    r.batch_index = 2;
    r.batch_total = 5;
    r.input_source = "run:3/ch:1";
    r.input_fingerprint = "blake3-256:deadbeef";
    r.op_id = "fft.spectrum";
    r.op_version = "1.0.0";
    r.engine_id = "engine.m2c";
    r.engine_version = "0.1.0";
    r.app_version = "0.5.0";
    r.platform = "windows";
    r.arch = "x64";
    r.quality = QualityLevel::kDegraded;
    r.quality_note = "downgraded: 降采样 2×";
    r.terminal_state = TaskState::kSucceeded;
    r.terminal_reason = "ok";
    r.elapsed_ms = 123;
    r.plan_peak_bytes = 4096;
    r.rss_peak_bytes = 8192;
    r.started_unix_ms = 1700000000000LL;
    r.finished_unix_ms = 1700000000123LL;

    InputRange range;
    range.start = 100;
    range.count = 0;
    range.requested_span = 9900;
    range.original_count = 10000;
    range.analysed_count = 9900;
    range.policy = InputPolicy::kRejectIfExceeds;
    range.cap_samples = 65536;
    range.policy_source = "catalog";
    range.decision = "as_requested";
    r.input_ranges.push_back(range);

    OutputDesc o;
    o.output_id = "fft.spectrum#0";
    o.dims = { 8 };
    o.unit = "g";
    o.dim_labels = { "bins" };
    o.quality = QualityLevel::kTolerated;
    o.data = { 0.5, 1.5, 2.5, 3.5, 4.5, 5.5, 6.5, 7.5 };
    dva::domain::UniformTimeAxis axis;
    axis.sample_rate_hz = 25600.0;
    o.axis = dva::domain::AxisSpec::make_uniform_time(axis);
    r.outputs.push_back(o);

    Diagnostic d;
    d.code = "plan_peak_unknown";
    d.message = "按输入下界预留";
    d.truncated = false;
    d.missing = true;
    r.diagnostics.push_back(d);
    return r;
}

bool nearly_equal(double a, double b)
{
    return a == b || std::fabs(a - b) < 1e-12;
}

/// 逐字段比较（E2 ③）。**任何一个漏掉，E2 就名不副实**，所以这里列全。
void compare_fields(const AnalysisResult &a, const AnalysisResult &b, const char *tag)
{
    char buf[256];
    auto ck = [&](bool ok, const char *field) {
        std::snprintf(buf, sizeof(buf), "%s：字段 %s 相等", tag, field);
        check(ok, buf);
    };
    ck(a.result_id == b.result_id, "result_id");
    ck(a.task_id == b.task_id, "task_id");
    ck(a.request_id == b.request_id, "request_id");
    ck(a.test_run_id == b.test_run_id, "test_run_id");
    ck(a.channel_id == b.channel_id, "channel_id");
    ck(a.batch_index == b.batch_index, "batch_index");
    ck(a.batch_total == b.batch_total, "batch_total");
    ck(a.input_source == b.input_source, "input_source");
    ck(a.input_fingerprint == b.input_fingerprint, "input_fingerprint");
    ck(a.op_id == b.op_id, "op_id");
    ck(a.op_version == b.op_version, "op_version");
    ck(a.engine_id == b.engine_id, "engine_id");
    ck(a.engine_version == b.engine_version, "engine_version");
    ck(a.app_version == b.app_version, "app_version");
    ck(a.platform == b.platform, "platform");
    ck(a.arch == b.arch, "arch");
    ck(a.quality == b.quality, "quality");
    ck(a.quality_note == b.quality_note, "quality_note");
    ck(a.terminal_state == b.terminal_state, "terminal_state");
    ck(a.terminal_reason == b.terminal_reason, "terminal_reason");
    ck(a.elapsed_ms == b.elapsed_ms, "elapsed_ms");
    ck(a.plan_peak_bytes == b.plan_peak_bytes, "plan_peak_bytes");
    ck(a.rss_peak_bytes == b.rss_peak_bytes, "rss_peak_bytes");
    ck(a.started_unix_ms == b.started_unix_ms, "started_unix_ms");
    ck(a.finished_unix_ms == b.finished_unix_ms, "finished_unix_ms");

    ck(a.input_ranges.size() == b.input_ranges.size(), "input_ranges.size");
    if (a.input_ranges.size() == b.input_ranges.size() && !a.input_ranges.empty()) {
        const InputRange &x = a.input_ranges[0];
        const InputRange &y = b.input_ranges[0];
        ck(x.start == y.start && x.count == y.count && x.requested_span == y.requested_span
                   && x.original_count == y.original_count && x.analysed_count == y.analysed_count
                   && x.policy == y.policy && x.cap_samples == y.cap_samples
                   && x.policy_source == y.policy_source && x.decision == y.decision,
           "input_range[0] 全部子字段");
    }

    ck(a.outputs.size() == b.outputs.size(), "outputs.size");
    if (a.outputs.size() == b.outputs.size() && !a.outputs.empty()) {
        const OutputDesc &x = a.outputs[0];
        const OutputDesc &y = b.outputs[0];
        ck(x.output_id == y.output_id, "output.output_id");
        ck(x.dims == y.dims, "output.dims");
        ck(x.unit == y.unit, "output.unit");
        ck(x.dim_labels == y.dim_labels, "output.dim_labels");
        ck(x.quality == y.quality, "output.quality");
        ck(x.axis.kind == y.axis.kind, "output.axis.kind");
        ck(x.axis.kind == dva::domain::AxisSpec::Kind::uniform_time
                   && nearly_equal(x.axis.uniform.sample_rate_hz, y.axis.uniform.sample_rate_hz),
           "output.axis.uniform.sample_rate_hz");
        bool data_eq = x.data.size() == y.data.size();
        if (data_eq) {
            for (std::size_t i = 0; i < x.data.size(); ++i) {
                if (!nearly_equal(x.data[i], y.data[i])) {
                    data_eq = false;
                    break;
                }
            }
        }
        ck(data_eq, "output.data（逐点）");
    }

    ck(a.diagnostics.size() == b.diagnostics.size(), "diagnostics.size");
    if (a.diagnostics.size() == b.diagnostics.size() && !a.diagnostics.empty()) {
        ck(a.diagnostics[0].code == b.diagnostics[0].code
                   && a.diagnostics[0].message == b.diagnostics[0].message
                   && a.diagnostics[0].truncated == b.diagnostics[0].truncated
                   && a.diagnostics[0].missing == b.diagnostics[0].missing,
           "diagnostics[0] 全部子字段");
    }
}

/// 把 `argv[0]` 变成绝对路径。
///
/// 必须做这一步：ctest / shell 传进来的常常是 `./tests/Release/x.exe` 这种
/// 相对路径，而 `std::system` 走的是 `cmd.exe`（Windows）——它不认开头的 `./`，
/// 于是子进程**根本没起来**，返回码却是 1（看起来像"读回失败"，实际是
/// "命令找不到"）。这两件事混在一起会让 E2② 变成一个查不出原因的假红。
std::string absolute_exe(const char *argv0)
{
    std::string p = argv0;
#ifdef _WIN32
    for (char &c : p) {
        if (c == '/') {
            c = '\\';
        }
    }
    const bool absolute = (p.size() > 1 && p[1] == ':') || (p.size() > 2 && p[0] == '\\');
    if (!absolute) {
        char cwd[1024] = { 0 };
        if (_getcwd(cwd, sizeof(cwd)) != nullptr) {
            std::string base = cwd;
            if (!base.empty() && base.back() != '\\') {
                base.push_back('\\');
            }
            while (p.size() > 2 && p[0] == '.' && p[1] == '\\') {
                p.erase(0, 2);
            }
            p = base + p;
        }
    }
#else
    if (!p.empty() && p[0] != '/') {
        char cwd[1024] = { 0 };
        if (::getcwd(cwd, sizeof(cwd)) != nullptr) {
            std::string base = cwd;
            if (!base.empty() && base.back() != '/') {
                base.push_back('/');
            }
            while (p.size() > 2 && p[0] == '.' && p[1] == '/') {
                p.erase(0, 2);
            }
            p = base + p;
        }
    }
#endif
    return p;
}

/// 起一个**真正的子进程**跑 `--verify`。
///
/// 为什么不用 `std::system`：它走 `cmd.exe`，而本机的安全策略**禁止**从工具
/// 进程里拉起 `cmd.exe`——于是子进程根本没起来，`system` 却返回 1，看起来
/// 像"读回失败"。这个坑值得记下来：E2② 的判据是"另一个进程读回来了"，
/// 而"命令没找到"与"读失败"给的是同一个返回码。
///
/// `CreateProcess` / `fork+exec` 都不经过 shell，所以不受那条策略影响。
bool run_child(const std::string &exe, const std::string &path, int *exit_code)
{
#ifdef _WIN32
    std::string cmdline = "\"" + exe + "\" --verify \"" + path + "\"";
    STARTUPINFOA si;
    std::memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi;
    std::memset(&pi, 0, sizeof(pi));
    // bInheritHandles = TRUE：让子进程的 stdout 接上父进程的管道，
    // 这样 `VERIFY_FAIL` 的原因能直接出现在测试输出里。
    if (CreateProcessA(nullptr, &cmdline[0], nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)
        == 0) {
        return false;
    }
    WaitForSingleObject(pi.hProcess, 30000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    *exit_code = static_cast<int>(code);
    return true;
#else
    const pid_t pid = ::fork();
    if (pid < 0) {
        return false;
    }
    if (pid == 0) {
        ::execl(exe.c_str(), exe.c_str(), "--verify", path.c_str(), static_cast<char *>(nullptr));
        ::_exit(127); // exec 失败
    }
    int status = 0;
    if (::waitpid(pid, &status, 0) < 0) {
        return false;
    }
    *exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
    return true;
#endif
}

/// 子进程模式：只读一个文件，把关键字段打印出来。
/// 返回 0 = 读成功且 `persistence == committed`。
int verify_child(const char *path)
{
    AnalysisResult r;
    std::string err;
    if (!dva::app::DvresResultStore::read_file(path, &r, &err)) {
        std::printf("VERIFY_FAIL %s\n", err.c_str());
        return 1;
    }
    std::printf("VERIFY_OK id=%llu task=%llu op=%s quality=%s persistence=%s points=%zu\n",
                static_cast<unsigned long long>(r.result_id),
                static_cast<unsigned long long>(r.task_id), r.op_id.c_str(), to_string(r.quality),
                to_string(r.persistence), r.outputs.empty() ? 0 : r.outputs[0].data.size());
    return (r.persistence == PersistenceState::kCommitted && !r.outputs.empty()
            && r.outputs[0].data.size() == 8)
            ? 0
            : 2;
}

} // namespace

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    if (argc >= 3 && std::strcmp(argv[1], "--verify") == 0) {
        // 子进程只做 CRC 校验，一条断言都不跑；不写证据（理由同 scenario_s2）。
        evidence.disable("子进程 --verify 只做校验，不代表用例结论");
        return verify_child(argv[2]);
    }

    // ================= 独立 CRC 自检 =================
    //
    // 标准校验值：CRC32("123456789") == 0xCBF43926。测试里的 CRC 若连这个都错，
    // 后面"翻转字节必须被发现"就没有意义。
    {
        const char *s = "123456789";
        const std::uint32_t c =
                crc32_ref(reinterpret_cast<const std::uint8_t *>(s), std::strlen(s));
        check(c == 0xCBF43926u, "CRC32：标准校验值 0xCBF43926");
    }

    const std::string dir = temp_dir("roundtrip");
    clean_dir(dir);

    // ================= ① 写 + ③ 逐字段读回 + ④ kCommitted =================
    {
        dva::app::DvresResultStore store(dir);
        const AnalysisResult original = make_result(1);

        std::string err;
        const bool wrote = store.commit(original, &err);
        check(wrote, "E2①：commit 成功");
        if (!wrote) {
            std::printf("       err=%s\n", err.c_str());
        }
        check(store.size() == 1, "E2①：目录里有 1 个 .dvres");
        check(err == "ok", "E2①：err 是 ok");

        AnalysisResult back;
        const bool read = store.query(1, &back);
        check(read, "E2③：query 读回");
        check(back.persistence == PersistenceState::kCommitted,
              "E2④：PersistenceState == kCommitted");
        check(original.persistence == PersistenceState::kPending,
              "E2④：**写之前**那条结果仍是 pending（默认值不许是 committed）");
        compare_fields(original, back, "E2③");
    }

    // ================= ② 另一个进程读回（真正的"重启"） =================
    {
        // 先确认文件确实在盘上（不是靠内存里的索引）。
        const std::string path = dir + "/1.dvres";
        const std::vector<std::uint8_t> bytes = read_bytes(path);
        check(bytes.size() > 32, "E2②：文件在盘上且非空");

        const std::string exe = absolute_exe(argv[0]);
        std::printf("[INFO] 子进程：%s --verify %s\n", exe.c_str(), path.c_str());
        int rc = -1;
        const bool spawned = run_child(exe, path, &rc);
        check(spawned, "E2②：子进程能启动");
        check(spawned && rc == 0, "E2②：**另一个进程**读回成功且 persistence==committed");
        if (spawned && rc != 0) {
            std::printf("       子进程返回 %d\n", rc);
        }
    }

    // ================= 坏文件的六种错法 =================
    {
        dva::app::DvresResultStore store(dir);
        AnalysisResult out;

        // (a) 不存在
        check(!store.query(999, &out), "坏文件：不存在的 id → 失败");

        // (b) 坏 magic
        {
            std::vector<std::uint8_t> b = read_bytes(dir + "/1.dvres");
            b[0] = static_cast<std::uint8_t>(b[0] ^ 0xFFu);
            write_bytes(dir + "/bad.dvres", b);
            std::string e;
            check(!dva::app::DvresResultStore::read_file(dir + "/bad.dvres", &out, &e),
                  "坏文件：magic 被改 → 读失败");
            check(e == "bad_magic", "坏文件：错误码 bad_magic");
        }

        // (c) 翻转一个载荷字节 → CRC 不符
        {
            std::vector<std::uint8_t> b = read_bytes(dir + "/1.dvres");
            check(b.size() > 40, "坏文件：原文件足够长");
            b[b.size() - 10] = static_cast<std::uint8_t>(b[b.size() - 10] ^ 0x01u);
            write_bytes(dir + "/bad.dvres", b);
            std::string e;
            check(!dva::app::DvresResultStore::read_file(dir + "/bad.dvres", &out, &e),
                  "坏文件：翻转 1 个字节 → 读失败");
            check(e.rfind("crc_mismatch", 0) == 0, "坏文件：错误码 crc_mismatch");
        }

        // (d) 截断到 10 字节
        {
            std::vector<std::uint8_t> b(10, 0x41);
            write_bytes(dir + "/bad.dvres", b);
            std::string e;
            check(!dva::app::DvresResultStore::read_file(dir + "/bad.dvres", &out, &e),
                  "坏文件：只有 10 字节 → 读失败");
            check(e.rfind("truncated", 0) == 0, "坏文件：错误码 truncated");
        }

        // (e) 版本不符（CRC 重算，让"版本"成为唯一的问题）
        {
            std::vector<std::uint8_t> b;
            const char magic[8] = { 'D', 'V', 'R', 'E', 'S', 0, 0, 0 };
            for (char c : magic) {
                b.push_back(static_cast<std::uint8_t>(c));
            }
            put_u32(b, 99); // 未来版本
            put_u32(b, 0); // 0 个字段
            put_u32(b, crc32_ref(b.data(), b.size()));
            write_bytes(dir + "/bad.dvres", b);
            std::string e;
            check(!dva::app::DvresResultStore::read_file(dir + "/bad.dvres", &out, &e),
                  "坏文件：版本 99 → 读失败");
            check(e.rfind("bad_version", 0) == 0, "坏文件：错误码 bad_version");
        }

        // (f) 版本对、CRC 对，但一个必需字段都没有 → incomplete_file
        {
            std::vector<std::uint8_t> b;
            const char magic[8] = { 'D', 'V', 'R', 'E', 'S', 0, 0, 0 };
            for (char c : magic) {
                b.push_back(static_cast<std::uint8_t>(c));
            }
            put_u32(b, 1); // version 1
            put_u32(b, 0); // 0 个字段
            put_u32(b, crc32_ref(b.data(), b.size()));
            write_bytes(dir + "/bad.dvres", b);
            std::string e;
            check(!dva::app::DvresResultStore::read_file(dir + "/bad.dvres", &out, &e),
                  "坏文件：缺全部必需字段 → 读失败");
            check(e.rfind("incomplete_file", 0) == 0, "坏文件：错误码 incomplete_file");
        }

        std::remove((dir + "/bad.dvres").c_str());
    }

    // ================= 覆盖写 + erase =================
    {
        dva::app::DvresResultStore store(dir);
        AnalysisResult v2 = make_result(1);
        v2.op_id = "order.spectrum";
        v2.elapsed_ms = 999;
        std::string err;
        check(store.commit(v2, &err), "覆盖写：同一 id 再写一次成功");
        check(store.size() == 1, "覆盖写：仍然只有 1 个文件（不是追加）");

        AnalysisResult back;
        check(store.query(1, &back) && back.op_id == "order.spectrum",
              "覆盖写：读回的是**新**内容");
        check(back.elapsed_ms == 999, "覆盖写：数值字段也更新了");

        check(store.erase(1, &err), "erase：删除成功");
        check(store.size() == 0, "erase：目录里 0 个 .dvres");
        check(!store.query(1, &back), "erase：删掉之后查不到");
        check(!store.erase(1, &err) && err == "not_found", "erase：重复删返回 not_found");
    }

    // ================= 空 id 语义 =================
    {
        // `ResultId == 0` 恒表示"没有结果"。写它必须失败，否则会造出一个
        // 能被 `query(0)` 查到的"幽灵结果"。
        dva::app::DvresResultStore store(dir);
        AnalysisResult r = make_result(0);
        std::string err;
        const bool wrote = store.commit(r, &err);
        check(!wrote, "id=0：拒绝写入（0 恒表示没有结果）");
        if (!wrote) {
            std::printf("       err=%s\n", err.c_str());
        }
    }

    evidence.set_failures(failures);
    if (failures != 0) {
        std::printf("\n%d 条断言失败\n", failures);
        return 1;
    }
    std::printf("\n全部通过\n");
    return 0;
}
