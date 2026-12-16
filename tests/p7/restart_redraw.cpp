// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 重启后"能重绘"（P7-A2.5-5 的最后一格 / T-STORE-038）
//
// ## 这一格补的是什么
//
// `p7.restart_write` / `p7.restart_read` 已经证明：写进库的结果，换一个进程读回来
// **逐字节相等**。但"载荷还在"不等于"图能画出来"——中间还隔着
//
//     库里的 `OutputDesc`（axis / unit / dims / data）
//       → `ops/plot-bindings.json` 的绑定（产品用的那一份，不是测试里抄的）
//       → `build_plot_spec` 的不变量校验（I-1…I-11）
//       → Qwt 离屏渲染
//
// 这条用例把这段接上：**从库里读出来的结果，用产品的绑定表，真的渲染出一张非空图**。
// 它是 `p7.store_query`（查得到）与 `p9.vertical_slice`（算得出、画得出）之间缺的那一段。
//
// ## 为什么不用真 `.dxd`
//
// 这条判据的对象是"库 → 图"这一段，输入从哪来不影响结论；而真 `.dxd` 要走 io 插件 +
// 引擎，会把"这一段坏了"和"引擎没配好"混成同一个红。合成结果**按 `spectrum.bode`
// 的真实形状**造（4 路输出：freq/mag_db/phase_deg/diagnostics，前两路 2049 点），
// 绑定表是产品那份，所以形状对不上会当场红——这正是要钉的。
//
// ## 需要 UI 构建树
//
// `PlotSpecBuilder` / 渲染器要 Qt + Qwt，所以只在 `DVA_BUILD_UI=ON` 的构建里注册
// （`tests/CMakeLists.txt` 的 Qt 块）。headless 的 CI 默认 job 不跑它，这是能力边界，
// 不是遗漏——`p7.restart_read` 在 headless 里已经覆盖了"数据还在"。
//
// ## DVA_MUTATION
//
//   * 把某一路的 `unit` 清空 → **「单位逐路读回」红**（实测 1 条）。
//     **不是** `build_plot_spec` 报错：Builder 有 `unit_from_binding` 兜底
//     （`PlotSpecBuilder.cpp:309`，结果没带单位就取绑定表期望值并 warn），
//     所以这一格必须由「库 → 读回」这段自己钉，不能指望 Builder；
//   * 渲染完把图 `fill(Qt::white)` → **「图不是空白」红**（唯一颜色数 = 1）；
//   * 把 axis 从 `frequency` 改成 `uniform_time` → `build_plot_spec` 报轴 kind 不匹配。

#include "plot_bindings.h"
#include "store_bootstrap.h"

#include "dva/application/Result.h"
#include "dva/domain/Axis.h"
#include "dva/store/Database.h"
#include "dva/ui/PlotBindingTable.h"
#include "dva/ui/PlotRendererRegistry.h"
#include "dva/ui/PlotSpecBuilder.h"
#include "dva/ui/PlotTheme.h"

#include "evidence.h"

#include <QApplication>
#include <QDir>
#include <QImage>
#include <QString>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace {

dva::test::Evidence evidence(DVA_TEST_ID);

int g_failures = 0;
int g_assertions = 0;

void check(bool ok, const char *what, const std::string &detail = std::string())
{
    evidence.add_assertions(1);
    ++g_assertions;
    if (ok) {
        std::printf("  [ok]   %s\n", what);
        return;
    }
    ++g_failures;
    std::printf("  [FAIL] %s%s%s\n", what, detail.empty() ? "" : " — ", detail.c_str());
}

std::string read_file(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return {};
    }
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

