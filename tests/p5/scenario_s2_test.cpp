// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chinglu
//
// P5-S2 场景用例：SC-02 / SC-04a / SC-05 / SC-06（S2-08 的后半）
//
// ## 为什么这四个场景必须用真文件
//
// S2-01…S2-07 的单测全部用假数据，它们证明的是"逻辑对"。而这四个场景
// 针对的缺陷全部**只在真实文件上才出现**：
//   * SC-02 的靶子是"文件还在写就被解析"——假文件不会"正在变长"；
//   * SC-04a 的靶子是"不存在的通道被当合法"——假 reader 可以随便说谎；
//   * SC-06 的靶子是"读失败不释放 reader"——假 reader 没有句柄可漏。
// 用假数据写这三条，断言会全绿而缺陷一个都没碰。
//
// ## 设计里的断言有两条在 S2 **无法**照字面实现，这里如实改写
//
// **① SC-02 断言「7 份半写入全部 rejected」不能按字面写。**
// M2 判的是"稳定 + 可读 + 格式"，它**不解析文件内容**（那是 M3 的事）。
// 一份"被截断但已经不再增长"的 `.dxd`，在 M2 眼里完全合法：稳定、可读、
// 后缀对。所以照字面写"截断文件必须被 M2 拒"只有两种结局——要么假绿
// （用假 probe 让它"不稳定"），要么写一个永远不可能成立的断言。
// 真实的两道防线是**分工**的：
//   * 文件仍在增长（size/mtime 在两次观察之间变了）→ M2 `kUnstable`，
//     一个字节都不读 → 这是断言 ① 的真身；
//   * 文件已经静止但内容不全 → M2 放行，**M3 必须失败且不产出 ParsedRun**
//     （F-52/F-53）→ 这是断言 ① 的兜底。
// 本文件两条都测，并在断言文案里写明是哪一条。
//
// ## DEV-012：`.dxd` 截断会让 SDK 段错误——边界是**实测**的，不是猜的
//
// 早先这里写过"崩溃取决于截断点落在数据区哪一块"。那是**猜的**，而且错。
// 用子进程逐点二分之后得到的事实是：
//
//   切掉 ≤ 2288 字节  → exit 0，open 成功
//   切掉 ≥ 2304 字节  → 段错误
//   4096 / 1 MiB / 1 MiB±1 / 40 MiB / 100 MB → 全部段错误
//   12 KB 的"不崩"是假象：那份文件是**纯填充、没有 `MULTI_STREAM_FILE` 头**，
//     在头部解析就被干净拒了，与数据区无关
//
// 再量一层（2026-10-28 精确到字节，用 `tools/dxd_layout_probe.py --sweep`）：
// 本样本最后 2298 字节全是 0（`trailing_zero_run`），最后一个非零字节在
// 109083909（0x6807D05）。逐点实测：
//
//   缺 1 … 2292   → 正常打开
//   缺 2293       → 段错误（rc=0xC0000005），此时最后非零字节之后只剩 5 个零字节
//   缺 ≥ 2293     → 一律段错误（最远测到 40 MiB）
//
// 所以准确的规则是**「最后一个非零字节之后至少留 6 个字节」**，不是「不能丢真实
// 字节」：丢最后一个真实字节（缺 2299）当然崩，但**早 6 个字节就已经崩了**。
// 那 6 个字节在本文件里恰好是 0，于是「把填充切到只剩 5 个」同样崩。
//
// 这 6 是不是格式常量（例如读取器要读一个 6 字节尾记录）**没有验证**——只有
// 一个样本，分不清「固定 6 字节」和「与填充长度相关」。因此测试**不写死**
// 2292/2293，而是用 `padding` 算出远离边界的点；边界本身由
// `dxd_layout_probe.py --sweep` 复核，不进 ctest（它要真把 SDK 跑崩）。
//
// **2026-10-28 更正**：本段原写「崩 ⟺ 丢掉哪怕一个真实字节」并称「108 MB 的文件
// 切掉 2299 字节能正常打开」——**两处都错**，缺 2293 就已经崩了。原结论是从
// 「缺 2292 ok / 缺 2294 崩」两点推的，把 6 字节尾随要求误当成了填充的偶然。
//
// `io.open` 与 `io.probe` 崩得一模一样（`--open` 模式实测），所以问题在
// `DWOpenDataFile` 内部，M3 与 M2 同样暴露。
//
// 「能不能先校验完整性再打开」的答案是**不能当判据**——理由不是"搜不到字段"
// （那是弱证据）。容器**有**段表（`___INDEX` @0x86，记录表从 0x1FE 起、步长 46，
// 每段带 offset+length，空段用 `0xFFFF…` 哨兵），但**没有任何字段声明"这个文件
// 该多长"**：全文件搜文件大小 / 单通道样本数 / 采样率 / 数据区长度，**全部 0 命中**。
// 用段表推下界得 109083884，比 SDK 的崩溃阈值 109083915 **低 31 字节**；把判据
// 收紧到"最后一个非零字节必须在"（109083910）仍低 **5 字节**。而盲区
// （缺 2293…2298）恰好落在 `___PAGES`——文件最后 4096 字节——的写入范围内，
// 也就是**最现实的半写形态**。详见 DEV-012 与 `tools/dxd_layout_probe.py`。
//
// **2026-10-28 已偿还（两段式打开）**：`PluginTestDataReader` 在进程内调 SDK 之前
// 先派一次性子进程 `dva_dxd_rehearsal.exe` 跑同一段 `io.probe`，只看退出码。
// 本文件的 SC-02① 因此从「常红回归门」变成「真实断言」：截断文件必须被判
// `can_open=false` 且**宿主进程不死**。绿是能红的——`DVA_DXD_REHEARSAL=0`
// 关掉守卫后这两条立刻变红、测试进程本身段错误（rc=139）。
//
// **② SC-04a 断言「Rejected(UnsupportedAxis)」在 S2 没有这个码。**
// `submit_code` 里没有 `unsupported_axis`，M5 的八步校验也不问"这个算子的
// 输出轴与输入轴是否相容"——那需要算子声明轴需求，属 T-APP-026 / S4。
// 所以照字面写要么编一个不存在的码，要么把一个必然 `ok` 的提交说成 `Rejected`。
// 能真正钉住的是那句话的**后半句**："不得返回成功但全 0"：
//   * 异步通道（转速）的轴一路保到结果里，**没有被悄悄换成 `uniform_time`**；
//   * 而"换成 `uniform_time(fs=0)`"这个具体的错法**确实会被拒**（`axis_kind`）。
// 两条合起来等价于"不可能出现一个轴是假的、数值是 0 的成功结果"。
//
// ## SC-04a 的通道号：设计写的是 **SDK 原生索引**，不是 `ChannelId`
//
// 设计说"①请求 channel=3（不存在）；②请求 channel=4（转速）"——那是 SDK 的
// 原生索引（0/1/2/4，**没有 3**）。DVA 的 `domain::Channel::id` 是**稠密**的
// 枚举下标 0..3，转速是 **3**。两者混用会让"读转速"读到通道 3（不存在）
// 或读到别人。本文件一律用 `ChannelId`，并在文案里标出对应的原生索引。
//
// DVA_MUTATION：
//   * `FileAdmission::decide()` 里把"size/mtime 变了"那条 `return kUnstable` 删掉
//     → SC-02「增长中的文件不得被准入」变红；
//   * `IngestionService` 在 `read.partial` 时 `valid = true` → SC-02 的截断文件
//     会产出 ParsedRun，兜底断言变红；
//   * `decide_input_range` 把 `cap_samples == 0` 当无穷大且不写 `no_declared_cap`
//     → SC-05② 的"未声明上限必须留痕"变红；
//   * 把 `kRejectIfExceeds` 改成"截断继续" → SC-05① 变红；
//   * `make_discovery_key` 去掉 size/mtime 段 → SC-06① 的"换文件必须换身份"变红。

#include "adapters/reader.h"

#include "dva/application/AnalysisService.h"
#include "dva/application/ExecutionBackend.h"
#include "dva/application/InMemoryIdSource.h"
#include "dva/application/FileAdmission.h"
#include "dva/application/Identity.h"
#include "dva/application/IngestionService.h"
#include "dva/application/ResultAssembler.h"
#include "dva/application/RunRepository.h"
#include "dva/application/Scheduler.h"
#include "dva/application/TaskManager.h"
#include "dva/application/ports/Clock.h"
#include "dva/application/ports/DiagnosticsSink.h"
#include "dva/application/ports/DirectoryProbe.h"
#include "dva/application/ports/EngineFacade.h"
#include "dva/application/ports/OpCatalog.h"
#include "dva/application/ports/ReaderFactory.h"
#include "dva/application/ports/ResultStore.h"
#include "dva/bridge/PluginHost.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "evidence.h"

#if defined(_WIN32)
#  include <direct.h>
#  include <windows.h>
#else
#  include <sys/stat.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

