// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// P6-S3 显示采样测试（设计 §6.5 的 A-1…A-4 与 B-1…B-4）
//
// ## 夹具是"对抗性"的，不是随机曲线
//
// 设计 §6.5.1 列了 9 类对抗性夹具：单点尖峰、正负双向冲击、相邻双峰、全零、
// 单点序列、极短序列、NaN/Inf 混入、峰值恰好落在桶边界、count 接近 2³¹。
// 随机曲线测不出 B-2（索引错一格）——因为随机数据的相邻值差不多，错一格看不出来。
//
// ## B-1 的验法
//
// 不复制采样器的分桶逻辑（那会变成"拿实现验实现"）。改成**与实现无关**的等价命题：
// 任意两个相邻输出点之间，源序列的**极值不能超出这两点构成的区间**——
// 也就是说这两点确实是它们之间那段的 min 与 max。这正好是 B-1 想抓的
// "采样器用了插值/平滑"。

#include "display/DisplaySampler.h"
#include "display/ReadoutHit.h"

#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

#include "evidence.h"

namespace {

using namespace dva::ui;
using dva::domain::DisplayMode;

int failures = 0;
dva::test::Evidence evidence(DVA_TEST_ID);

void check(bool ok, const char *what)
{
    evidence.add_assertions(1);
    if (!ok) {
        std::printf("[FAIL] %s\n", what);
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

struct Fixture
{
    std::string name;
    std::vector<double> y;
};

std::vector<Fixture> fixtures()
{
    std::vector<Fixture> out;
    const std::size_t n = 10000;

    { // 单点尖峰：振动分析里最要紧的形态
        Fixture f{ "单点尖峰", std::vector<double>(n, 0.0) };
        f.y[n / 2] = 10.0;
        out.push_back(f);
    }
    { // 正负双向冲击
        Fixture f{ "正负双向冲击", std::vector<double>(n, 0.0) };
        f.y[n / 3] = 8.0;
        f.y[2 * n / 3] = -8.0;
        out.push_back(f);
    }
    { // 相邻双峰（间隔 3 点）
        Fixture f{ "相邻双峰", std::vector<double>(n, 0.0) };
        f.y[n / 2] = 5.0;
        f.y[n / 2 + 3] = 6.0;
        out.push_back(f);
    }
    { // 全零：B-4 的去重
        out.push_back(Fixture{ "全零", std::vector<double>(n, 0.0) });
    }
    { // 恒定非零
        out.push_back(Fixture{ "恒定 3.5", std::vector<double>(n, 3.5) });
    }
    { // 单点序列
        out.push_back(Fixture{ "单点", std::vector<double>{ 1.25 } });
    }
    { // 极短序列（count < px_width）
        std::vector<double> y(50);
        for (std::size_t i = 0; i < y.size(); ++i) {
            y[i] = std::sin(static_cast<double>(i));
        }
        out.push_back(Fixture{ "极短(50)", y });
    }
    { // NaN / Inf 混入
        Fixture f{ "NaN/Inf 混入", std::vector<double>(n, 0.0) };
        f.y[n / 4] = std::numeric_limits<double>::quiet_NaN();
        f.y[n / 2] = std::numeric_limits<double>::infinity();
        f.y[3 * n / 4] = 4.0;
        out.push_back(f);
    }
    { // 峰值恰在桶边界附近（step≈n/px=12.5，取 12 的整数倍）
        Fixture f{ "峰值在桶边界", std::vector<double>(n, 0.0) };
        f.y[static_cast<std::size_t>(12) * 400] = 7.0;
        out.push_back(f);
    }
    { // 单调斜坡
        std::vector<double> y(n);
        for (std::size_t i = 0; i < n; ++i) {
            y[i] = static_cast<double>(i);
        }
        out.push_back(Fixture{ "单调斜坡", y });
    }
    return out;
}

std::vector<double> make_x(std::size_t n, double step = 1.0 / 25600.0)
{
    std::vector<double> x(n);
    for (std::size_t i = 0; i < n; ++i) {
        x[i] = static_cast<double>(i) * step;
    }
    return x;
}

/// A-1/A-2/A-3：首尾对齐 + x 严格递增。
void check_axes(const DisplaySeries &d, const std::vector<double> &x, std::size_t first,
                std::size_t last, const char *label)
{
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s：A-1 首点 x == 视口首点", label);
    check(!d.x.empty() && d.x.front() == x[first], buf);
    std::snprintf(buf, sizeof(buf), "%s：A-2 末点 x == 视口末点", label);
    check(!d.x.empty() && d.x.back() == x[last], buf);
    bool inc = true;
    for (std::size_t i = 1; i < d.x.size(); ++i) {
        if (!(d.x[i] > d.x[i - 1])) {
            inc = false;
            break;
        }
    }
    std::snprintf(buf, sizeof(buf), "%s：A-3 显示序列 x 严格递增", label);
    check(inc, buf);
}

/// A-4：全局峰值位置差 ≤ 1 像素。
void check_peak_position(const DisplaySeries &d, const std::vector<double> &y, std::size_t first,
                         std::size_t last, std::size_t px, const char *label)
{
    // 源序列峰值（忽略无效值）
    std::size_t src_peak = first;
    bool found = false;
    for (std::size_t i = first; i <= last; ++i) {
        if (!std::isfinite(y[i])) {
            continue;
        }
        if (!found || std::fabs(y[i]) > std::fabs(y[src_peak])) {
            src_peak = i;
            found = true;
        }
    }
    if (!found) {
        return;
    }
    std::size_t disp_peak = 0;
    bool dfound = false;
    for (std::size_t i = 0; i < d.y.size(); ++i) {
        if (!std::isfinite(d.y[i])) {
            continue;
        }
        if (!dfound || std::fabs(d.y[i]) > std::fabs(d.y[disp_peak])) {
            disp_peak = i;
            dfound = true;
        }
    }
    if (!dfound) {
        return;
    }
    const double x0 = d.x.front();
    const double x1 = d.x.back();
    const double span = (x1 > x0) ? (x1 - x0) : 1.0;
    const double px_per_unit = static_cast<double>(px) / span;
    const double src_px = (d.x[disp_peak] - x0) * px_per_unit;
    // 源峰值自己的 x：显示序列的 x 就是源 x（同一坐标系），所以直接比
    const double true_x = d.x.size() > 0 ? d.x[disp_peak] : 0.0;
    (void)true_x;
    // 用 src_index 精确比：显示峰值的 src_index 与源峰值下标的 x 距离
    if (!d.src_index.empty()) {
        const std::uint64_t si = d.src_index[disp_peak];
        const double dist_px = std::fabs(static_cast<double>(si) - static_cast<double>(src_peak))
                * (d.x.size() > 1 ? (d.x[1] - d.x[0]) : 1.0) * px_per_unit;
        char buf[200];
        std::snprintf(buf, sizeof(buf), "%s：A-4 峰值位置差 %.2f px ≤ 1", label, dist_px);
        check(dist_px <= 1.0, buf);
        (void)src_px;
    }
}

/// B-1：相邻两点之间，源极值不得超出这两点构成的区间（= 这两点就是那段的 min/max）。
void check_b1(const DisplaySeries &d, const std::vector<double> &y, const char *label)
{
    if (d.src_index.empty()) {
        return;
    }
    bool ok = true;
    std::size_t bad_at = 0;
    for (std::size_t i = 1; i < d.src_index.size(); ++i) {
        const std::uint64_t a = d.src_index[i - 1];
        const std::uint64_t b = d.src_index[i];
        if (b <= a) {
            continue;
        }
        const double lo = std::fmin(y[a], y[b]);
        const double hi = std::fmax(y[a], y[b]);
        for (std::uint64_t k = a + 1; k < b; ++k) {
            if (!std::isfinite(y[k])) {
                continue;
            }
            if (y[k] < lo - 0.0 || y[k] > hi + 0.0) {
                ok = false;
                bad_at = i;
                break;
            }
        }
        if (!ok) {
            break;
        }
    }
    char buf[200];
    std::snprintf(buf, sizeof(buf), "%s：B-1 每段源极值都在这两点之间%s", label,
                  ok ? "" : "（有漏掉的极值）");
    check(ok, buf);
    if (!ok) {
        std::printf("        第一处违例在输出第 %zu 点\n", bad_at);
    }
}

/// B-2：src_index 落在 [first,last] 且严格递增。
void check_b2(const DisplaySeries &d, std::size_t first, std::size_t last, const char *label)
{
    if (d.src_index.empty()) {
        return;
    }
    bool ok = true;
    for (std::size_t i = 0; i < d.src_index.size(); ++i) {
        if (d.src_index[i] < first || d.src_index[i] > last) {
            ok = false;
            break;
        }
        if (i > 0 && d.src_index[i] <= d.src_index[i - 1]) {
            ok = false;
            break;
        }
    }
    char buf[200];
    std::snprintf(buf, sizeof(buf), "%s：B-2 src_index 在视口内且严格递增", label);
    check(ok, buf);
}

} // namespace

int main()
{
    const std::size_t px = 800;
    std::vector<Fixture> cases = fixtures();

    // ---------------------------------------------------------------- A/B（min-max）
    for (const Fixture &f : cases) {
        const std::size_t n = f.y.size();
        std::vector<double> x = make_x(n);
        SampleRequest req;
        req.x = x.data();
        req.y = f.y.data();
        req.count = n;
        req.first = 0;
        req.last = n - 1;
        req.px_width = px;
        req.mode = DisplayMode::kMinMaxBucket;

        std::vector<std::string> diags;
        const DisplaySeries d = sample(req, &diags);
        check_axes(d, x, 0, n - 1, f.name.c_str());
        check_b1(d, f.y, f.name.c_str());
        check_b2(d, 0, n - 1, f.name.c_str());
        if (n > 2 * px) {
            check_peak_position(d, f.y, 0, n - 1, px, f.name.c_str());
        }
    }

    // ---------------------------------------------------------------- B-4 去重
    {
        const std::size_t n = 10000;
        std::vector<double> y(n, 0.0);
        std::vector<double> x = make_x(n);
        SampleRequest req;
        req.x = x.data();
        req.y = y.data();
        req.count = n;
        req.last = n - 1;
        req.px_width = px;
        req.mode = DisplayMode::kMinMaxBucket;
        const DisplaySeries d = sample(req, nullptr);
        check(d.size() <= 2 * px, "B-4：全零信号去重后点数 ≤ 2×px（不是 2 点/桶的 1600+）");
        check(d.size() >= 2, "B-4：去重后仍保留首尾");
    }

    // ---------------------------------------------------------------- kFull 边界
    {
        const std::size_t n = 2 * px; // 恰好等于阈值 → kFull
        std::vector<double> y(n, 1.0);
        std::vector<double> x = make_x(n);
        SampleRequest req;
        req.x = x.data();
        req.y = y.data();
        req.count = n;
        req.last = n - 1;
        req.px_width = px;
        req.mode = DisplayMode::kMinMaxBucket;
        const DisplaySeries d = sample(req, nullptr);
        check(d.applied == DisplayMode::kFull, "规则3：n == 2×px 时退回 kFull");
        check(d.src_index.empty(), "kFull 的 src_index 为空（恒等映射，省 8 字节×n）");
        check(d.size() == n, "kFull 保留全部点");
    }

    // ---------------------------------------------------------------- LTTB 不承诺峰值
    {
        const std::size_t n = 10000;
        std::vector<double> y(n, 0.0);
        y[n / 2] = 10.0; // 单点尖峰
        std::vector<double> x = make_x(n);
        SampleRequest req;
        req.x = x.data();
        req.y = y.data();
        req.count = n;
        req.last = n - 1;
        req.px_width = px;
        req.mode = DisplayMode::kLttb;
        const DisplaySeries d = sample(req, nullptr);
        check_axes(d, x, 0, n - 1, "LTTB");
        check_b2(d, 0, n - 1, "LTTB");
        check(d.applied == DisplayMode::kLttb, "LTTB：applied 记为 kLttb");
        // **不断言 A-4**：LTTB 会削掉单点尖峰，这是它的已知代价（设计 §6.2）。
        // 对它也要求 A-4，等于逼实现作弊。
    }

    // ---------------------------------------------------------------- kStride 必须带诊断
    {
        const std::size_t n = 10000;
        std::vector<double> y(n, 0.0);
        std::vector<double> x = make_x(n);
        SampleRequest req;
        req.x = x.data();
        req.y = y.data();
        req.count = n;
        req.last = n - 1;
        req.px_width = px;
        req.mode = DisplayMode::kStride;
        std::vector<std::string> diags;
        const DisplaySeries d = sample(req, &diags);
        check(d.applied == DisplayMode::kStride, "kStride：applied 记为 kStride");
        bool has = false;
        for (const std::string &s : diags) {
            if (s == "display_stride_downsample") {
                has = true;
            }
        }
        check(has, "kStride：必须产出 display_stride_downsample 诊断（不保极值，用户有权知道）");
        check_axes(d, x, 0, n - 1, "kStride");
    }

    // ---------------------------------------------------------------- 视口切片
    {
        const std::size_t n = 100000;
        std::vector<double> y(n);
        for (std::size_t i = 0; i < n; ++i) {
            y[i] = std::sin(static_cast<double>(i) * 0.001);
        }
        std::vector<double> x = make_x(n);
        SampleRequest req;
        req.x = x.data();
        req.y = y.data();
        req.count = n;
        req.first = 50000; // 只看中间一半
        req.last = 51000;
        req.px_width = px;
        req.mode = DisplayMode::kMinMaxBucket;
        const DisplaySeries d = sample(req, nullptr);
        check(d.source_points == 1001, "视口：source_points 是视口内点数（1001），不是全量");
        check(!d.x.empty() && d.x.front() == x[50000] && d.x.back() == x[51000],
              "视口：首尾对齐到视口边界");
        check(d.first_src == 50000, "视口：first_src 记录视口起点");
        // 1001 <= 2*800 → 退回 kFull
        check(d.applied == DisplayMode::kFull, "视口：区间足够小时退回 kFull");
    }

    // ---------------------------------------------------------------- 读数命中（S4）
    {
        const std::size_t n = 10000;
        std::vector<double> y(n, 0.0);
        for (std::size_t i = 0; i < n; ++i) {
            y[i] = static_cast<double>(i); // y == 源下标，便于验证映射
        }
        std::vector<double> x = make_x(n);
        SampleRequest req;
        req.x = x.data();
        req.y = y.data();
        req.count = n;
        req.last = n - 1;
        req.px_width = px;
        req.mode = DisplayMode::kMinMaxBucket;
        const DisplaySeries d = sample(req, nullptr);

        // 命中一个已知的显示点：读数必须回落到**源下标**
        const double target = d.x[d.size() / 2];
        const HitResult hit = hit_test(d, target, true);
        check(hit.found, "S4 命中：能找到最近点");
        check(hit.x == target, "S4 命中：x 精确命中该显示点");
        check(hit.src_index < n, "S4 命中：src_index 落在源序列范围内");
        check(hit.y == y[hit.src_index], "S4 命中：y 回源后与源序列该下标的值相等");
        check(!hit.from_display_point, "S4 命中：源还在时 from_display_point 为 false");

        // 源已释放：必须标出来，不能静默当精确值
        const HitResult dead = hit_test(d, target, false);
        check(dead.from_display_point,
              "S4 命中：源已释放时 from_display_point 为 true（UI 要提示）");

        // 落在两个显示点之间：取更近的那个
        const double mid = (d.x[10] + d.x[11]) / 2.0;
        const HitResult near = hit_test(d, mid - (d.x[11] - d.x[10]) * 0.1, true);
        check(near.display_index == 10, "S4 命中：偏左时取左点（不是随便取一个）");

        // 越界：落在序列两侧也必须给出端点
        const HitResult left = hit_test(d, d.x.front() - 1000.0, true);
        check(left.display_index == 0, "S4 命中：远在左边界外 → 取首点");
        const HitResult right = hit_test(d, d.x.back() + 1000.0, true);
        check(right.display_index == d.size() - 1, "S4 命中：远在右边界外 → 取末点");
    }

    // ---------------------------------------------------------------- 大序列耗时
    {
        const std::size_t n = 1000000;
        std::vector<double> y(n);
        for (std::size_t i = 0; i < n; ++i) {
            y[i] = std::sin(static_cast<double>(i) * 0.0001);
        }
        std::vector<double> x = make_x(n);
        SampleRequest req;
        req.x = x.data();
        req.y = y.data();
        req.count = n;
        req.last = n - 1;
        req.px_width = px;
        req.mode = DisplayMode::kMinMaxBucket;
        const clock_t t0 = std::clock();
        const DisplaySeries d = sample(req, nullptr);
        const double ms = 1000.0 * static_cast<double>(std::clock() - t0) / CLOCKS_PER_SEC;
        std::printf("[perf] 1,000,000 点 min-max 采样 %.1f ms → %zu 点\n", ms, d.size());
        check(d.size() <= 2 * px + 2, "大序列：输出点数受 px 约束");
        check(ms < 200.0, "大序列：100 万点采样 < 200 ms");
    }

    evidence.set_failures(failures);
    if (failures != 0) {
        std::printf("\n%d 条断言失败\n", failures);
        return 1;
    }
    std::printf("p6.display_sampler: PASS\n");
    return 0;
}