/// 造一份**与 `spectrum.bode` 同形**的结果：4 路输出，前三路 2049 点。
dva::application::AnalysisResult make_result()
{
    using dva::application::AnalysisResult;
    using dva::application::OutputDesc;

    dva::domain::FrequencyAxis freq;
    freq.f_min_hz = 0.0;
    freq.f_max_hz = 12800.0;
    freq.bins = 2049;
    freq.resolution_hz = 6.25;
    const dva::domain::AxisSpec axis = dva::domain::AxisSpec::make_frequency(freq);

    const std::size_t n = 2049;
    AnalysisResult r;
    r.result_id = 1;
    r.task_id = 1;
    r.request_id = 1;
    r.channel_id = 0;
    r.op_id = "spectrum.bode";
    r.op_version = "0.1.0-p4";
    r.engine_id = "org.dva.engine.m2c";
    r.engine_version = "0.1.0-p4";
    r.terminal_state = dva::application::TaskState::kSucceeded;
    r.quality = dva::domain::QualityLevel::kExact;
    r.started_unix_ms = 1000;
    r.finished_unix_ms = 1100;

    const auto add = [&r, &axis, n](const char *unit, bool unknown, int kind) {
        OutputDesc o;
        o.unit = unit;
        o.unit_unknown = unknown;
        o.axis = axis;
        o.dims = { n };
        o.data.resize(n);
        for (std::size_t i = 0; i < n; ++i) {
            const double t = static_cast<double>(i) / static_cast<double>(n);
            if (kind == 0) {
                o.data[i] = t * 12800.0; // 频率轴
            } else if (kind == 1) {
                o.data[i] = -60.0 + 40.0 * std::sin(t * 12.0); // 幅值（dB）
            } else {
                o.data[i] = 180.0 * std::sin(t * 6.0); // 相位（deg）
            }
        }
        r.outputs.push_back(std::move(o));
    };
    add("Hz", false, 0);
    add("dB", false, 1);
    add("deg", false, 2);
    // 第 4 路是诊断文本（0 元素）——`spectrum.bode` 的真实形态，也是 A2.5-3 照出
    // "空 payload_rel 被当成缺失"的那一路。它不进绑定表（`ignore: ["diagnostics"]`）。
    {
        OutputDesc o;
        o.unit_unknown = true;
        o.axis = axis;
        o.dims = { 0 };
        r.outputs.push_back(std::move(o));
    }
    return r;
}

} // namespace

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("== p7.restart_redraw（库 → 绑定表 → spec → 离屏渲染）\n");

    if (argc < 2) {
        std::printf("用法：%s <结果目录>\n", argv[0]);
        return 1;
    }
    const std::string result_dir = argv[1];

    QApplication app(argc, argv);

    // 每次从空目录开始：`commit` 用的是 `ON CONFLICT DO NOTHING`，目录里若已有
    // 同号结果，这次写入会**返回成功但一行没写**，而后面 `query(1)` 读到的是旧行。
    {
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::u8path(result_dir), ec);
    }

    // ---- ① 写：一个新库 + 一条结果 ----------------------------------------
    {
        dva::app::StoreBootstrapReport report;
        auto boot = dva::app::StoreBootstrap::open(result_dir, &report);
        check(boot != nullptr, "结果库打开", report.code + " / " + report.detail);
        if (boot == nullptr) {
            evidence.set_failures(g_failures);
            evidence.finish();
            return 1;
        }
        const dva::application::AnalysisResult written = make_result();
        std::string err;
        check(boot->results().commit(written, &err), "结果落库", err);
        check(boot->db().last_changes() >= 0, "commit 之后连接仍可用");
    } // boot 析构 = 关库

    // ---- ② 重启：新 bootstrap（新连接）读回 --------------------------------
    dva::app::StoreBootstrapReport again;
    std::unique_ptr<dva::app::StoreBootstrap> boot =
            dva::app::StoreBootstrap::open(result_dir, &again);
    check(boot != nullptr && !again.created, "重新打开同一个库（不是新建）",
          again.code + " / " + again.detail);
    if (boot == nullptr) {
        evidence.set_failures(g_failures);
        evidence.finish();
        return 1;
    }

    dva::application::AnalysisResult back;
    check(boot->results().query(1, &back), "重启后读回这条结果");
    check(back.outputs.size() == 4, "4 路输出", std::to_string(back.outputs.size()));
    if (back.outputs.size() != 4) {
        evidence.set_failures(g_failures);
        evidence.finish();
        return 1;
    }
    check(back.outputs[0].unit == "Hz" && back.outputs[1].unit == "dB"
                  && back.outputs[2].unit == "deg",
          "单位逐路读回（G12）",
          back.outputs[0].unit + "/" + back.outputs[1].unit + "/" + back.outputs[2].unit);
    check(back.outputs[0].axis.kind == dva::domain::AxisSpec::Kind::frequency,
          "轴 kind 读回为 frequency");
    check(back.outputs[0].data.size() == 2049 && back.outputs[1].data.size() == 2049,
          "点数读回（2049）");

    // ---- ③ 用**产品那份**绑定表造 spec ------------------------------------
    const std::string bindings_text = read_file("ops/plot-bindings.json");
    const std::string catalog_text = read_file("ops/catalog.json");
    check(!bindings_text.empty() && !catalog_text.empty(),
          "读到 ops/plot-bindings.json 与 ops/catalog.json（工作目录应是 dva/）");
    if (bindings_text.empty() || catalog_text.empty()) {
        evidence.add_skipped(1);
        evidence.set_failures(g_failures);
        evidence.finish();
        return 77;
    }

    dva::ui::PlotBindingTable table;
    std::string bind_err;
    check(dva::app::load_bindings(bindings_text, catalog_text, &table, &bind_err), "绑定表解析",
          bind_err);
    const dva::ui::PlotBinding *binding = table.find("spectrum.bode");
    check(binding != nullptr, "绑定表里有 spectrum.bode");
    if (binding == nullptr) {
        evidence.set_failures(g_failures);
        evidence.finish();
        return 1;
    }

    auto shared = std::make_shared<const dva::application::AnalysisResult>(std::move(back));
    const dva::ui::BuildResult built = dva::ui::build_plot_spec(shared, *binding);
    check(built.ok, "build_plot_spec 成功",
          built.ok ? std::string()
                   : (built.diagnostics.empty() ? "无诊断" : built.diagnostics[0].code));
    if (!built.ok) {
        evidence.set_failures(g_failures);
        evidence.finish();
        return 1;
    }
    check(built.spec.header.panels.size() == 2, "两个面板（幅值 / 相位）",
          std::to_string(built.spec.header.panels.size()));

    // ---- ④ 离屏渲染，且**不是空白图** ------------------------------------
    dva::ui::PlotRendererRegistry registry;
    for (auto &r : dva::ui::make_builtin_renderers()) {
        registry.add(std::move(r));
    }
    const int panels = static_cast<int>(built.spec.header.panels.size());
    const int cols = std::max<int>(1, static_cast<int>(built.spec.header.layout.cols));
    const int rows = (panels + cols - 1) / cols;
    QImage image(1280, 340 * rows, QImage::Format_ARGB32_Premultiplied);
    std::vector<dva::domain::PlotDiagnostic> diags;
    QString render_err;
    const bool rendered =
            registry.render(built.spec, dva::ui::PlotTheme::light(), &image, &diags, &render_err);
    check(rendered && !image.isNull(), "Qwt 离屏渲染成功", render_err.toStdString());

    if (rendered && !image.isNull()) {
        // 空白图的判据是**唯一颜色数**，不是文件大小：一张纯白 PNG 压缩后也很小，
        // 而"画了东西"至少要有背景 + 轴线 + 曲线三种颜色。
        std::set<QRgb> colors;
        for (int y = 0; y < image.height() && colors.size() < 64; ++y) {
            for (int x = 0; x < image.width() && colors.size() < 64; ++x) {
                colors.insert(image.pixel(x, y));
            }
        }
        check(colors.size() > 4, "图不是空白（唯一颜色数 > 4）",
              std::to_string(colors.size()) + " 种颜色");

        const QString out = QDir::tempPath() + QStringLiteral("/p7_restart_redraw.png");
        check(image.save(out), "PNG 落盘", out.toStdString());
        std::ifstream png(out.toStdString(), std::ios::binary | std::ios::ate);
        const auto size = png ? static_cast<long>(png.tellg()) : 0L;
        check(size > 1024, "PNG 大于 1 KB", std::to_string(size) + " B");
    }

    evidence.set_failures(g_failures);
    evidence.finish();
    if (g_failures != 0) {
        std::printf("p7.restart_redraw: FAIL: %d / %d 条\n", g_failures, g_assertions);
        return 1;
    }
    std::printf("p7.restart_redraw: PASS（%d 条断言）\n", g_assertions);
    return 0;
}