namespace {

using namespace dva::application;
using dva::application::reader_lifecycle_counters;
using dva::application::ReaderLifecycleCounters;
namespace domain = dva::domain;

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

constexpr int kSkip = 77;

// ------------------------------------------------------------ 子进程退出码
//
// "崩溃"与"干净地拒了"必须能从退出码上分开，否则"截断文件不得让进程崩溃"
// 这条断言会被一次正常的 `can_open = false` 蒙混过去。
//
//   kChildOpened    干净跑完，open 成功
//   kChildRejected  干净跑完，但 probe/open 明确拒了（不是崩溃）
//   kChildEnv       环境问题（插件加载失败 / 没有 io.dxd）
//   其它任何值      异常终止（Windows 段错误是 0xC0000005，Linux 是 128+11）
constexpr int kChildOpened = 0;
constexpr int kChildRejected = 3;
constexpr int kChildEnv = 2;

/// `true` 表示子进程**异常终止**。`kChildSpawnFail(-1)` 与环境失败都不算——
/// 它们说明"这次测量无效"，必须单独报，不能混进崩溃计数。
bool child_crashed(int rc)
{
    return rc != kChildOpened && rc != kChildRejected && rc != kChildEnv && rc != -1;
}

const char *child_exit_text(int rc)
{
    switch (rc) {
    case kChildOpened:
        return "ok";
    case kChildRejected:
        return "干净拒绝";
    case kChildEnv:
        return "环境失败";
    case -1:
        return "启动失败";
    default:
        return "异常终止";
    }
}

// ---------------------------------------------------------------- 文件助手
//
// 只用 stdio + 一个 mkdir 包装：这个文件要能在麒麟 GCC 9.3 上编，
// 而 `std::filesystem` 在本项目里是"可选"而不是"必选"（见 dvres_store.cpp）。

bool ensure_dir(const std::string &path)
{
    if (path.empty()) {
        return false;
    }
#if defined(_WIN32)
    const int rc = _mkdir(path.c_str());
#else
    const int rc = mkdir(path.c_str(), 0777);
#endif
    return rc == 0 || errno == EEXIST;
}

/// 逐段建目录。`_mkdir`/`mkdir` **不建父目录**，而 ctest 给的工作目录
/// （`build/tests/scenario_out/sc02`）通常整条都不存在。
bool ensure_dirs(const std::string &path)
{
    if (path.empty()) {
        return false;
    }
    for (std::size_t i = 0; i < path.size(); ++i) {
        if (path[i] != '/' && path[i] != '\\') {
            continue;
        }
        if (i == 0) {
            continue; // 根 "/"
        }
        if (i == 2 && path[1] == ':') {
            continue; // 盘符 "D:/"
        }
        if (!ensure_dir(path.substr(0, i))) {
            return false;
        }
    }
    return ensure_dir(path);
}

/// 从 `src` 复制前 `bytes` 字节到 `dst`。`bytes == 0` 时造一个 0 字节文件。
bool copy_prefix(const std::string &src, const std::string &dst, std::uint64_t bytes)
{
    std::FILE *in = std::fopen(src.c_str(), "rb");
    if (in == nullptr) {
        return false;
    }
    std::FILE *out = std::fopen(dst.c_str(), "wb");
    if (out == nullptr) {
        std::fclose(in);
        return false;
    }
    std::vector<char> buf(1u << 20);
    std::uint64_t left = bytes;
    bool ok = true;
    while (left > 0) {
        const std::size_t want =
                static_cast<std::size_t>(std::min<std::uint64_t>(left, buf.size()));
        const std::size_t got = std::fread(buf.data(), 1, want, in);
        if (got == 0) {
            ok = false;
            break;
        }
        if (std::fwrite(buf.data(), 1, got, out) != got) {
            ok = false;
            break;
        }
        left -= got;
    }
    std::fclose(in);
    std::fclose(out);
    return ok && left == 0;
}

bool write_bytes(const std::string &dst, const void *data, std::size_t n)
{
    std::FILE *f = std::fopen(dst.c_str(), "wb");
    if (f == nullptr) {
        return false;
    }
    const bool ok = (n == 0) || (std::fwrite(data, 1, n, f) == n);
    std::fclose(f);
    return ok;
}

/// 追加 `n` 个字节（模拟"写入方还在往文件里写"）。
bool append_bytes(const std::string &path, std::size_t n)
{
    std::FILE *f = std::fopen(path.c_str(), "ab");
    if (f == nullptr) {
        return false;
    }
    std::vector<char> pad(n, 'X');
    const bool ok = std::fwrite(pad.data(), 1, n, f) == n;
    std::fclose(f);
    return ok;
}

/// 数一数文件**尾部**连续多少个 0 字节。
///
/// 这不是为了"猜格式"，是为了把 SC-02 的一条实测边界变成可复算的量：
/// `.dxd` 结尾有一段零填充（本样本 2298 字节），切掉它不丢任何真实字节，
/// 所以**不崩**；切进真实字节就崩。把"填充长度"量出来，`size - padding`
/// 就是那条边界的精确位置——不需要谁去记一个魔数。
///
/// `window` 是回看的窗口；填充比窗口还长时返回窗口长度（此时调用方应把
/// 结果当作"至少这么长"，断言里只要求"不崩"，不要求"是精确边界"）。
std::uint64_t trailing_zero_run(const std::string &path, std::uint64_t window)
{
    std::FILE *f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) {
        return 0;
    }
    if (std::fseek(f, 0, SEEK_END) != 0) {
        std::fclose(f);
        return 0;
    }
    const long size = std::ftell(f);
    if (size <= 0) {
        std::fclose(f);
        return 0;
    }
    const std::uint64_t n = static_cast<std::uint64_t>(size);
    const std::uint64_t back = std::min<std::uint64_t>(n, window);
    if (std::fseek(f, static_cast<long>(n - back), SEEK_SET) != 0) {
        std::fclose(f);
        return 0;
    }
    std::vector<char> buf(static_cast<std::size_t>(back));
    const std::size_t got = std::fread(buf.data(), 1, buf.size(), f);
    std::fclose(f);
    std::uint64_t run = 0;
    for (std::size_t i = got; i > 0; --i) {
        if (buf[i - 1] != 0) {
            break;
        }
        ++run;
    }
    return run;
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

// ---------------------------------------------------------------- 目录
//
// SC-02 / SC-06 的判定必须基于**真实** stat：M2 的稳定性比较的是"两次观察
// 之间 size/mtime 有没有变"，用假 probe 就等于自己写了个自己会通过的判据。

// ---------------------------------------------------------------- 目录（算子）

/// 按需给出算子条目。S2 没有真实的 `ops/catalog.json` 适配器（那是 S4 的活），
/// 所以这里显式构造条目，并让 `max_samples` 由用例指定——SC-05 的全部断言
/// 都建立在"上限到底是 0 还是 2000000"上，不能靠默认值碰运气。
class ScriptedCatalog final : public IOpCatalog
{
public:
    struct Item
    {
        std::uint64_t max_samples = 0;
        std::uint32_t output_count = 1;
    };
    std::map<std::string, Item> items;
    bool loaded_flag = true;

    std::optional<CatalogEntry> find(const std::string &op_id) const override
    {
        const auto it = items.find(op_id);
        if (it == items.end()) {
            return std::nullopt;
        }
        CatalogEntry e;
        e.spec.op_id = op_id;
        e.spec.output_count = it->second.output_count;
        e.caps.max_samples = it->second.max_samples;
        e.caps.source = "catalog";
        e.algorithm_version = "1.0.0";
        return e;
    }
    bool has_backend(const std::string &op_id) const override
    {
        return items.find(op_id) != items.end();
    }
    bool loaded() const override { return loaded_flag; }
};

class NoopRunner final : public ITaskRunner
{
public:
    RunnerOutcome run(const ExecutionTask &) override { return RunnerOutcome{}; }
};

/// M3 的失败必须**可解释**：`message_zh` 为空等于"静默丢弃"。
bool has_explanation(const IngestFailure &f)
{
    return !f.message_zh.empty();
}

// ------------------------------------------------------- 子进程（崩溃隔离）
//
// "截断文件会不会把进程干掉"只能这样测：崩了的话，父进程就没机会断言了。
// 用子进程 + 退出码，把"崩了"变成一个可断言的观测值，而不是让整个用例消失。

std::string absolute_exe(const char *argv0)
{
    std::string p = argv0;
    const bool abs = (!p.empty() && (p[0] == '/' || p[0] == '\\')) || (p.size() > 1 && p[1] == ':');
    if (abs) {
        return p;
    }
    char cwd[4096] = { 0 };
#if defined(_WIN32)
    if (_getcwd(cwd, sizeof(cwd)) == nullptr) {
        return p;
    }
#else
    if (getcwd(cwd, sizeof(cwd)) == nullptr) {
        return p;
    }
#endif
    return std::string(cwd) + "/" + p;
}

/// 返回子进程退出码；`-1` 表示**没能启动**（与"启动了但失败"必须分开）。
int run_child(const std::string &exe, const std::vector<std::string> &args)
{
#if defined(_WIN32)
    std::string cmd = "\"" + exe + "\"";
    for (const std::string &a : args) {
        cmd += " \"" + a + "\"";
    }
    std::vector<char> buf(cmd.begin(), cmd.end());
    buf.push_back('\0');

    STARTUPINFOA si;
    std::memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi;
    std::memset(&pi, 0, sizeof(pi));
    if (CreateProcessA(nullptr, buf.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)
        == 0) {
        return -1;
    }
    WaitForSingleObject(pi.hProcess, 60000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(code);
#else
    const pid_t pid = fork();
    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        std::vector<char *> av;
        av.push_back(const_cast<char *>(exe.c_str()));
        for (const std::string &a : args) {
            av.push_back(const_cast<char *>(a.c_str()));
        }
        av.push_back(nullptr);
        execv(exe.c_str(), av.data());
        _exit(127);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    return WEXITSTATUS(status);
#endif
}

} // namespace

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    // `--open <插件> <文件>`：**跳过 probe**，直接 open → channels → close。
    //
    // 为什么需要这个模式：`io.probe` 内部是"open + close"两步。若崩在 close，
    // 那么 M3 走 `io.open` 的路径其实是安全的，规避方案就与"崩在 open"完全不同。
    // 不把这两步分开测，就只能猜。
    if (argc >= 4 && std::strcmp(argv[1], "--open") == 0) {
        // 子进程不写证据：它只做一次打开，一条断言都不跑。照常落盘会产出一份
        // `assertions:0, result:pass` 的 run.json，与父进程那份真假难辨。
        evidence.disable("子进程 --open 只做一次打开，不代表用例结论");
        dva::bridge::plugin_host h;
        const dva::bridge::load_result l = h.load(argv[2]);
        if (!l.ok) {
            std::printf("child: load failed\n");
            return kChildEnv;
        }
        std::string err;
        auto f = dva::app::PluginReaderFactory::from_host(h, &err);
        if (f == nullptr) {
            return kChildEnv;
        }
        auto r = f->create(argv[3]);
        domain::SourceRef src;
        src.path = argv[3];
        std::printf("child: opening (no probe)\n");
        domain::OpenOptions o;
        const domain::OpenResult op = r->open(src, o);
        std::printf("child: open ok=%d channels=%zu error=%s\n", op.ok ? 1 : 0,
                    op.run.channels.size(), op.error.c_str());
        if (!op.ok || op.run.channels.empty()) {
            r->close();
            return kChildRejected;
        }
        {
            std::vector<double> buf(4096, 0.0);
            domain::SampleBuffer sb;
            sb.data = buf.data();
            sb.capacity = buf.size();
            const domain::ReadResult rr = r->read_samples(0, 0, buf.size(), &sb);
            std::printf("child: read ok=%d count=%zu error=%s\n", rr.ok ? 1 : 0, sb.count,
                        rr.error.c_str());
        }
        std::printf("child: closing\n");
        r->close();
        std::printf("child: done\n");
        return kChildOpened;
    }

