// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// reader 适配器：一文件一实例、RAII 关闭、F-05 计数（P5-S2-01）
//
// ## F-05 为什么必须由适配器自己数
//
// 附录 B 表 B-7 的缺陷是"异常路径不调 `DWCloseDataFile`"（`DataAnalyse.cs:332-337`）。
// 它的症状是**没有症状**：解析照样返回结果、日志没有一行异常、逐条断言全绿，
// 只是 SDK 的 8 个 reader 槽位一个个被占掉，第 9 个文件开始永远打不开。
// 这种缺陷只有"打开次数 vs 关闭次数"能发现，所以计数器在生产方（适配器）里，
// 不在测试里——测试只能数到自己主动调的那几次，"以为不用关"的那条路径恰好漏掉。
//
// 本文件每个用例都套一层 `CaseGuard`：进用例记一次快照，出用例断言
// `Δopened == Δclosed`。这就是 F-05 的原话"打开/关闭计数在每个用例结束时相等"，
// 而不是"整轮跑完相等"——后者会让一个用例的泄漏被另一个用例的干净抵消。
//
// ## 这一层为什么是 `dxd` 标签
//
// `.dxd` 无法合成（SDK 只读不写），所以本测试只在"有插件 + 有 SDK + 有样本"
// 的机器上跑；缺任一项返回 77（ctest 的真 SKIP），不是"打印 [SKIP] 然后返回 0"
// ——后者在 ctest 眼里就是 Passed，于是没有 SDK 的机器会把数据层报成绿。
//
// DVA_MUTATION：
//   * 把 `close()` 里的 `opened_ = false` 删掉 → "重复 close 只计一次"变红
//     （第二次 close 会再 ++closed，Δ 不等）；
//   * 把 `~PluginTestDataReader` 里的 `close()` 删掉 → "析构不关即泄漏"那一格变红
//     （Δopened=1、Δclosed=0）；
//   * 把 `open()` 成功后的 `opened.fetch_add` 删掉 → 所有 CaseGuard 反向变红
//     （Δopened=0 而 Δclosed=1）；
//   * 把异步通道缺 ts 缓冲时的 `buffer_too_small` 改成继续读 → "原子失败"变红
//     （插件会回 BUFFER_TOO_SMALL，但适配器会把它当"读了 0 点"而返回 ok）。

#include "adapters/reader.h"

#include "dva/application/ports/ReaderFactory.h"
#include "dva/bridge/PluginHost.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "evidence.h"

namespace {

using dva::application::reader_lifecycle_counters;
using dva::application::ReaderLifecycleCounters;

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

/// ctest 的真 SKIP 码（见 `dxd/io_dxd_smoke.cpp` 的同名常量注释）。
constexpr int kSkip = 77;

/// F-05 的机器判据：一个用例结束时 `Δopened == Δclosed`。
///
/// 用析构而不是在每个用例末尾手写断言：手写会漏（尤其是提前 `return` 的分支），
/// 而漏掉的恰好是出错路径——F-05 要防的就是出错路径。
class CaseGuard
{
public:
    CaseGuard(const char *name) : name_(name)
    {
        const ReaderLifecycleCounters &c = reader_lifecycle_counters();
        opened0_ = c.opened.load();
        closed0_ = c.closed.load();
    }

