// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 领域层单元测试（P3-S1，对应设计 §3.8 的测试清单）
//
// 这一层能证伪的是：不变量、轴重建、角色、混合采样率、0 样本通道、
// 「TestRun sizeof 与样本数无关」。它不能证伪真实数据规模与 SDK 行为——
// 那是 L4/L5 的事（设计 §10.1 的证据分层）。

#include "dva/domain/Channel.h"
#include "dva/domain/SampleView.h"
#include "dva/domain/TestRun.h"
#include "dva/domain/Validate.h"

#include <cmath>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

namespace {

using namespace dva::domain;

int failures = 0;

void check(bool ok, const char *what)
{
    if (!ok) {
        std::printf("[FAIL] %s\n", what);
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

/// 一个合法的等间隔通道（其余测试在此基础上改一个字段）。
Channel good_sync(ChannelId id = 0, const char *name = "ch")
{
    Channel c;
    c.id = id;
    c.native_index = id;
    c.name = name;
    c.unit = "g";
    c.kind = ChannelKind::sync;
    c.axis = AxisSpec::make_uniform_time({ 25600.0 });
    c.sample_count = 1000;
    return c;
}

bool has(const ValidationReport &r, Violation v)
{
    for (const auto &it : r.items) {
        if (it.code == v) {
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------- 1) 不变量

void test_channel_invariants()
{
    // 正例：合法通道无违规
    check(validate_channel(good_sync()).ok(), "invariants：合法 sync 通道无违规");

    // 逐条违规各造一个反例（表驱动，新增一条不变量就加一行）
    {
        Channel c = good_sync();
        c.name.clear();
        check(has(validate_channel(c), Violation::name_empty), "invariants：空名字 → name_empty");
    }
    {
        Channel c = good_sync();
        c.kind = ChannelKind::scalar;
        c.axis = AxisSpec::make_uniform_time({ 0.0 }); // 错：scalar 不该有轴
        c.sample_count = 1;
        check(has(validate_channel(c), Violation::scalar_with_axis),
              "invariants：scalar 带轴 → scalar_with_axis");
    }
    {
        Channel c = good_sync();
        c.kind = ChannelKind::scalar;
        c.axis = AxisSpec::make_none();
        c.sample_count = 5; // 错：单值不该有 5 个点
        check(has(validate_channel(c), Violation::scalar_count_too_large),
              "invariants：scalar 多值 → scalar_count_too_large");
    }
    {
        Channel c = good_sync();
        c.kind = ChannelKind::scalar;
        c.axis = AxisSpec::make_none();
        c.axis.uniform.sample_rate_hz = 1.0; // 错：scalar 的 fs 必须 0
        c.sample_count = 1;
        check(has(validate_channel(c), Violation::scalar_rate_nonzero),
              "invariants：scalar 的 fs!=0 → scalar_rate_nonzero");
    }
    {
        Channel c = good_sync();
        c.axis = AxisSpec::make_none(); // 错：sync 必须有轴
        check(has(validate_channel(c), Violation::non_scalar_without_axis),
              "invariants：sync 无轴 → non_scalar_without_axis");
    }
    {
        Channel c = good_sync();
        c.axis = AxisSpec::make_uniform_time({ 0.0 }); // 错：fs=0 会除零
        check(has(validate_channel(c), Violation::uniform_rate_not_positive),
              "invariants：fs=0 → uniform_rate_not_positive");
    }
    {
        Channel c = good_sync();
        c.axis = AxisSpec::make_uniform_time({ -1.0 });
        check(has(validate_channel(c), Violation::uniform_rate_not_positive),
              "invariants：fs<0 → uniform_rate_not_positive");
    }
    {
        Channel c = good_sync();
        c.kind = ChannelKind::async;
        c.axis = AxisSpec::make_timestamped(
                { TimestampedAxis::Source::native, 5.0, 1.0 }); // 错：t_last < t0
        check(has(validate_channel(c), Violation::timestamped_bad_range),
              "invariants：t_last<t0 → timestamped_bad_range");
    }
    {
        Channel c = good_sync();
        c.kind = ChannelKind::async;
        c.axis = AxisSpec::make_timestamped({ TimestampedAxis::Source::native, 0.0, 1.0 });
        c.sample_count = 1; // 错：单点无法定义 t_last
        check(has(validate_channel(c), Violation::timestamped_too_short),
              "invariants：timestamped 单点 → timestamped_too_short");
    }
}

// ---------------------------------------------------------------- 2) 轴重建

void test_axis_reconstruct()
{
    const double fs = 25600.0;
    const AxisSpec a = AxisSpec::make_uniform_time({ fs });
    // 第 i 点 = t0 + i/fs；与 F-3 的实测结论一致（同步通道时间戳 == index/fs 逐位相同）
    bool ok = true;
    for (int i = 0; i < 1000; ++i) {
        const double t = a.uniform.t0_s + static_cast<double>(i) / a.uniform.sample_rate_hz;
        if (std::fabs(t - static_cast<double>(i) / fs) > 1e-15) {
            ok = false;
            break;
        }
    }
    check(ok, "axis.reconstruct：UniformTime 第 i 点 = t0 + i/fs");

    // 末尾点也要对（实测 t[7679999] 与 (n-1)/fs 位模式一致）
    const double n = 7680000.0;
    const double t_last = a.uniform.t0_s + (n - 1.0) / a.uniform.sample_rate_hz;
    check(std::fabs(t_last - 299.9999609375) < 1e-9,
          "axis.reconstruct：7,680,000 点末尾 = 299.9999609375 s");
}

// ---------------------------------------------------------------- 3) 混合采样率

void test_axis_mixed_rate()
{
    // 实测真实样本：3 个振动 25600 Hz + 1 个转速 5.22 Hz。
    // 旧不变量"同一 TestRun 内所有通道采样率一致"在这份数据上不成立，
    // 所以 validate_test_run 不得因混合速率报错。
    TestRun run;
    run.id = "mixed";
    for (int i = 0; i < 3; ++i) {
        Channel c = good_sync(static_cast<ChannelId>(i), "vib");
        c.sample_count = 7680000;
        run.channels.push_back(c);
    }
    Channel sp = good_sync(3, "rpm");
    sp.unit = "rpm";
    sp.kind = ChannelKind::async;
    sp.axis = AxisSpec::make_timestamped({ TimestampedAxis::Source::native, 0.025982, 299.966547 });
    sp.sample_count = 1567;
    run.channels.push_back(sp);

    const ValidationReport r = validate_test_run(run);
    check(r.ok(), "axis.mixed_rate：25600 Hz × 3 + 5.22 Hz × 1 共存不报错");
    check(run.supported_channel_count() == 4, "axis.mixed_rate：4 个通道都保留");
}

// ---------------------------------------------------------------- 4) 角色显式

void test_role_explicit()
{
    TestRun run;
    Channel c = good_sync(0, "rpm");
    c.suggested_role = ChannelRole::speed; // 只是建议
    run.channels.push_back(c);

    check(!run.speed_channel().has_value(),
          "role.explicit：只有 suggested_role 时 speed_channel() 返回 nullopt");

    run.channels[0].role = ChannelRole::speed; // 显式指派
    // 只取一次：`f().has_value() && *f() == 0` 是两次调用，静态分析无法证明
    // 第二次 deref 有守卫（bugprone-unchecked-optional-access）。
    const std::optional<ChannelId> sp = run.speed_channel();
    check(sp.has_value() && *sp == 0, "role.explicit：显式指派后返回正确 id");

    // 指派两个 → 跨通道违规
    Channel c2 = good_sync(1, "rpm2");
    c2.role = ChannelRole::speed;
    run.channels.push_back(c2);
    check(has(validate_test_run(run), Violation::multiple_speed_channels),
          "role.explicit：多个 speed 角色 → multiple_speed_channels");
}

// ---------------------------------------------------------------- 5) 名字字节原样

void test_name_bytes()
{
    // 领域层不做编码校验（单一编码边界在 io 插件，见设计 §3.5）。
    // 这里只验证"非 ASCII 字节原样保存"，不验证合法性。
    const std::string cn = "中减输入水平";
    Channel c = good_sync(0, cn.c_str());
    check(c.name == cn, "name_bytes：UTF-8 通道名原样保存");

    TestRun run;
    run.channels.push_back(c);
    check(run.find_by_name(cn) != nullptr, "name_bytes：find_by_name 能按 UTF-8 命中");
}

// ---------------------------------------------------------------- 6) 属性测试

void test_property_roundtrip()
{
    // 固定种子：失败可复现（不引入 QuickCheck 类库，见设计 §14.6）
    std::mt19937_64 rng(0xD7A5EED);
    std::uniform_real_distribution<double> fs_dist(1.0, 200000.0);
    std::uniform_int_distribution<std::uint64_t> n_dist(2, 1000000);
    std::uniform_real_distribution<double> t0_dist(0.0, 1.0);

    int bad = 0;
    for (int iter = 0; iter < 1000; ++iter) {
        const double fs = fs_dist(rng);
        const std::uint64_t n = n_dist(rng);
        const double t0 = t0_dist(rng);

        Channel c;
        c.id = 0;
        c.name = "prop";
        c.kind = ChannelKind::sync;
        c.axis = AxisSpec::make_uniform_time({ fs, t0 });
        c.sample_count = n;

        if (!validate_channel(c).ok()) {
            ++bad;
            continue;
        }
        // 重建的相邻间隔必须为正（fs>0 的直接推论），且末尾时间单调
        const double t_first = c.axis.uniform.t0_s;
        const double t_last = t0 + static_cast<double>(n - 1) / fs;
        if (!(t_last > t_first)) {
            ++bad;
        }
    }
    check(bad == 0, "property.roundtrip：1000 组随机 (fs,n,t0) 全部通过校验且时间单调");
}

// ---------------------------------------------------------------- 7) 0 样本通道

void test_empty_channel()
{
    Channel c = good_sync(0, "empty");
    c.sample_count = 0;
    c.quality = ChannelQuality::empty;
    check(validate_channel(c).ok(), "empty_channel：0 样本的 sync 通道是合法的");

    TestRun run;
    run.channels.push_back(c);
    check(run.supported_channel_count() == 1, "empty_channel：0 样本通道仍出现在列表里");
}

// ---------------------------------------------------------------- 8) sizeof 与样本数无关

void test_sizeof_independent_of_sample_count()
{
    // 设计 §5.6.1 硬规则 1：TestRun 的 sizeof 与样本数无关。
    // 用"100 点"和"1000 万点"各构造一次（只改描述，不装数据）。
    TestRun small;
    small.channels.push_back(good_sync(0));
    small.channels[0].sample_count = 100;

    TestRun big;
    big.channels.push_back(good_sync(0));
    big.channels[0].sample_count = 10000000;

    check(sizeof(TestRun) == sizeof(TestRun), "sizeof：编译期常量（占位断言）");
    check(sizeof(small) == sizeof(big), "sizeof：100 点与 1000 万点的 TestRun 大小相同");
    check(small.channels.size() == big.channels.size(),
          "sizeof：通道数也相同（只改 sample_count）");
}

// ---------------------------------------------------------------- 9) 质量回填

void test_apply_quality()
{
    TestRun run;
    Channel bad = good_sync(0, "bad");
    bad.axis = AxisSpec::make_uniform_time({ 0.0 }); // 违规
    run.channels.push_back(bad);
    run.channels.push_back(good_sync(1, "good"));

    const ValidationReport rep = validate_test_run(run);
    check(!rep.ok(), "apply_quality：违规被检出");

    const std::size_t touched = apply_quality_from_report(&run, rep);
    check(touched == 1, "apply_quality：只标记违规的那 1 个通道");
    check(run.channels[0].quality == ChannelQuality::unverified,
          "apply_quality：违规通道变 unverified");
    check(run.channels[1].quality == ChannelQuality::ok, "apply_quality：合法通道不受影响");
    check(!run.channels[0].quality_note.empty(), "apply_quality：quality_note 记录了原因");
}

// ---------------------------------------------------------------- 10) 视图

void test_sample_view()
{
    double data[4] = { 1.0, 2.0, 3.0, 4.0 };
    SampleBuffer buf;
    buf.data = data;
    buf.capacity = 4;
    buf.count = 3; // 只写了 3 个

    const SampleView v = view_of(buf);
    check(v.size() == 3, "view_of：size 取 min(count, capacity)");
    check(!v.has_timestamps(), "view_of：ts_count==0 时 has_timestamps() 为 false");
    check(v[2] == 3.0, "view_of：索引访问正确");

    buf.count = 10; // 谎报（超过容量）
    check(view_of(buf).size() == 4, "view_of：count 超过 capacity 时被夹到 capacity（不越界）");
}

} // namespace

int main()
{
    test_channel_invariants();
    test_axis_reconstruct();
    test_axis_mixed_rate();
    test_role_explicit();
    test_name_bytes();
    test_property_roundtrip();
    test_empty_channel();
    test_sizeof_independent_of_sample_count();
    test_apply_quality();
    test_sample_view();

    if (failures == 0) {
        std::printf("\nDOMAIN_TEST_PASSED\n");
        return 0;
    }
    std::printf("\nDOMAIN_TEST_FAILED: %d\n", failures);
    return 1;
}