    // ---- 子进程模式：把"截断文件交给 SDK"隔离出去 ----
    //
    // `--probe <插件> <文件>`：加载插件 → probe → open → channels → 读 1M 点。
    // 每一步前打一行标记，崩在哪一步一目了然；退出码 0 = 全程没崩。
    if (argc >= 4 && std::strcmp(argv[1], "--probe") == 0) {
        // 同上：探针子进程的产物是**退出码**，不是证据。
        evidence.disable("子进程 --probe 只做探针，不代表用例结论");
        const std::string plugin = argv[2];
        const std::string file = argv[3];
        dva::bridge::plugin_host h;
        const dva::bridge::load_result l = h.load(plugin);
        if (!l.ok) {
            std::printf("child: load failed %s\n", l.error.c_str());
            return kChildEnv;
        }
        std::string err;
        auto f = dva::app::PluginReaderFactory::from_host(h, &err);
        if (f == nullptr) {
            std::printf("child: no io.dxd %s\n", err.c_str());
            return kChildEnv;
        }
        auto r = f->create(file);
        domain::SourceRef src;
        src.path = file;
        std::printf("child: probing\n");
        const domain::ReaderProbe pr = r->probe(src, &err);
        std::printf("child: probe can_open=%d format=%s sdk=%s reason=%s\n", pr.can_open ? 1 : 0,
                    pr.format.c_str(), pr.sdk_version.c_str(), pr.reason.c_str());
        if (!pr.can_open) {
            return kChildRejected; // 干净地拒了，没崩
        }
        std::printf("child: opening\n");
        domain::OpenOptions o;
        const domain::OpenResult op = r->open(src, o);
        std::printf("child: open ok=%d channels=%zu error=%s\n", op.ok ? 1 : 0,
                    op.run.channels.size(), op.error.c_str());
        if (!op.ok || op.run.channels.empty()) {
            r->close();
            return kChildRejected;
        }
        std::printf("child: reading channel 0 (block=%s)\n",
                    std::getenv("DVA_PROBE_BLOCK") ? std::getenv("DVA_PROBE_BLOCK") : "1M");
        const char *blk_env = std::getenv("DVA_PROBE_BLOCK");
        const std::size_t block =
                blk_env != nullptr ? static_cast<std::size_t>(std::atol(blk_env)) : (1u << 20);
        std::vector<double> buf(block, 0.0);
        domain::SampleBuffer sb;
        sb.data = buf.data();
        sb.capacity = buf.size();
        std::uint64_t off = 0;
        std::size_t total = 0;
        for (int i = 0; i < 64; ++i) {
            const domain::ReadResult rr = r->read_samples(0, off, block, &sb);
            std::printf("child: block %d ok=%d partial=%d count=%zu error=%s\n", i, rr.ok ? 1 : 0,
                        rr.partial ? 1 : 0, sb.count, rr.error.c_str());
            if (!rr.ok || sb.count == 0) {
                break;
            }
            total += sb.count;
            off += sb.count;
        }
        std::printf("child: read total=%zu\n", total);
        r->close();
        std::printf("child: done\n");
        return kChildOpened;
    }

    if (argc < 4) {
        std::printf("用法：%s <io.dxd 插件路径> <样本.dxd 路径> <工作目录>\n", argv[0]);
        evidence.add_skipped(1); // 跳过必须记账：skipped>0 → not_run，不得写成 pass
        return 2;
    }
    const std::string self = absolute_exe(argv[0]);
    const std::string plugin_path = argv[1];
    const std::string sample_path = argv[2];
    const std::string work_dir = argv[3];

    const ReaderLifecycleCounters &counters = reader_lifecycle_counters();
    const std::uint64_t opened0 = counters.opened.load();
    const std::uint64_t closed0 = counters.closed.load();

    dva::bridge::plugin_host host;
    const dva::bridge::load_result lr = host.load(plugin_path);
    if (!lr.ok) {
        std::printf("[SKIP] 无法加载 io.dxd 插件：%s\n", lr.error.c_str());
        evidence.add_skipped(1); // 跳过必须记账：skipped>0 → not_run，不得写成 pass
        return kSkip;
    }
    std::string why;
    auto factory = dva::app::PluginReaderFactory::from_host(host, &why);
    if (factory == nullptr) {
        std::printf("[FAIL] 找不到 io.dxd：%s\n", why.c_str());
        return 1;
    }

    NativeDirectoryProbe probe;
    FileStat src_stat;
    std::string stat_err;
    if (!probe.stat_file(sample_path, &src_stat, &stat_err) || !src_stat.exists) {
        std::printf("[SKIP] 样本文件不可用：%s\n", stat_err.c_str());
        evidence.add_skipped(1); // 跳过必须记账：skipped>0 → not_run，不得写成 pass
        return kSkip;
    }
    const std::uint64_t src_size = src_stat.size;
    std::printf("[INFO] 样本 %llu 字节\n", static_cast<unsigned long long>(src_size));

    // ================= 共用：一份"完整且已解析"的数据集 =================
    //
    // SC-04a 与 SC-05 都要求"数据集存在、通道数正确"，所以先解析一次真文件。
    // 预算按 2 倍实际样本量给（通道 0/1/2 各 7,680,000 点 × 8 B）。
    ResourceLedger ledger(1ULL << 31);
    ManualClock clock;
    InMemoryResultStore mem_store;
    NoopRunner runner;
    TaskManager tasks(ledger, clock, mem_store);
    Scheduler scheduler(tasks, clock, runner, nullptr);
    InMemoryRunRepository repo;
    ScriptedCatalog catalog;
    RecordingDiagnosticsSink diag;
    AnalysisService analysis(repo, catalog, tasks, scheduler, ledger, clock, &diag, nullptr);
    dva::application::InMemoryIdSource ids;
    IngestionService ingestion(*factory, probe, ledger, clock, ids);

    // ★ 装配器现在可以有多个，但**id 源必须共用一个**（P7-A2.5-1 起 id 由端口注入）：
    //   给两个装配器各造一个 `InMemoryIdSource`，两边都会从 1 开始编号，后提交的那份
    //   会撞上已存在的 id。撞车在 S2-08 之前是**静默**的（`InMemoryResultStore`
    //   用 `emplace`，返回 true 却保留旧载荷），现在会以 `result_id_collision`
    //   失败——但那仍然说明用法错了，不是被测行为。
    StubOkEngine shared_engine;
    ExecutionBackend shared_backend(shared_engine, &clock, nullptr, nullptr);
    ResultAssembler shared_assembler(shared_backend, tasks, clock, ids, nullptr);

    TestRunId run_id = 0;
    {
        FileIdentity id;
        id.key.canonical_path = sample_path;
        id.key.stable_source_id = "run:scenario";
        id.key.size = src_stat.size;
        id.key.mtime_unix_ns = src_stat.mtime_unix_ns;
        id.frozen_at_unix_ns = src_stat.mtime_unix_ns;
        IngestOutcome ing = ingestion.ingest(id);
        if (!ing.ok) {
            std::printf("[SKIP] 基准解析失败（后续场景依赖它）：%s / %s\n",
                        to_string(ing.failure.code), ing.failure.message_zh.c_str());
            evidence.add_skipped(1); // 跳过必须记账：skipped>0 → not_run，不得写成 pass
            return kSkip;
        }
        run_id = repo.add(std::move(ing.run));
    }
    const ParsedRun *base = repo.find_parsed(run_id);
    check(base != nullptr && base->run.channels.size() == 4, "前置：基准数据集有 4 条通道");
    if (base == nullptr || base->run.channels.size() != 4) {
        return 1;
    }
    // 基准解析已经让 `parsed_files()` 变成 1；后面所有"没有新增解析"的断言
    // 都必须相对这个基线，而不是相对 0——否则断言测的是"前置那一步没发生"。
    const std::uint64_t parsed_baseline = ingestion.parsed_files();