    ~CaseGuard()
    {
        const ReaderLifecycleCounters &c = reader_lifecycle_counters();
        const std::uint64_t d_open = c.opened.load() - opened0_;
        const std::uint64_t d_close = c.closed.load() - closed0_;
        if (d_open != d_close) {
            std::printf("[FAIL] F-05「%s」：打开 %llu 次、关闭 %llu 次（差 %lld）\n", name_,
                        static_cast<unsigned long long>(d_open),
                        static_cast<unsigned long long>(d_close),
                        static_cast<long long>(d_open) - static_cast<long long>(d_close));
            ++failures;
            return;
        }
        std::printf("[PASS] F-05「%s」：打开/关闭各 %llu 次\n", name_,
                    static_cast<unsigned long long>(d_open));
    }

private:
    const char *name_;
    std::uint64_t opened0_ = 0;
    std::uint64_t closed0_ = 0;
};

/// 把端口句柄取回具体类型，只为读**诊断性**访问器（文件级采样率、原生通道数）。
///
/// 业务代码**不得**这么做：`IReaderFactory::create` 返回的是端口，
/// 应用层只知道端口（`domain/Ports.h` 的分层理由）。这里能 `dynamic_cast`
/// 是因为测试本来就跨层——它要断言"适配器翻译得对"，而翻译结果只在具体类型上。
dva::app::PluginTestDataReader *as_plugin(dva::domain::ITestDataReader *r)
{
    return dynamic_cast<dva::app::PluginTestDataReader *>(r);
}

} // namespace

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 3) {
        std::printf("用法：%s <io.dxd 插件路径> <样本.dxd 路径>\n", argv[0]);
        evidence.add_skipped(1); // 跳过必须记账：skipped>0 → not_run，不得写成 pass
        return 2;
    }
    const std::string plugin_path = argv[1];
    const std::string sample_path = argv[2];

    // ---- 用例 0：没有插件时工厂必须给出可显示的原因，且**不**造 reader ----
    //
    // 这一格不需要 SDK，所以放在最前面：它保证"工厂失败"这条路径在任何机器上
    // 都被执行过。如果只在有 SDK 的机器上测成功路径，`from_host` 的失败分支
    // 就永远没有证据。
    {
        CaseGuard guard("工厂：空宿主");
        dva::bridge::plugin_host empty_host;
        std::string err;
        auto missing = dva::app::PluginReaderFactory::from_host(empty_host, &err);
        check(missing == nullptr, "空宿主里找不到 io.dxd → 返回 nullptr");
        check(!err.empty(), "空宿主 → 给出非空原因（不是静默 nullptr）");
    }

    dva::bridge::plugin_host host;
    const dva::bridge::load_result lr = host.load(plugin_path);
    if (!lr.ok) {
        std::printf("[SKIP] 无法加载 io.dxd 插件：%s\n", lr.error.c_str());
        evidence.add_skipped(1); // 跳过必须记账：skipped>0 → not_run，不得写成 pass
        return kSkip;
    }

    std::string err;
    auto factory = dva::app::PluginReaderFactory::from_host(host, &err);
    if (factory == nullptr) {
        std::printf("[FAIL] 加载成功却找不到 io.dxd：%s\n", err.c_str());
        return 1;
    }

    {
        CaseGuard guard("工厂可用性");
        std::string why;
        check(factory->available(&why), "工厂报告可用（插件处于 ready）");
    }

    // ---- 用例 1：probe 不计数、open 才计数 ----
    {
        CaseGuard guard("probe 与 open");
        auto reader = factory->create(sample_path);
        check(reader != nullptr, "create 返回非空 reader");

        dva::domain::SourceRef src;
        src.path = sample_path;
        std::string why;
        const dva::domain::ReaderProbe probe = reader->probe(src, &why);
        if (!probe.can_open) {
            std::printf("[SKIP] SDK 不可用：%s\n", probe.reason.c_str());
            evidence.add_skipped(1); // 跳过必须记账：skipped>0 → not_run，不得写成 pass
            return kSkip;
        }
        check(probe.format == "dxd", "probe：format == dxd");
        check(!probe.sdk_version.empty(), "probe：sdk_version 非空");
        check(reader_lifecycle_counters().opened.load() == 0,
              "probe 不增加 opened（探测不是会话）");

        dva::domain::OpenOptions opt;
        const dva::domain::OpenResult opened = reader->open(src, opt);
        check(opened.ok, "open：成功");
        check(opened.error.empty(), "open：成功时无错误文本");
        check(opened.run.channels.size() == 4, "open：4 个通道（3 振动 + 1 转速）");
        auto *impl = as_plugin(reader.get());
        check(impl != nullptr, "create 返回的确实是 PluginTestDataReader");
        if (impl != nullptr) {
            check(std::fabs(impl->file_sample_rate() - 25600.0) < 1e-9,
                  "open：文件采样率精确 25600.0（REC-03 的前置）");
            check(impl->native_channel_count() == 4, "open：原生通道数 4");
        }
        check(reader_lifecycle_counters().opened.load() == 1, "open 后 opened == 1");

        // 重复 open 必须被宿主侧拦住（契约 §3.2：Open 上重复调用非法）。
        const dva::domain::OpenResult again = reader->open(src, opt);
        check(!again.ok, "重复 open 被拒");
        check(reader_lifecycle_counters().opened.load() == 1, "重复 open 不再计 opened");

        reader->close();
        check(reader_lifecycle_counters().closed.load() == 1, "close 后 closed == 1");

        // 幂等：再 close 一次不得再计数（否则 `opened - closed` 会变负）。
        reader->close();
        check(reader_lifecycle_counters().closed.load() == 1, "重复 close 只计一次");
    }

    // ---- 用例 2：读同步通道（无时间戳）与异步通道（必须带时间戳） ----
    {
        CaseGuard guard("读样本");
        auto reader = factory->create(sample_path);
        dva::domain::SourceRef src;
        src.path = sample_path;
        dva::domain::OpenOptions opt;
        const dva::domain::OpenResult opened = reader->open(src, opt);
        if (!opened.ok) {
            std::printf("[SKIP] 打不开样本：%s\n", opened.error.c_str());
            evidence.add_skipped(1); // 跳过必须记账：skipped>0 → not_run，不得写成 pass
            return kSkip;
        }
        check(opened.run.channels.size() == 4, "通道表 4 条");

        // 同步通道：缓冲只要样本
        std::vector<double> buf(10, -12345.0);
        dva::domain::SampleBuffer sb;
        sb.data = buf.data();
        sb.capacity = buf.size();
        const dva::domain::ReadResult r0 = reader->read_samples(0, 0, 10, &sb);
        check(r0.ok, "read：ch0 读 10 点 OK");
        check(r0.count == 10, "read：ch0 实际 10 点");
        check(buf[0] != -12345.0, "read：ch0 样本确实写入（不是哨兵残留）");

        // 异步通道：不带 ts 缓冲 → 原子失败（不是"读了 0 点当成功"）
        std::vector<double> only_data(10, -12345.0);
        dva::domain::SampleBuffer no_ts;
        no_ts.data = only_data.data();
        no_ts.capacity = only_data.size();
        const dva::domain::ReadResult rbad = reader->read_samples(3, 0, 10, &no_ts);
        check(!rbad.ok, "read：异步通道缺时间戳缓冲 → 失败");
        check(rbad.buffer_too_small, "read：缺 ts 缓冲报 buffer_too_small（原子失败）");
        check(only_data[0] == -12345.0, "read：原子失败时样本缓冲一个字节没动");

        // 异步通道：带 ts 缓冲 → OK 且 ts 回填
        std::vector<double> data(10, -12345.0);
        std::vector<double> ts(10, -12345.0);
        dva::domain::SampleBuffer with_ts;
        with_ts.data = data.data();
        with_ts.capacity = data.size();
        with_ts.ts_s = ts.data();
        with_ts.ts_capacity = ts.size();
        const dva::domain::ReadResult r3 = reader->read_samples(3, 0, 10, &with_ts);
        check(r3.ok, "read：ch3（异步）读 10 点 OK");
        check(r3.count == 10, "read：ch3 实际 10 点");
        check(with_ts.ts_count == 10, "read：ch3 回填 10 个时间戳");
        check(ts[0] != -12345.0, "read：ch3 时间戳确实写入");

        // 尾部越界 → PARTIAL（读多少算多少，且如实标 partial）
        std::vector<double> tail(10, -12345.0);
        dva::domain::SampleBuffer sb_tail;
        sb_tail.data = tail.data();
        sb_tail.capacity = tail.size();
        const dva::domain::ReadResult rp = reader->read_samples(0, 7679995, 10, &sb_tail);
        check(rp.ok, "read：ch0 尾部读 OK");
        check(rp.partial, "read：ch0 尾部标 partial（少读就是少读）");
        check(rp.count == 5, "read：ch0 尾部实际 5 点");

        // 通道越界与 count==0 必须在宿主侧被拒（契约 §5.4.2）
        const dva::domain::ReadResult rch = reader->read_samples(99, 0, 1, &sb);
        check(!rch.ok, "read：通道下标越界被拒");
        const dva::domain::ReadResult rzero = reader->read_samples(0, 0, 0, &sb);
        check(!rzero.ok, "read：count == 0 被拒");
    }

    // ---- 用例 3：close 后可重开（契约 §3.1 的 Closed → Open 边） ----
    {
        CaseGuard guard("关闭后重开");
        auto reader = factory->create(sample_path);
        dva::domain::SourceRef src;
        src.path = sample_path;
        dva::domain::OpenOptions opt;
        check(reader->open(src, opt).ok, "第一次 open OK");
        reader->close();
        const dva::domain::OpenResult second = reader->open(src, opt);
        check(second.ok, "close 后重开 OK（会话可复用）");
        check(second.run.channels.size() == 4, "重开后通道表仍然 4 条");
    }

    // ---- 用例 4：析构必须关（RAII） ----
    //
    // 这一格刻意**不**显式 close：如果析构不关，CaseGuard 会报 Δopened=1、Δclosed=0。
    {
        CaseGuard guard("析构兜底关闭");
        {
            auto reader = factory->create(sample_path);
            dva::domain::SourceRef src;
            src.path = sample_path;
            dva::domain::OpenOptions opt;
            check(reader->open(src, opt).ok, "打开后不显式 close，交给析构");
            check(reader_lifecycle_counters().leak() > 0, "此刻确实有未关闭的会话");
        }
        check(reader_lifecycle_counters().leak() == 0, "析构后泄漏归零");
    }

    // ---- 收尾：整轮不得留下任何未关闭会话 ----
    check(reader_lifecycle_counters().leak() == 0, "全部用例结束后 leak() == 0");
    check(reader_lifecycle_counters().close_without_open.load() == 0,
          "没有任何「未打开就 close」的调用");

    evidence.set_failures(failures);
    if (failures != 0) {
        std::printf("\n%d 条断言失败\n", failures);
        return 1;
    }
    std::printf("\n全部通过\n");
    return 0;
}