    // ================================================================= SC-02
    //
    // 半写入文件：8 个截断点 + 1 份完整对照。断言分三段（见文件头 ①）：
    //   A 段（文件仍在增长）→ M2 `kUnstable`，且**一个都没进 M3**；
    //   A′ 段（文件已静止但不全）→ M2 放行，M3 必须失败且不产出 ParsedRun；
    //   B 段（把静止的截断文件真的交给 SDK）→ 进程**不得崩溃**。
    //
    // ★ 这一版修掉了上一版的一处**测具缺陷**（不是产品缺陷）：
    //   A 段为了模拟"写入方还在写"而 `append_bytes(path, 4096)`，用的却是
    //   A′/B 段同一批路径。三轮追加 = +12288 字节，于是：
    //     * `half_size-1.dxd` 变成了 **比源文件还大 12287 字节**，
    //       "缺 1 字节"这个点根本没被造出来过；
    //     * `half_1MiB±1` 变成 1MiB+12287/+12288/+12289，名字与内容不符。
    //   现在增长用**独立副本**（`sc02/grow/`），截断点只读不写。
    {
        const std::string dir = join(work_dir, "sc02");
        const std::string grow_dir = join(dir, "grow");
        check(ensure_dirs(grow_dir), "SC-02：工作目录可用");

        const std::uint64_t mib = 1024ULL * 1024ULL;

        // `.dxd` 结尾有零填充，切掉它不丢真实字节。把它量出来，"边界"就成了
        // 一个可复算的量而不是一个魔数（本样本实测 2298 字节）。
        const std::uint64_t padding = trailing_zero_run(sample_path, 1u << 20);
        std::printf("[INFO] 源文件尾部零填充 = %llu 字节\n",
                    static_cast<unsigned long long>(padding));

        enum Truncation {
            kEmpty, // 连头部都没写全 → 应当**干净拒绝**
            kRealBytesLost, // 头部完整、真实字节缺失 → DEV-012 的靶子
            kPaddingOnly, // 只切掉尾部填充 → 应当**正常打开**
        };
        struct Point
        {
            const char *name;
            std::uint64_t bytes;
            Truncation kind;
        };
        // 顺序即"扫描顺序"，**size-1 故意放最后**：旧系统 `i == last` 的豁免
        // 恰好会放过它（`DataAnalyse.cs:118`）。放在末位是为了让这条豁免
        // 一旦被重新引入，下面的断言立刻红。
        //
        // ★ 分类是**实测**出来的，不是按"听起来合理"分的：
        //   * 0 字节 → M2/M3 干净拒绝（唯一安全的那一档）；
        //   * 512 字节 → **已经崩了**。"连头部都没写全"并不是安全区，
        //     这一点上一版猜反了（当时把 512 归进"干净拒绝"）；
        //   * 只切尾部填充 → 正常打开，但**必须留够尾随字节**：
        //     二分实测 缺 2292 字节 ok / 缺 2294 字节崩（填充共 2298）。
        //     所以这里不写边界点（那是实现细节），只取"缺一半填充"这种
        //     离边界很远、语义无歧义的点——把边界写死等于过度拟合。
        const std::uint64_t padding_only = src_size - padding / 2;
        const bool have_padding_point = padding >= 4 && padding_only > 40 * mib;
        Point points[8] = {
            { "half_000000000.dxd", 0, kEmpty },
            { "half_000000512.dxd", 512, kRealBytesLost },
            { "half_1MiB-1.dxd", mib - 1, kRealBytesLost },
            { "half_1MiB.dxd", mib, kRealBytesLost },
            { "half_1MiB+1.dxd", mib + 1, kRealBytesLost },
            { "half_40MiB.dxd", 40 * mib, kRealBytesLost },
            // 缺一半填充：`have_padding_point` 为假（填充不足 4 字节）时这一份
            // 退化成"完整文件"，所以下面按 `point_count` 跳过它。
            { "half_half_padding.dxd", have_padding_point ? padding_only : src_size, kPaddingOnly },
            { "half_size-1.dxd", src_size - 1, kPaddingOnly },
        };
        const std::size_t point_count = have_padding_point ? 8 : 7;

        std::vector<std::string> paths;
        std::vector<Truncation> kinds;
        bool all_made = true;
        for (std::size_t i = 0; i < point_count; ++i) {
            const std::string dst = join(dir, points[i].name);
            if (!copy_prefix(sample_path, dst, points[i].bytes)) {
                all_made = false;
                break;
            }
            paths.push_back(dst);
            kinds.push_back(points[i].kind);
        }
        const std::string full_path = join(dir, "full_control.dxd");
        if (all_made) {
            all_made = copy_prefix(sample_path, full_path, src_size);
        }
        check(all_made, "SC-02：样本文件已就位（截断点 + 1 完整对照）");
        if (!all_made) {
            return 1;
        }

        // 增长用的副本：**A 段只碰这些**，截断点保持字节不变。
        std::vector<std::string> grow_paths;
        bool grow_made = true;
        for (std::size_t i = 0; i < paths.size(); ++i) {
            const std::string dst = join(grow_dir, points[i].name);
            if (!copy_prefix(sample_path, dst, points[i].bytes)) {
                grow_made = false;
                break;
            }
            grow_paths.push_back(dst);
        }
        check(grow_made, "SC-02：增长副本已就位（A 段只碰这一份，截断点不被污染）");
        if (!grow_made) {
            return 1;
        }

        StabilityPolicy policy; // 默认 quiet_ms = 2000、min_bytes = 0
        SeenSet seen;
        FileAdmission admission(clock, probe, nullptr, &seen, policy);
        InFlightSet in_flight;

        auto candidate_of = [&](const std::string &path) {
            FileStat st;
            std::string err;
            FileCandidate c;
            c.path = path;
            if (probe.stat_file(path, &st, &err)) {
                c.size = st.size;
                c.mtime_unix_ns = st.mtime_unix_ns;
                c.creation_unix_ns = st.creation_unix_ns;
            }
            c.key = make_discovery_key("run:scenario", canonicalize_path(path), c.size,
                                       c.mtime_unix_ns);
            return c;
        };

        // ---- 测具自检：同一文件连续 stat，结果必须完全一致 ----
        //
        // 这不是废话。`mtime_to_unix_us` 换算纪元用的是
        // `sys_now + (ft - file_clock::now())`——**每次调用都重新采样那个偏移**。
        // 两次 `now()` 之间差几十纳秒，于是同一个**没被改动**的文件，两次
        // `stat_file` 会报出不同的 mtime。后果不是"精度差一点"，而是
        // `decide()` 里 `cand.mtime_unix_ns != observe.mtime_unix_ns` 成立
        // → 判"文件还在变" → 永远等不到稳定窗口。
        //
        // 这个缺陷的症状是**偶发**：本用例就曾同一份代码一次 2 红、一次 3 红。
        // 所以必须有一条确定的断言把它钉住，而不是靠"再跑一次看看"。
        {
            constexpr int kRounds = 16;
            std::size_t jittered = 0;
            for (const std::string &p : paths) {
                std::int64_t first = 0;
                bool have_first = false;
                for (int i = 0; i < kRounds; ++i) {
                    FileStat st;
                    std::string err;
                    if (!probe.stat_file(p, &st, &err)) {
                        ++jittered;
                        std::printf("       stat 失败：%s（%s）\n", p.c_str(), err.c_str());
                        break;
                    }
                    if (!have_first) {
                        first = st.mtime_unix_ns;
                        have_first = true;
                    } else if (st.mtime_unix_ns != first) {
                        ++jittered;
                        // 全角标点**不能**紧挨 `%`：源文件是 UTF-8，MSVC 按系统
                        // 码页（GBK）读时，`：` 的尾字节 0x9A 会把 `%` 吃掉，
                        // 格式串与实参整体错位（C4477）。这里用 ASCII 冒号。
                        // `mtime_unix_ns` 是 `int64_t`（纪元纳秒，类型由端口定死），
                        // 所以 `first` 也是 `int64_t`、格式串用 `%lld`。写成
                        // `uint64_t` + `%llu` 会让 GCC 报 `-Wsign-compare`
                        // （`DVA_WERROR=ON` 下是错误），MSVC 不报。
                        std::printf("       stat jitter: %s  %lld -> %lld\n", p.c_str(),
                                    static_cast<long long>(first),
                                    static_cast<long long>(st.mtime_unix_ns));
                        break;
                    }
                }
            }
            check(jittered == 0,
                  "SC-02：同一文件连续 stat 的 mtime 一致（换算纪元不抖，否则稳定性判定永远不过）");
        }

        // ---- A 段：文件仍在增长 ----
        //
        // 三次观察之间各追加 4096 字节：size 与 mtime 都变。
        // 只碰 `grow_paths`（副本）——截断点要留给 A′/B 段当"静止但不全"用。
        //
        // ★ 机制上有一点值得写清楚：`DiscoveryKey::str()` 含 size 与 mtime，
        //   所以**文件每长一次，键就换一个**，于是每轮都命中"首次观察到"那条
        //   `return kUnstable`。也就是说 `decide()` 里"大小或修改时间仍在变化"
        //   那个分支（`FileAdmission.cpp:130`）在"键由 stat 派生"的前提下**不可达**
        //   ——这不是缺陷（首次观察已经拦住了增长中的文件），但断言必须按真实
        //   机制描述，不能写成"因为检测到变化所以拒"。
        bool all_unstable = true;
        std::string worst;
        for (const std::string &path : grow_paths) {
            for (int round = 0; round < 3; ++round) {
                const FileCandidate cand = candidate_of(path);
                const AdmissionDecision d = admission.decide(cand, in_flight);
                if (d.accepted
                    || d.reason.value_or(AdmissionRejectReason::kUnstable)
                            != AdmissionRejectReason::kUnstable) {
                    all_unstable = false;
                    worst = path;
                }
                clock.advance(policy.quiet_ms / 4); // 时间在走，但文件一直在变
                if (!append_bytes(path, 4096)) {
                    all_unstable = false;
                }
            }
        }
        check(all_unstable, "SC-02①：增长中的文件全部 kUnstable（无一份被准入）");
        if (!all_unstable) {
            std::printf("       最早出错：%s\n", worst.c_str());
        }
        check(ingestion.parsed_files() == parsed_baseline,
              "SC-02①：增长期间 M3 一次都没被调用（parsed_files 没有增加）");

        // 截断点必须**一个字节都没被 A 段改过**——上一版正是在这里错的：
        // 追加让 `size-1` 变成"比源文件还大"，那条断言测的东西不存在了。
        {
            bool untouched = true;
            for (std::size_t i = 0; i < paths.size(); ++i) {
                FileStat st;
                std::string err;
                if (!probe.stat_file(paths[i], &st, &err) || st.size != points[i].bytes) {
                    untouched = false;
                    std::printf("       被污染：%s 期望 %llu 实际 %llu\n", paths[i].c_str(),
                                static_cast<unsigned long long>(points[i].bytes),
                                static_cast<unsigned long long>(st.size));
                }
            }
            check(untouched, "SC-02：A 段结束后截断点的字节数与建点时一致（测具自检）");
        }

        // 末位豁免：`size-1` 那份在**扫描顺序末位**时也必须被拒。
        //
        // ★ 这里最值得记的一点是：`decide()` 的签名里**没有位置参数**，
        //   所以旧系统 `|| (i == sortedFiles.Length - 1)` 那种"末位豁免"
        //   在 M2 上**结构性地无法重现**——它只可能出现在"谁负责枚举"那一层。
        //   下面仍然做一次运行期断言，防的是将来有人把位置塞进 `FileCandidate`。
        {
            const std::string last = join(grow_dir, "half_last_size-1.dxd");
            copy_prefix(sample_path, last, src_size - 1);
            const FileCandidate c1 = candidate_of(last);
            (void)admission.decide(c1, in_flight); // 首次观察
            append_bytes(last, 4096); // 仍在增长
            const FileCandidate c2 = candidate_of(last);
            const AdmissionDecision d2 = admission.decide(c2, in_flight);
            check(!d2.accepted, "SC-02④：列表末位的 size-1 文件不享受豁免（仍被拒）");
        }

        // ---- A' 段：文件静止下来（写完了，但内容是截断的） ----
        //
        // 判"静止"要两步：先让当前键被观察一次（首次必然 kUnstable），
        // 再推进超过 quiet_ms 后复查。少任何一步都拿不到 accepted。
        //
        // ★ 期望按种类分，不能一刀切"全部放行"：
        //   0 字节的那份**本来就该被拒**（`kIncomplete`，§10.2 的空文件规则），
        //   它是"写入方建了文件还没写"的常态，不是缺陷。把 0 字节也算进
        //   "M2 应放行"里，等于要求 M2 对空文件闭嘴——那是错的方向。
        clock.advance(policy.quiet_ms * 4);
        std::vector<AdmissionDecision> admitted;
        std::size_t empty_rejected = 0;
        std::size_t empty_total = 0;
        std::size_t nonempty_accepted = 0;
        std::size_t nonempty_total = 0;
        for (std::size_t i = 0; i < paths.size(); ++i) {
            const std::string &path = paths[i];
            const FileCandidate c1 = candidate_of(path);
            (void)admission.decide(c1, in_flight); // 该键的首次观察
            clock.advance(policy.quiet_ms * 4);
            const FileCandidate c2 = candidate_of(path);
            const AdmissionDecision d = admission.decide(c2, in_flight);
            if (kinds[i] == kEmpty) {
                ++empty_total;
                if (!d.accepted && d.reason.has_value()
                    && *d.reason == AdmissionRejectReason::kIncomplete) {
                    ++empty_rejected;
                } else {
                    std::printf("       空文件未被判为 kIncomplete：accepted=%d reason=%s\n",
                                d.accepted ? 1 : 0,
                                d.reason.has_value() ? to_string(*d.reason) : "(none)");
                }
                continue;
            }
            ++nonempty_total;
            if (d.accepted) {
                ++nonempty_accepted;
                admitted.push_back(d);
            } else {
                // 永久输出（不是调试残留）：这条一旦红，必须能直接看出是
                // 哪一份、因为什么——否则只能靠重跑加打印去猜。键也打出来：
                // "首次观察到"在第二次 decide 上出现，只可能是**键变了**，
                // 而键变了只可能是 size/mtime 读出来不一样，不打出键就没法查。
                //
                // 不用一条六参数的 printf：源文件是 UTF-8 而 MSVC 按系统码页
                // 读，全角标点紧邻 `%llu` 时会让格式串与实参错位（C4477）。
                // 拆成两行既避开这个坑，读起来也更清楚。
                std::printf("       未准入：%s  size=%llu  reason=%s  detail=%s\n", path.c_str(),
                            static_cast<unsigned long long>(c2.size),
                            d.reason.has_value() ? to_string(*d.reason) : "(none)",
                            d.detail_zh.c_str());
                std::printf("               c1.key=%s\n               c2.key=%s\n",
                            c1.key.str().c_str(), c2.key.str().c_str());
            }
        }
        check(empty_rejected == empty_total, "SC-02：0 字节文件被判 kIncomplete（该拒就拒）");
        check(nonempty_accepted == nonempty_total,
              "SC-02：静止后 M2 放行全部非空截断文件（M2 不解析内容——这是分工，不是缺陷）");

        // ---- B 段：把静止的截断文件真的交给适配器，**进程不得崩溃** ----
        //
        // 走子进程的理由：万一两段式打开失效，父进程就没机会断言了，整个用例会从
        // ctest 的 "Failed" 变成 "Exception: SegFault"——一个没有断言名字的红。
        // 子进程的退出码把"崩了"变成可观测值。
        //
        // ★ 这一段测的是**适配器**（`PluginTestDataReader`）而不是裸 SDK：
        //   子进程跑的是 `--probe`，它走的正是产品路径，两段式打开就在里面。
        //   所以"没崩"是适配器的成绩，不是"我们换了个进程躲开了"。
        //
        // ★ 三种截断点的期望**不一样**，混成一条断言等于什么都没测：
        //   kEmpty         → 干净拒绝（rc = kChildRejected）
        //   kPaddingOnly   → 正常打开（rc = kChildOpened）
        //   kRealBytesLost → **干净拒绝**（rc = kChildRejected），不是"崩了但没传播"
        //
        // ★ SDK 自己的边界是实测的（DEV-012，`tools/dxd_layout_probe.py --sweep`）：
        //   缺 1…2292 能开，缺 2293 起段错误。适配器的作用就是把这条边界挡在
        //   进程之外——**不是**把它改成"能开"，而是"干净地拒"。
        struct ChildResult
        {
            std::string path;
            std::uint64_t size = 0;
            Truncation kind = kRealBytesLost;
            int rc = -1;
        };
        std::vector<ChildResult> results;
        for (const std::string &p : paths) {
            ChildResult r;
            r.path = p;
            r.rc = run_child(self, { "--probe", plugin_path, p });
            for (std::size_t i = 0; i < paths.size(); ++i) {
                if (paths[i] == p) {
                    r.size = points[i].bytes;
                    r.kind = kinds[i];
                    break;
                }
            }
            results.push_back(r);
        }

        std::size_t spawn_failed = 0;
        std::size_t empty_b_rejected = 0;
        std::size_t empty_b_total = 0;
        std::size_t padding_opened = 0;
        std::size_t padding_total = 0;
        std::size_t lost_rejected = 0;
        std::size_t lost_crashed = 0;
        std::size_t lost_total = 0;
        for (const ChildResult &r : results) {
            const bool crashed = child_crashed(r.rc);
            if (r.rc == -1) {
                ++spawn_failed;
            }
            if (r.kind == kEmpty) {
                ++empty_b_total;
                if (r.rc == kChildRejected) {
                    ++empty_b_rejected;
                }
            } else if (r.kind == kPaddingOnly) {
                ++padding_total;
                if (r.rc == kChildOpened) {
                    ++padding_opened;
                }
            } else {
                ++lost_total;
                if (crashed) {
                    ++lost_crashed;
                }
                if (r.rc == kChildRejected) {
                    ++lost_rejected;
                }
            }
            std::printf("       %-24s %12llu B  rc=%-4d %-10s %s\n", r.path.c_str(),
                        static_cast<unsigned long long>(r.size), r.rc, child_exit_text(r.rc),
                        crashed ? "<== 崩溃" : "");
        }

        check(spawn_failed == 0, "SC-02：子进程全部能启动（启动不了与「读失败」必须分开）");
        check(empty_b_rejected == empty_b_total,
              "SC-02：0 字节文件在适配器上是干净拒绝（不是崩溃，也不是当成功）");
        check(padding_opened == padding_total,
              "SC-02：只切掉尾部填充的文件正常打开（崩溃不是「截断就崩」）");
        check(lost_crashed == 0,
              "SC-02①兜底：丢掉真实字节的截断文件不会让进程崩溃（DEV-012 两段式打开）");
        check(lost_rejected == lost_total,
              "SC-02①兜底：截断文件被判 can_open=false（拒得干净——「没崩」不等于「拒绝了」）");

        // ---- 再在本进程里探一次：宿主自己也不能死 ----
        //
        // 上面那轮走子进程，好处是崩了还能报出断言名；但它证明的是"子进程里的
        // 适配器"没崩。真正要保证的是**宿主进程**不崩，所以这里在本进程里对最狠
        // 的一份截断文件直接 probe。
        //
        // 若两段式打开失效，这里会段错误，整个用例变成 "Exception: SegFault"——
        // 一个没有断言名字的红。但那是个**真的**红：产品确实崩了。宁可难看，
        // 也不要用"反正在子进程里"把宿主崩溃这件事遮掉。
        std::string worst_lost;
        for (const ChildResult &r : results) {
            if (r.kind == kRealBytesLost && r.size > 0) {
                worst_lost = r.path; // points 里 40 MiB 那份最大，就是它
            }
        }
        if (!worst_lost.empty()) {
            std::string why;
            auto inproc = factory->create(worst_lost);
            domain::SourceRef src;
            src.path = worst_lost;
            const domain::ReaderProbe pr = inproc->probe(src, &why);
            std::printf("       本进程 probe 最狠截断文件：can_open=%d reason=%s\n",
                        pr.can_open ? 1 : 0, pr.reason.c_str());
            check(!pr.can_open,
                  "SC-02①兜底：宿主进程内 probe 也判 can_open=false（不是只有子进程能拒）");
            check(!pr.reason.empty(),
                  "SC-02①兜底：拒绝带中文原因（用户要知道是文件坏了，不是软件抽风）");
            inproc->close();
        }

        // ---- 兜底：M3 自己也要挡一次（TOCTOU） ----
        //
        // M2 把 0 字节文件拒了，但"准入时非空、解析时已空"是真实存在的竞态
        // （写入方 truncate、或被清理进程清空）。M3 必须自己再挡一次，且
        // **带中文原因**——不能指望上游永远不犯错。
        //
        // ★ 2026-10-28：两段式打开落地后，这一段不再"只敢碰 0 字节那一份"。
        //   原先其余截断文件在本进程里 `ingest` 会段错误（DEV-012），所以只能
        //   挑最安全的一份测；现在宿主侧有子进程先撞一遍，**全都能在本进程里
        //   跑**。断言从"只测一份"扩到"0 字节 + 真实字节缺失"，覆盖更宽——
        //   放宽测具不是本事，能加严的地方就该加严。
        const std::uint64_t parsed_before = ingestion.parsed_files();
        bool m3_rejected = false;
        bool m3_explained = false;
        {
            FileIdentity id;
            id.key.canonical_path = paths[0];
            id.key.stable_source_id = "run:scenario";
            id.key.size = 0;
            id.key.mtime_unix_ns = 0;
            id.frozen_at_unix_ns = 0;
            IngestOutcome out = ingestion.ingest(id);
            m3_rejected = !out.ok;
            m3_explained = m3_rejected && has_explanation(out.failure);
            if (!m3_rejected) {
                std::printf("       0 字节文件被 M3 当成功解析了（这是缺陷）\n");
            } else if (!m3_explained) {
                std::printf("       M3 拒了但没给原因：code=%s\n", to_string(out.failure.code));
            }
        }
        check(m3_rejected, "SC-02①兜底：0 字节文件在 M3 上失败（不产出 ParsedRun）");
        check(m3_explained, "SC-02①兜底：失败带中文原因（不是静默丢弃）");
        check(ingestion.parsed_files() == parsed_before, "SC-02①兜底：parsed_files 没有增加");

        // 真实字节缺失的那一份也走一遍 M3：它以前会让宿主段错误，所以这一段
        // 本身就是"两段式打开真的生效了"的证据。
        if (!worst_lost.empty()) {
            FileIdentity id;
            id.key.canonical_path = worst_lost;
            id.key.stable_source_id = "run:scenario";
            id.key.size = 0; // 让 M3 自己 stat 出真实大小
            id.key.mtime_unix_ns = 0;
            id.frozen_at_unix_ns = 0;
            const std::uint64_t before = ingestion.parsed_files();
            const IngestOutcome out = ingestion.ingest(id);
            check(!out.ok, "SC-02①兜底：真实字节缺失的文件在 M3 上失败（不产出 ParsedRun）");
            check(!out.ok && has_explanation(out.failure), "SC-02①兜底：截断文件的失败带中文原因");
            check(ingestion.parsed_files() == before, "SC-02①兜底：截断文件没有进 parsed_files");
        }

        // ---- ③ 完整文件第一轮即 accepted（证明不是"全部拒绝"的假绿） ----
        {
            const FileCandidate c1 = candidate_of(full_path);
            (void)admission.decide(c1, in_flight);
            clock.advance(policy.quiet_ms * 4);
            const FileCandidate c2 = candidate_of(full_path);
            const AdmissionDecision d2 = admission.decide(c2, in_flight);
            check(d2.accepted, "SC-02③：完整文件在静止后 accepted（不是全部拒绝）");
            if (!d2.accepted) {
                std::printf("       完整文件未准入：reason=%s detail=%s size=%llu\n",
                            d2.reason.has_value() ? to_string(*d2.reason) : "(none)",
                            d2.detail_zh.c_str(), static_cast<unsigned long long>(c2.size));
            }
            if (d2.accepted) {
                IngestOutcome out = ingestion.ingest(d2.identity);
                check(out.ok, "SC-02③：完整文件经 M3 解析成功");
            }
        }

        // ---- ⑤ 1 MiB 前后三点按"格式/稳定性"判，不按大小一刀切 ----
        //
        // `min_bytes` 默认 0（旧系统的 1 MiB 阈值必须消失），所以这三点的准入
        // 结论**必须完全一致**。只要有人把 1 MiB 阈值加回来，`1MiB-1` 就会
        // 与另外两点分道扬镳。
        {
            auto decision_of = [&](const char *name) {
                const FileCandidate c1 = candidate_of(join(dir, name));
                (void)admission.decide(c1, in_flight);
                clock.advance(policy.quiet_ms * 4);
                const FileCandidate c2 = candidate_of(join(dir, name));
                return admission.decide(c2, in_flight);
            };
            const AdmissionDecision a = decision_of("half_1MiB-1.dxd");
            const AdmissionDecision b = decision_of("half_1MiB.dxd");
            const AdmissionDecision c = decision_of("half_1MiB+1.dxd");
            check(a.accepted == b.accepted && b.accepted == c.accepted,
                  "SC-02⑤：1MiB-1 / 1MiB / 1MiB+1 的准入结论一致（没有大小一刀切）");
        }

        // ---- I-12：七态之和 == 枚举数（判决必须有回写出口） ----
        {
            std::uint64_t sum = 0;
            const std::map<AdmissionStage, std::uint64_t> counts = seen.stage_counts();
            for (const auto &kv : counts) {
                sum += kv.second;
            }
            check(sum == seen.size(), "SC-02：seen 的七态之和 == 表内键数（没有「判了不回写」）");
        }
    }

    // ================================================================ SC-04a
    //
    // 无效通道 / 转速通道 / 三通道交叉校验。设计里的 channel 3/4 是 SDK 原生
    // 索引，这里用 `ChannelId`：不存在 → 99；转速 → 3（原生 4）。
    {
        catalog.items["fft.spectrum"] = ScriptedCatalog::Item{ 0, 1 };

        // ---- ① 不存在的通道 ----
        {
            AnalysisRequest req;
            InputRef in;
            in.run = run_id;
            in.channel = 99;
            in.start = 0;
            in.count = 1024;
            req.inputs.push_back(in);
            req.operator_id = "fft.spectrum";
            const SubmitOutcome out = analysis.submit(req, TaskClass::kInteractive);
            check(!out.ok, "SC-04a①：请求不存在的通道被拒");
            check(out.error.code == submit_code::kNotFound,
                  "SC-04a①：原因是 not_found（不是 capability_exceeded，也不当成功）");
            check(out.error.message_zh.find("99") != std::string::npos
                          || out.error.detail.find("99") != std::string::npos,
                  "SC-04a①：原因里带上了那个通道号（可定位）");
        }

        // ---- ② 转速通道：轴必须保住，且"假装是等间隔"的错法会被拒 ----
        {
            const domain::Channel &rpm = base->run.channels[3];
            check(rpm.kind == domain::ChannelKind::async, "SC-04a②：转速通道是异步（原生索引 4）");

            AnalysisRequest req;
            InputRef in;
            in.run = run_id;
            in.channel = 3;
            in.start = 0;
            in.count = 1567;
            req.inputs.push_back(in);
            req.operator_id = "fft.spectrum";
            const SubmitOutcome sub = analysis.submit(req, TaskClass::kInteractive);
            check(sub.ok, "SC-04a②：转速通道上的提交被接受（1567 点，不超上限）");

            if (sub.ok) {
                tasks.start(sub.task.tid);

                const ParsedRun *parsed = repo.find_parsed(run_id);
                const std::vector<double> &samples = parsed->samples.at(3);
                ExecutionTask exec;
                exec.tid = sub.task.tid;
                exec.op_id = sub.task.spec.op_id;
                exec.engine_id = "engine.m2c";
                exec.expected_output_count = 1;
                exec.inputs.push_back(samples);

                ValidationContext ctx;
                ctx.tid = sub.task.tid;
                ctx.test_run_id = run_id;
                ctx.channel_id = 3;
                ctx.input_source = "run:scenario/ch:3";
                ctx.ranges = sub.task.ranges;
                ctx.op_id = "fft.spectrum";
                ctx.op_version = "1.0.0";
                ctx.engine_id = "engine.m2c";
                ctx.engine_version = "0.1.0";
                ctx.expected_output_count = 1;
                ctx.plan_elements = { 1567 };
                ctx.output_units = { "rpm" };
                ctx.output_axes = { rpm.axis }; // 异步通道的 timestamped 轴
                ctx.engine_declared_quality = QualityLevel::kExact;

                const AssembleOutcome out =
                        shared_assembler.run(exec, sub.task.spec, ctx, { 1567 });
                check(out.ok, "SC-04a②：异步通道的任务能走完四段");
                if (out.ok) {
                    AnalysisResult r;
                    const bool got = mem_store.query(out.result_id, &r);
                    check(got && r.outputs.size() == 1, "SC-04a②：结果可查且有 1 路输出");
                    if (got && !r.outputs.empty()) {
                        check(r.outputs[0].axis.kind == domain::AxisSpec::Kind::timestamped,
                              "SC-04a②：结果的轴仍是 timestamped（没被悄悄换成等间隔）");
                        check(r.outputs[0].data.size() == 1567,
                              "SC-04a②：输出 1567 点（不是被静默截断成 0）");
                        bool all_zero = true;
                        for (double v : r.outputs[0].data) {
                            if (v != 0.0) {
                                all_zero = false;
                                break;
                            }
                        }
                        check(!all_zero, "SC-04a②：不是「成功但全 0」");
                    }
                }

                // 反面：如果把异步轴硬当成 `uniform_time(fs = 0)`（这正是
                // "把 ch_type 当 sync"的实现会产出的东西），M11 必须拒。
                {
                    AnalysisRequest req2;
                    InputRef in2;
                    in2.run = run_id;
                    in2.channel = 3;
                    in2.start = 0;
                    in2.count = 1567;
                    req2.inputs.push_back(in2);
                    req2.operator_id = "fft.spectrum";
                    const SubmitOutcome sub2 = analysis.submit(req2, TaskClass::kInteractive);
                    if (sub2.ok) {
                        tasks.start(sub2.task.tid);
                        ExecutionTask exec2 = exec;
                        exec2.tid = sub2.task.tid;
                        ValidationContext ctx2 = ctx;
                        ctx2.tid = sub2.task.tid;
                        ctx2.ranges = sub2.task.ranges;
                        domain::UniformTimeAxis zero_fs;
                        zero_fs.sample_rate_hz = 0.0;
                        ctx2.output_axes = { domain::AxisSpec::make_uniform_time(zero_fs) };
                        const std::size_t before = mem_store.size();
                        const AssembleOutcome bad =
                                shared_assembler.run(exec2, sub2.task.spec, ctx2, { 1567 });
                        check(!bad.ok, "SC-04a②：fs==0 的等间隔轴被拒（不会算出 Inf 轴）");
                        check(bad.invalid.reason == "axis_kind", "SC-04a②：拒绝原因是 axis_kind");
                        check(mem_store.size() == before, "SC-04a②：被拒后没有发布结果");
                    }
                }
            }
        }

        // ---- ④ 三个通道的结果不得串位 ----
        //
        // 旧系统的 `currentTestItemIndex` 静态竞态让结果写到别人的 FeatureId 上。
        // 这里顺序提交 3 个任务（S2 没有 M6，真正的并发批次归 S4），逐个走完
        // 四段，然后**交叉校验**每份结果的 channel_id 与点数是否等于它自己的请求。
        {
            const ChannelId chans[3] = { 0, 1, 2 };
            const std::uint64_t counts[3] = { 1024, 2048, 4096 };
            std::vector<ResultId> ids;
            std::vector<ChannelId> want;
            bool all_ok = true;

            // ★ id 源**全文件共用一个**（P7-A2.5-1 起 id 由端口注入）。
            //   旧版这里记的是"装配器必须只造一个"，因为计数器是实例状态、
            //   每个实例都从 1 开始，循环里每轮 new 一个装配器 → 三个任务都拿到
            //   result_id == 1 → 后写的把先写的**静默覆盖**。计数器删掉之后那条
            //   前置条件不再需要，取而代之的是"共用同一个 ids"。反例仍然存在：
            //   在循环里每轮 new 一个 `InMemoryIdSource`，撞号会原样回来。

            for (int i = 0; i < 3; ++i) {
                AnalysisRequest req;
                InputRef in;
                in.run = run_id;
                in.channel = chans[i];
                in.start = 0;
                in.count = counts[i];
                req.inputs.push_back(in);
                req.operator_id = "fft.spectrum";
                const SubmitOutcome sub = analysis.submit(req, TaskClass::kInteractive);
                if (!sub.ok) {
                    all_ok = false;
                    std::printf("       通道 %d 提交失败：%s\n", static_cast<int>(chans[i]),
                                sub.error.code.c_str());
                    continue;
                }
                tasks.start(sub.task.tid);

                const ParsedRun *parsed = repo.find_parsed(run_id);
                const std::vector<double> &s = parsed->samples.at(chans[i]);
                ExecutionTask exec;
                exec.tid = sub.task.tid;
                exec.op_id = sub.task.spec.op_id;
                exec.engine_id = "engine.m2c";
                exec.expected_output_count = 1;
                exec.inputs.push_back(std::vector<double>(
                        s.begin(), s.begin() + static_cast<std::ptrdiff_t>(counts[i])));

                ValidationContext ctx;
                ctx.tid = sub.task.tid;
                ctx.test_run_id = run_id;
                ctx.channel_id = chans[i];
                ctx.input_source = "run:scenario/ch:" + std::to_string(chans[i]);
                ctx.ranges = sub.task.ranges;
                ctx.op_id = "fft.spectrum";
                ctx.op_version = "1.0.0";
                ctx.engine_id = "engine.m2c";
                ctx.engine_version = "0.1.0";
                ctx.expected_output_count = 1;
                ctx.plan_elements = { counts[i] };
                ctx.output_units = { "g" };
                ctx.output_axes = { parsed->run.channels[chans[i]].axis };
                ctx.engine_declared_quality = QualityLevel::kExact;

                const AssembleOutcome out =
                        shared_assembler.run(exec, sub.task.spec, ctx, { counts[i] });
                if (!out.ok) {
                    all_ok = false;
                    continue;
                }
                ids.push_back(out.result_id);
                want.push_back(chans[i]);
            }

            check(all_ok && ids.size() == 3, "SC-04a④：三个通道的任务全部走完四段");

            bool no_cross = ids.size() == 3;
            for (std::size_t i = 0; i < ids.size(); ++i) {
                AnalysisResult r;
                const bool got = mem_store.query(ids[i], &r);
                std::printf("       [INFO] id=%llu got=%d channel_id=%u 点数=%zu 期望 ch=%u "
                            "点数=%llu\n",
                            static_cast<unsigned long long>(ids[i]), got ? 1 : 0,
                            static_cast<unsigned>(r.channel_id),
                            r.outputs.empty() ? 0 : r.outputs[0].data.size(),
                            static_cast<unsigned>(want[i]),
                            static_cast<unsigned long long>(counts[i]));
                if (!got || r.channel_id != want[i] || r.outputs.size() != 1
                    || r.outputs[0].data.size() != counts[i]) {
                    no_cross = false;
                }
            }
            std::printf("       [INFO] ids=%zu no_cross=%d\n", ids.size(), no_cross ? 1 : 0);
            check(no_cross, "SC-04a④：每份结果的 channel_id 与点数都等于它自己的请求（无串位）");
        }
    }

    // ================================================================= SC-05
    //
    // 三档静默截断（50000/10000/5000）+ 10,000,000 显示上限必须变成"可见"。
    {
        catalog.items["decomp.emd.all"] = ScriptedCatalog::Item{ 2000000, 1 };
        catalog.items["spectrum.bode"] = ScriptedCatalog::Item{ 0, 1 };

        // ---- ① 超上限 → 明确拒绝，原因里带算子名与上限 ----
        {
            AnalysisRequest req;
            InputRef in;
            in.run = run_id;
            in.channel = 0;
            in.start = 0;
            in.count = 2000001;
            req.inputs.push_back(in);
            req.operator_id = "decomp.emd.all";
            req.options.input_policy = InputPolicy::kRejectIfExceeds;
            const SubmitOutcome out = analysis.submit(req, TaskClass::kInteractive);
            check(!out.ok, "SC-05①：超过 max_samples 的请求被拒");
            check(out.error.code == submit_code::kCapabilityExceeded,
                  "SC-05①：原因是 capability_exceeded（不是 invalid_request）");
            check(out.error.message_zh.find("2000000") != std::string::npos
                          || out.error.detail.find("2000000") != std::string::npos,
                  "SC-05①：原因里写明了上限值 2000000");
            check(out.error.message_zh.find("decomp.emd.all") != std::string::npos
                          || out.error.detail.find("decomp.emd.all") != std::string::npos,
                  "SC-05①：原因里写明了算子名");
        }

        // ---- ② max_samples == 0：允许，但必须留痕（不得当无穷大） ----
        //
        // 断言读的是 `code == "input_policy_warning"` **且** `detail` 里带
        // `no_declared_cap`：`86c8c56`（2026-11-05）把诊断码从 `rd.warn` 这个
        // **运行时值**改成稳定的 `input_policy_warning`，具体原因挪进 detail。
        // 只查 detail 里的字符串会永远数不到（`count_of` 比对的是 `Entry::code`，
        // 见 `Ports.cpp:133`）——旧版本就是这么红的。
        // 两段一起查还多锁住一件事：**code 稳定**（可聚合）而**原因可见**（可排查）。
        const auto count_no_declared_cap = [&diag]() {
            std::size_t n = 0;
            for (const auto &e : diag.entries()) {
                if (e.code == "input_policy_warning" && e.detail == "no_declared_cap") {
                    ++n;
                }
            }
            return n;
        };
        {
            const std::size_t diag_before = count_no_declared_cap();
            AnalysisRequest req;
            InputRef in;
            in.run = run_id;
            in.channel = 0;
            in.start = 0;
            in.count = 4096;
            req.inputs.push_back(in);
            req.operator_id = "spectrum.bode";
            req.options.input_policy = InputPolicy::kRejectIfExceeds;
            const SubmitOutcome out = analysis.submit(req, TaskClass::kInteractive);
            check(out.ok, "SC-05②：未声明上限的算子放行");
            if (out.ok) {
                check(out.task.ranges.size() == 1 && out.task.ranges[0].cap_samples == 0,
                      "SC-05②：区间里如实记着 cap_samples == 0");
                check(out.task.ranges[0].decision == "as_requested",
                      "SC-05②：decision 是 as_requested");
            }
            check(count_no_declared_cap() > diag_before,
                  "SC-05②：留了 no_declared_cap "
                  "警告（code=input_policy_warning，不是静默当无穷大）");
        }

        // ---- ③ kFirstN：少算必须写进结果元数据 ----
        {
            AnalysisRequest req;
            InputRef in;
            in.run = run_id;
            in.channel = 0;
            in.start = 0;
            in.count = 7680000;
            req.inputs.push_back(in);
            req.operator_id = "decomp.emd.all";
            req.options.input_policy = InputPolicy::kFirstN;
            const SubmitOutcome out = analysis.submit(req, TaskClass::kInteractive);
            check(out.ok, "SC-05③：kFirstN 策略下 7,680,000 点被接受");
            if (out.ok && !out.task.ranges.empty()) {
                const InputRange &r = out.task.ranges[0];
                check(r.decision == "first_n", "SC-05③：decision == first_n");
                check(r.analysed_count == 2000000,
                      "SC-05③：analysed_count == 上限 2000000（不是 7680000）");
                check(r.original_count == 7680000,
                      "SC-05③：original_count == 7680000（用户能看出只算了前 N 个）");
                check(r.analysed_count != r.requested_span,
                      "SC-05③：analysed_count 与 requested_span 不同——「少算」是可见的");
            }
        }

        // ---- ④ 全局不变式：要么算全，要么标注 ----
        //
        // 这条是 SC-05 真正的价值：它不需要任何特定用例就能判死"既不拒绝
        // 也不标注就少算"。M5 的每条成功提交都必须满足它。
        {
            struct Case
            {
                const char *op;
                std::uint64_t count;
                InputPolicy policy;
            };
            const Case cases[4] = {
                { "decomp.emd.all", 4096, InputPolicy::kRejectIfExceeds },
                { "decomp.emd.all", 2000000, InputPolicy::kRejectIfExceeds },
                { "spectrum.bode", 7680000, InputPolicy::kAsRequested },
                { "decomp.emd.all", 7680000, InputPolicy::kFirstN },
            };
            bool invariant = true;
            for (const Case &c : cases) {
                AnalysisRequest req;
                InputRef in;
                in.run = run_id;
                in.channel = 0;
                in.start = 0;
                in.count = c.count;
                req.inputs.push_back(in);
                req.operator_id = c.op;
                req.options.input_policy = c.policy;
                const SubmitOutcome out = analysis.submit(req, TaskClass::kInteractive);
                if (!out.ok) {
                    continue; // 拒绝也是一种"没有静默少算"
                }
                for (const InputRange &r : out.task.ranges) {
                    const bool counted_all = r.analysed_count == r.requested_span;
                    const bool marked = r.decision != "as_requested";
                    if (!counted_all && !marked) {
                        invariant = false;
                        std::printf("       违反：op=%s count=%llu analysed=%llu span=%llu\n", c.op,
                                    static_cast<unsigned long long>(c.count),
                                    static_cast<unsigned long long>(r.analysed_count),
                                    static_cast<unsigned long long>(r.requested_span));
                    }
                }
            }
            check(invariant, "SC-05④：任何成功提交都满足「算全」或「标注」之一");
        }
    }

    // ================================================================= SC-06
    //
    // 文件变化 / 读失败 / 四种损坏文件。旧系统用 `CreationTime` 判重、异常路径
    // 不释放 reader（`DataAnalyse.cs:332-337` 跳过 `DWCloseDataFile/DWDeInit`）。
    {
        const std::string dir = join(work_dir, "sc06");
        check(ensure_dirs(dir), "SC-06：工作目录可用");

        // ---- ① 同路径换内容 → 身份必须变 ----
        {
            const std::string path = join(dir, "same_path.dxd");
            check(copy_prefix(sample_path, path, std::uint64_t{ 1024 } * 1024),
                  "SC-06①：先放一份 1 MiB 文件");
            FileStat s1;
            std::string e1;
            probe.stat_file(path, &s1, &e1);
            const DiscoveryKey k1 = make_discovery_key("run:scenario", canonicalize_path(path),
                                                       s1.size, s1.mtime_unix_ns);

            // 换成不同长度、不同内容的文件（模拟"同名文件被替换"）。
            check(copy_prefix(sample_path, path, std::uint64_t{ 2 } * 1024 * 1024),
                  "SC-06①：同路径换成 2 MiB 文件");
            FileStat s2;
            std::string e2;
            probe.stat_file(path, &s2, &e2);
            const DiscoveryKey k2 = make_discovery_key("run:scenario", canonicalize_path(path),
                                                       s2.size, s2.mtime_unix_ns);

            check(!k1.same_file_as(k2), "SC-06①：size 变化 → DiscoveryKey 视为新文件");
            check(k1.str() != k2.str(), "SC-06①：key.str() 逐字符不同");

            // `SeenSet` 不得把新身份当成"已处理"（旧系统复用旧 TestRun）。
            SeenSet seen;
            seen.mark_processed(k1);
            check(seen.stage_of(k1) == AdmissionStage::kProcessed, "SC-06①：旧身份记为 kProcessed");
            check(seen.stage_of(k2) != AdmissionStage::kProcessed,
                  "SC-06①：新身份不是 kProcessed（不会复用旧 TestRun）");
        }

        // ---- ③ 四种损坏文件：全部失败、不崩溃、不产出 ParsedRun ----
        {
            struct Bad
            {
                const char *name;
                const char *what;
            };
            const Bad bads[4] = {
                { "zero_bytes.dxd", "0 字节" },
                { "lfs_pointer.dxd", "只有 130 B 的 LFS 指针" },
                { "head_zeroed.dxd", "头部 512 B 清零" },
                { "bad_magic.dxd", "魔数改坏" },
            };

            // 0 字节
            write_bytes(join(dir, bads[0].name), "", 0);
            // LFS 指针（真实形态：version + oid + size 三行）
            {
                const char *ptr =
                        "version https://git-lfs.github.com/spec/v1\n"
                        "oid "
                        "sha256:335a374f00000000000000000000000000000000000000000000000000000000\n"
                        "size 109086208\n";
                write_bytes(join(dir, bads[1].name), ptr, std::strlen(ptr));
            }
            // 头部 512 B 清零（其余保持真数据）
            {
                const std::string p = join(dir, bads[2].name);
                copy_prefix(sample_path, p, std::uint64_t{ 1024 } * 1024);
                std::vector<char> zeros(512, 0);
                std::FILE *f = std::fopen(p.c_str(), "r+b");
                if (f != nullptr) {
                    std::fwrite(zeros.data(), 1, zeros.size(), f);
                    std::fclose(f);
                }
            }
            // 魔数改坏：整份 4 KiB 都填 0xFF
            {
                std::vector<char> junk(4096, static_cast<char>(0xFF));
                write_bytes(join(dir, bads[3].name), junk.data(), junk.size());
            }

            bool all_present = true;
            for (const Bad &b : bads) {
                FileStat st;
                std::string err;
                if (!probe.stat_file(join(dir, b.name), &st, &err) || !st.exists) {
                    all_present = false;
                }
            }
            check(all_present, "SC-06③：四种损坏文件已就位");

            std::size_t failed = 0;
            std::size_t explained = 0;
            for (const Bad &b : bads) {
                const std::string p = join(dir, b.name);
                FileStat st;
                std::string err;
                probe.stat_file(p, &st, &err);
                FileIdentity id;
                id.key = make_discovery_key("run:scenario", canonicalize_path(p), st.size,
                                            st.mtime_unix_ns);
                id.frozen_at_unix_ns = st.mtime_unix_ns;

                const std::uint64_t parsed_before = ingestion.parsed_files();
                IngestOutcome out = ingestion.ingest(id);
                if (!out.ok) {
                    ++failed;
                    if (has_explanation(out.failure)) {
                        ++explained;
                    }
                } else {
                    std::printf("       %s（%s）居然解析成功了\n", b.name, b.what);
                }
                if (ingestion.parsed_files() != parsed_before && out.ok) {
                    // 成功才会增加；这里只是确认计数与结果一致。
                }
            }
            check(failed == 4, "SC-06③：四种损坏文件全部解析失败（没有崩溃、没有部分结果）");
            check(explained == 4, "SC-06③：每个失败都带中文原因（诊断不缺席）");
        }

        // ---- ② 读失败路径不得泄漏 reader ----
        //
        // 这一段在整轮结束时由 F-05 的配平断言兜底；这里额外断言"损坏文件
        // 那一批也没有留下打开的 reader"。真读失败（拔目录/关句柄）需要
        // 注入故障，S2 用损坏文件覆盖"SDK 报错"这条路径。
        {
            const std::uint64_t o = counters.opened.load() - opened0;
            const std::uint64_t c = counters.closed.load() - closed0;
            check(o == c, "SC-06②：到目前为止 opened == closed（损坏文件没有泄漏 reader）");
        }
    }

    // ================= F-05：整轮结束必须配平 =================
    {
        const std::uint64_t opened = counters.opened.load() - opened0;
        const std::uint64_t closed = counters.closed.load() - closed0;
        check(opened == closed, "F-05：整轮 Δopened == Δclosed");
        check(counters.close_without_open.load() == 0, "F-05：没有「关闭未打开」的调用");
        std::printf("[INFO] opened=%llu closed=%llu\n", static_cast<unsigned long long>(opened),
                    static_cast<unsigned long long>(closed));
    }

    evidence.set_failures(failures);
    if (failures != 0) {
        std::printf("\n%d 条断言失败\n", failures);
        return 1;
    }
    std::printf("\n全部通过\n");
    return 0;
}
