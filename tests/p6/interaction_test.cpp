// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// P6-S4 生命周期测试（设计 §9.3.3 的 7 条）
//
// ## 为什么这七条比"widget() 返回非空"有价值
//
// 后者连"能嵌入"都证明不了。真正会崩的是顺序：页面先死、host 先死、
// 结果被换掉、两个 host 共享一个结果。这些在真实页面里天天发生，
// 而在"跑一次看看"里永远碰不到。
//
// ## 覆盖情况（诚实标注）
//
// | # | 场景 | 本测试 |
// |---|---|---|
// | 1 | 创建→嵌入→更新→销毁 | ✅ |
// | 2 | 页面先销毁（host 还在） | ✅ `kHostInvalid` |
// | 3 | host 先销毁（控件还在） | ✅ 1b 节在极坐标上直接断言（`QPointer` 过期）。**此前是"由所有权模型保证、不另测"——而 `QwtPolarHost` 恰恰漏了析构，模型保证归零，缺陷就从这条缝里漏了出来**（2026-11-10） |
// | 4 | 任务未结束时销毁页面 | ⚠️ 同上：handler 是 host 的成员，host 死了就不存在回调对象 |
// | 5 | 图谱替换时释放旧载荷 | ✅ `weak_ptr` 过期 |
// | 6 | 缩放过程中替换数据 | ✅ 新载荷生效 |
// | 7 | 两个 host 共享同一结果，销毁其一 | ✅ 另一个仍可导出 |
//
// ## DVA_MUTATION（改哪一行会红）
//
// 悬浮读数那一节是 2026-11-09 补的（用户反馈"三处图谱都没有 x/y 读数"），
// 每条判据都做过变异证明：
//
// | 变异 | 变红的断言 |
// |---|---|
// | 删掉 `rebuild()` 折线路径末尾的 `attach_interaction()` | 「根因：折线图装了交互」1 条 |
// | `PlotHoverReadout::eventFilter` 不再理会 `MouseMove` | 5 条（宿主 3 + 通道曲线 + 网格） |
// | `ChannelCurvesView::set_snapshot` 不建读数 | 「通道曲线：每张图都能悬浮读数」1 条 |
// | `CurvePanelGrid::set_grid` 不建读数 | 「在线分析网格：每格都能悬浮读数」1 条 |
// | `format_xy` 的 Y 改成 2 位小数 | 「读数格式」2 条 |
// | 映射改用 `xTop`/`yRight`（轴接反） | 「文本 = 该像素处 xBottom/yLeft 的数据坐标」1 条 |

#include "dva/ui/ChannelCurvesView.h"
#include "dva/ui/CurvePanelGrid.h"
#include "dva/ui/PlotRendererRegistry.h"
#include "dva/ui/PlotSpecBuilder.h"
#include "dva/ui/PlotSpecDigest.h"
#include "dva/ui/PlotThemeTokens.h"

#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QImage>
#include <QMouseEvent>
#include <QPointer>
#include <QScrollArea>
#include <QScrollBar>
#include <limits>

#include "QwtPlotHost.h"

#include "display/PlotHoverReadout.h"

#include <qwt_plot.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "evidence.h"

namespace {

using namespace dva;
using namespace dva::ui;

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

/// 造一个最小可用的结果 + 绑定（包络谱：单面板单系列，最省事）。
struct Fixture
{
    std::shared_ptr<application::AnalysisResult> result;
    PlotBinding binding;

    Fixture()
    {
        result = std::make_shared<application::AnalysisResult>();
        result->result_id = 1;
        result->task_id = 1;
        result->op_id = "spectrum.envelope";
        result->op_version = "1.0.0";
        result->engine_id = "test";
        result->input_fingerprint = "test:nohash";
        result->quality = domain::QualityLevel::kExact;
        result->outputs.resize(4);
        result->outputs[0].output_id = "freq";
        result->outputs[0].unit = "Hz";
        result->outputs[0].data.resize(5000);
        result->outputs[1].output_id = "mag";
        result->outputs[1].unit = "g";
        result->outputs[1].data.resize(5000);
        for (std::size_t i = 0; i < 5000; ++i) {
            result->outputs[0].data[i] = static_cast<double>(i);
            result->outputs[1].data[i] = std::sin(static_cast<double>(i) * 0.01);
        }
        result->outputs[2].output_id = "diagnostics";
        result->outputs[3].output_id = "extra";

        binding.op_id = "spectrum.envelope";
        binding.kind = domain::PlotKind::kEnvelope;
        binding.form = domain::RenderForm::kLine;
        binding.display = domain::DisplayMode::kMinMaxBucket;

        BindingClaim cx;
        cx.output = "freq";
        cx.output_index = 0;
        cx.role = "x";
        cx.axis = "frequency";
        cx.unit = "Hz";
        cx.label = "频率";
        binding.claims.push_back(cx);

        BindingClaim cy;
        cy.output = "mag";
        cy.output_index = 1;
        cy.role = "y";
        cy.panel = 0;
        cy.y_axis = 0;
        cy.unit = "g";
        cy.label = "幅值";
        binding.claims.push_back(cy);
    }
};

std::unique_ptr<IPlotHost> make_host(PlotRendererRegistry *registry); // 前向声明

/// 取**具体**宿主（`set_theme` / `render_to` / `set_render_budget_ms` 不在
/// `IPlotHost` 接口里——它们是测试钩子，不该为了测试把它们塞进公开接口）。
QwtPlotHost *make_qwt_host(PlotRendererRegistry *registry)
{
    return dynamic_cast<QwtPlotHost *>(make_host(registry).release());
}

std::unique_ptr<IPlotHost> make_host(PlotRendererRegistry *registry)
{
    IPlotRenderer *r = registry->find(domain::RenderForm::kLine);
    if (r == nullptr) {
        return nullptr;
    }
    return r->create_host(nullptr);
}

} // namespace

int main(int argc, char **argv)
{
    QApplication app(argc, argv);

    PlotRendererRegistry registry;
    for (auto &r : make_builtin_renderers()) {
        registry.add(std::move(r));
    }

    // ---------------------------------------------------------------- 1. 创建→更新→销毁
    {
        Fixture f;
        auto host = make_host(&registry);
        check(host != nullptr, "1：create_host 返回非空");
        check(host->widget() != nullptr, "1：widget() 非空");
        const BuildResult built = build_plot_spec(f.result, f.binding);
        check(built.ok, "1：PlotSpec 合法");
        const PlotUpdateResult r = host->set_spec(built.spec, 1);
        check(r.status == UpdateStatus::kApplied, "1：set_spec 生效");
        check(host->generation() == 1, "1：generation 递增");
        check(host->header().series.size() == 1, "1：header 可读");
        // 析构由作用域结束时发生
    }

    // ---------------------------------------------------------------- 2. 页面先销毁
    {
        Fixture f;
        auto host = make_host(&registry);
        const BuildResult built = build_plot_spec(f.result, f.binding);
        host->set_spec(built.spec, 1);
        QWidget *w = host->widget();
        delete w; // 页面先死
        const PlotUpdateResult r = host->set_spec(built.spec, 2);
        check(r.status == UpdateStatus::kHostInvalid,
              "2：控件销毁后 set_spec 返回 kHostInvalid（不崩溃、不静默成功）");
    }

    // ---------------------------------------------------------------- 1b. 极坐标宿主
    //
    // 2026-11-10 实测缺陷：`QwtPolarHost` 没有析构函数，`host_.reset()` 之后控件
    // 仍活着且可见——离线窗口"先开极坐标、再开别的图"时旧极坐标留在背景里。
    // 这一节把 L-1（host 拥有控件）与 L-3（控件的死亡要能感知）钉在极坐标上。
    {
        Fixture f;
        f.binding.form = domain::RenderForm::kPolar;
        f.binding.kind = domain::PlotKind::kPolar;
        const BuildResult built = build_plot_spec(f.result, f.binding);
        check(built.ok, "1b：极坐标 PlotSpec 合法");
        IPlotRenderer *r = registry.find(domain::RenderForm::kPolar);
        check(r != nullptr, "1b：注册表里有 kPolar 渲染器");
        if (r != nullptr && built.ok) {
            {
                std::unique_ptr<IPlotHost> host = r->create_host(nullptr);
                const PlotUpdateResult applied = host->set_spec(built.spec, 1);
                check(applied.status == UpdateStatus::kApplied, "1b：极坐标 set_spec 生效");
                QPointer<QWidget> w = host->widget();
                check(!w.isNull(), "1b：widget() 非空");
                host.reset();
                check(w.isNull(), "1b：host 析构 → 控件随之销毁（L-1，不留在窗口里当背景）");
            }
            {
                // 页面先死：控件被外部删除后，host 必须报失效而不是解引用悬空指针。
                std::unique_ptr<IPlotHost> host = r->create_host(nullptr);
                host->set_spec(built.spec, 1);
                delete host->widget();
                const PlotUpdateResult after = host->set_spec(built.spec, 2);
                check(after.status == UpdateStatus::kHostInvalid,
                      "1b：极坐标控件销毁后 set_spec 返回 kHostInvalid（L-3）");
                std::string err;
                ExportRequest req;
                req.width = 64;
                req.height = 64;
                req.path = QStringLiteral("p6_polar_after_delete.png");
                check(!host->export_image(req, &err), "1b：宿主失效后导出如实失败（不崩溃）");
            }
        }
    }

    // ---------------------------------------------------------------- 5. 替换时释放旧载荷
    {
        Fixture f;
        auto host = make_host(&registry);
        auto first = std::make_shared<application::AnalysisResult>(*f.result);
        std::weak_ptr<application::AnalysisResult> weak = first;
        BuildResult b1 = build_plot_spec(first, f.binding);
        host->set_spec(b1.spec, 1);
        check(!weak.expired(), "5：旧载荷此时仍被 host 持有");

        auto second = std::make_shared<application::AnalysisResult>(*f.result);
        second->outputs[1].data[0] = 42.0;
        BuildResult b2 = build_plot_spec(second, f.binding);
        host->set_spec(b2.spec, 2);
        b1.spec = PlotSpec{}; // 释放测试侧持有的那份
        first.reset();
        check(weak.expired(), "5：替换后旧 keep_alive 引用计数归零（旧载荷释放）");
        check(host->header().series.size() == 1, "5：新图不受影响");
    }

    // ---------------------------------------------------------------- 6. 替换数据（模拟缩放中换）
    {
        Fixture f;
        auto host = make_host(&registry);
        BuildResult b1 = build_plot_spec(f.result, f.binding);
        host->set_spec(b1.spec, 1);
        host->set_viewport(PlotViewport{ 0.0, 100.0, -1.0, 1.0, true });

        auto second = std::make_shared<application::AnalysisResult>(*f.result);
        for (double &v : second->outputs[1].data) {
            v = 7.0;
        }
        BuildResult b2 = build_plot_spec(second, f.binding);
        const PlotUpdateResult r = host->set_spec(b2.spec, 2);
        check(r.status == UpdateStatus::kApplied, "6：缩放进行中换数据仍然生效");
        // 新载荷的 y 全是 7：命中任意点都该读到 7
        check(host->header().runtime.size() >= 1, "6：运行时事实已回写（display_facts）");
        if (host->header().runtime.size() >= 1) {
            check(host->header().runtime[0].display.display_points > 0,
                  "6：display_points 有值（不是 0 的占位）");
        }
    }

    // ---------------------------------------------------------------- 7. 两个 host 共享结果
    {
        Fixture f;
        auto h1 = make_host(&registry);
        auto h2 = make_host(&registry);
        BuildResult b1 = build_plot_spec(f.result, f.binding);
        BuildResult b2 = build_plot_spec(f.result, f.binding);
        check(h1->set_spec(b1.spec, 1).status == UpdateStatus::kApplied, "7：host1 生效");
        check(h2->set_spec(b2.spec, 1).status == UpdateStatus::kApplied, "7：host2 生效");
        h1.reset(); // 销毁其一
        // 另一个仍能导出（说明它自己持有 keep_alive，没有被连坐）
        // 写临时目录：测试产物不该落在仓库根（第一版就是这么漏了一个未跟踪文件）。
        const QString out_path = QDir(QDir::tempPath()).filePath("p6_lifecycle_shared.png");
        const std::string out = out_path.toStdString();
        std::string err;
        const bool ok = h2->export_image(
                ExportRequest{ QString::fromStdString(out), 320, 200, 1.0, ExportFormat::kPng },
                &err);
        check(ok, "7：销毁另一个 host 后，这个仍能导出");
    }

    // ---------------------------------------------------------------- 能力协商
    {
        Fixture f;
        auto host = make_host(&registry);
        const InteractionFlags caps = host->supported();
        check((caps & static_cast<InteractionFlags>(InteractionFlag::kZoomRect)) != 0,
              "能力：声明了框选放大");
        check((caps & static_cast<InteractionFlags>(InteractionFlag::kCursorRead)) != 0,
              "能力：声明了读数");
        // 越界位被忽略（不静默接受）
        host->set_interaction(static_cast<InteractionFlags>(InteractionFlag::kRangeSelect));
        check((host->supported() & static_cast<InteractionFlags>(InteractionFlag::kRangeSelect))
                      == 0,
              "能力：kRangeSelect 不在声明集里（S4 未实现区间选择）");
    }

    // ---------------------------------------------------------------- 主题对比度（S5-04）
    //
    // **不是"设过了就算"**：断言的是 WCAG 对比度（文本 ≥ 4.5，曲线 ≥ 3.0）。
    // 暗色主题最容易犯的错是"深灰字配深灰底"——肉眼看着有字，实测对比度 1.2。
    {
        const auto rel_lum = [](const QColor &c) {
            const auto ch = [](double v) {
                v /= 255.0;
                return (v <= 0.03928) ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
            };
            return 0.2126 * ch(c.red()) + 0.7152 * ch(c.green()) + 0.0722 * ch(c.blue());
        };
        const auto contrast = [&rel_lum](const QColor &a, const QColor &b) {
            const double la = rel_lum(a);
            const double lb = rel_lum(b);
            const double hi = std::max(la, lb);
            const double lo = std::min(la, lb);
            return (hi + 0.05) / (lo + 0.05);
        };

        struct Named
        {
            const char *name;
            PlotTheme t;
        };
        const Named themes[] = { { "light", PlotTheme::light() },
                                 { "dark", PlotTheme::dark_theme() },
                                 { "high_contrast", PlotTheme::high_contrast() } };
        for (const Named &n : themes) {
            char buf[160];
            const double text = contrast(n.t.canvas, n.t.tick_text);
            std::snprintf(buf, sizeof(buf), "主题 %s：刻度文字对比度 %.2f ≥ 4.5", n.name, text);
            check(text >= 4.5, buf);

            const double title = contrast(n.t.canvas, n.t.title);
            std::snprintf(buf, sizeof(buf), "主题 %s：标题对比度 %.2f ≥ 4.5", n.name, title);
            check(title >= 4.5, buf);

            double worst = 99.0;
            for (const QColor &c : n.t.series) {
                worst = std::min(worst, contrast(n.t.canvas, c));
            }
            std::snprintf(buf, sizeof(buf), "主题 %s：8 个系列色最差对比度 %.2f ≥ 3.0", n.name,
                          worst);
            check(worst >= 3.0, buf);
        }
    }

    // ---------------------------------------------------------------- 剩下四个码（GATE-P6-08 抓出来的）
    //
    // 门禁 `--only diagnostics` 会比对"源码发出的码"与"测试提到的码"，
    // 这四条就是它第一次跑出来的缺口——**码发了、没人测**。
    {
        Fixture f;
        auto host = make_host(&registry);
        BuildResult b = build_plot_spec(f.result, f.binding);
        host->set_spec(b.spec, 5);
        // 过期更新 → spec_digest_mismatch（info，静默丢弃）
        const PlotUpdateResult stale = host->set_spec(b.spec, 1);
        check(stale.status == UpdateStatus::kStaleGeneration,
              "spec_digest_mismatch：序号倒退 → kStaleGeneration（不是 applied）");
        bool found = false;
        for (const auto &d : stale.diagnostics) {
            if (d.code == "spec_digest_mismatch") {
                found = true;
            }
        }
        check(found, "spec_digest_mismatch：诊断里带这个码");
    }
    {
        // decimated_for_display：源点数远大于显示点数时，host 要记一条 info
        Fixture f;
        f.result->outputs[1].data.resize(20000);
        for (std::size_t i = 0; i < 20000; ++i) {
            f.result->outputs[1].data[i] = std::sin(static_cast<double>(i) * 0.01);
        }
        f.result->outputs[0].data.resize(20000);
        for (std::size_t i = 0; i < 20000; ++i) {
            f.result->outputs[0].data[i] = static_cast<double>(i);
        }
        auto host = make_host(&registry);
        BuildResult b = build_plot_spec(f.result, f.binding);
        host->set_spec(b.spec, 1);
        bool found = false;
        for (const auto &d : host->header().trace.plot_diagnostics) {
            if (d.code == "decimated_for_display") {
                found = true;
            }
        }
        check(found, "decimated_for_display：采样后记一条 info（不伪报完整性）");
    }
    {
        // no_binding：claim 的输出下标越界 → Builder 报 no_binding
        Fixture f;
        f.binding.claims[0].output_index = 99;
        const BuildResult b = build_plot_spec(f.result, f.binding);
        bool found = false;
        for (const auto &d : b.diagnostics) {
            if (d.code == "no_binding") {
                found = true;
            }
        }
        check(found, "no_binding：claim 指向不存在的输出 → no_binding（不静默跳过）");
    }
    {
        // axis_shape_mismatch：x 与 y 长度不等（Builder 才知道长度）
        Fixture f;
        f.result->outputs[0].data.resize(100); // x 只有 100 点，y 有 5000
        const BuildResult b = build_plot_spec(f.result, f.binding);
        bool found = false;
        for (const auto &d : b.diagnostics) {
            if (d.code == "axis_shape_mismatch") {
                found = true;
            }
        }
        check(found, "axis_shape_mismatch：x 与 y 长度不等 → 专用码（不是笼统的契约错）");
    }

    // ---------------------------------------------------------------- I-8：spec_digest
    {
        Fixture f;
        const BuildResult b = build_plot_spec(f.result, f.binding);
        const std::string d1 = spec_digest(b.spec.header);
        const std::string d2 = spec_digest(b.spec.header);
        check(d1.size() == 64, "I-8：摘要 64 位十六进制（sha256）");
        check(d1 == d2, "I-8：同一份 Header 两次摘要相同（确定性）");

        // **C 区必须排除**：改 runtime（display_facts）不许改摘要
        PlotSpecHeader with_c = b.spec.header;
        with_c.theme_id = "dark";
        with_c.runtime.resize(3);
        with_c.runtime[0].display.display_points = 12345;
        with_c.runtime[0].source_complete = false;
        check(spec_digest(with_c) == d1,
              "I-8：改 C 区（runtime/theme_id）摘要**不变**——否则缩放一次就误判不一致");

        // 改 A 区必须改摘要
        PlotSpecHeader with_a = b.spec.header;
        with_a.title = "另一个标题";
        check(spec_digest(with_a) != d1, "I-8：改 A 区（title）摘要改变");
    }

    // ---------------------------------------------------------------- 令牌契约（T-VIEW-023）
    {
        ThemeTokens tk;
        tk.canvas = QColor(0x12, 0x34, 0x56);
        tk.text_primary = QColor(0xee, 0xee, 0xee);
        int fb = -1;
        const PlotTheme t = theme_from_tokens(tk, &fb);
        check(t.canvas == QColor(0x12, 0x34, 0x56), "令牌：canvas 覆盖生效");
        check(t.axis_title == QColor(0xee, 0xee, 0xee), "令牌：text_primary → axis_title");
        check(fb > 0, "令牌：缺失项被计数（不静默回落）");
    }
    {
        // **每个具名工厂都必须给出自己的 `id`，且两两不同。**
        // 这条断言的存在理由：`id` 有默认值 `"light"`，任何工厂漏设都不会报错，
        // 只会让 `theme_id_mismatch` 判据对着一个假名字通过——判据本身被静默架空。
        ThemeTokens tk_dark;
        tk_dark.dark = true;
        int fb2 = 0;
        QPalette pal;
        const PlotTheme all[] = { PlotTheme::light(),
                                  PlotTheme::dark_theme(),
                                  PlotTheme::high_contrast(),
                                  PlotTheme::from_palette(pal),
                                  theme_from_tokens(ThemeTokens{}, &fb2),
                                  theme_from_tokens(tk_dark, &fb2) };
        bool nonempty = true;
        bool distinct = true;
        for (std::size_t i = 0; i < sizeof(all) / sizeof(all[0]); ++i) {
            const std::string a = all[i].id != nullptr ? all[i].id : "";
            if (a.empty()) {
                nonempty = false;
            }
            for (std::size_t j = i + 1; j < sizeof(all) / sizeof(all[0]); ++j) {
                const std::string b2 = all[j].id != nullptr ? all[j].id : "";
                if (a == b2) {
                    distinct = false;
                }
            }
        }
        check(nonempty, "主题 id：6 个工厂都给了非空 id（不留默认值冒充）");
        check(distinct, "主题 id：6 个工厂两两不同（暗色令牌不冒充 light）");
    }

    // ---------------------------------------------------------------- 7 条 render 期码
    {
        // no_renderer_for_form：空注册表
        PlotRendererRegistry empty;
        QImage img(64, 64, QImage::Format_ARGB32_Premultiplied);
        std::vector<domain::PlotDiagnostic> diags;
        QString err;
        Fixture f;
        const BuildResult b = build_plot_spec(f.result, f.binding);
        const bool ok = empty.render(b.spec, PlotTheme::light(), &img, &diags, &err);
        bool found = false;
        for (const auto &d : diags) {
            if (d.code == "no_renderer_for_form" && d.level == domain::DiagLevel::kError) {
                found = true;
            }
        }
        check(!ok && found, "no_renderer_for_form：空注册表 → error（不是静默白屏）");
    }
    {
        // unit_from_binding：结果不带单位、绑定表有期望值
        Fixture f;
        f.result->outputs[1].unit.clear();
        const BuildResult b = build_plot_spec(f.result, f.binding);
        bool found = false;
        for (const auto &d : b.diagnostics) {
            if (d.code == "unit_from_binding" && d.level == domain::DiagLevel::kWarn) {
                found = true;
            }
        }
        check(found, "unit_from_binding：单位来自绑定表 → warn（留痕，不静默）");
    }
    {
        // cjk_font_missing / font_fallback：给一个不存在的族
        Fixture f;
        std::unique_ptr<QwtPlotHost> host(make_qwt_host(&registry));
        PlotTheme t = PlotTheme::light();
        t.font = QFont(QStringLiteral("NoSuchFontFamily_ZZZ"), 9);
        host->set_theme(t);
        const BuildResult b = build_plot_spec(f.result, f.binding);
        host->set_spec(b.spec, 1);
        bool cjk = false;
        bool fallback = false;
        for (const auto &d : host->header().trace.plot_diagnostics) {
            if (d.code == "cjk_font_missing") {
                cjk = true;
            }
            if (d.code == "font_fallback") {
                fallback = true;
            }
        }
        check(fallback, "font_fallback：族被替换 → warn（跨平台常见，必须留痕）");
        // **不能断言"一定不发"**：那条判据假设"系统默认字体都含中文"，
        // 而它取决于机器上装了什么字体。2026-10-31 实测：本机的回落字体
        // 不含「中」字形 → 诊断**确实会发出** → 旧断言恒红。
        //
        // 改成断言**诊断与事实一致**：回落字体有没有中文字形，与
        // `cjk_font_missing` 发不发必须相反。这样它在任何机器上都可判，
        // 而且仍然能抓住"诊断与字体能力脱节"这个真问题（把判定写反 → 红）。
        const QFontMetrics fm(t.font);
        const bool fallback_has_cjk = fm.inFont(QChar(0x4E2D)); // 「中」
        check(cjk != fallback_has_cjk,
              fallback_has_cjk ? "cjk_font_missing：回落字体含中文 → 不发出"
                               : "cjk_font_missing：回落字体缺中文字形 → 如实发出");
    }
    {
        // render_budget_exceeded：40 个面板
        Fixture f;
        BuildResult b = build_plot_spec(f.result, f.binding);
        const domain::PanelSpec p0 = b.spec.header.panels[0];
        for (int i = 0; i < 39; ++i) {
            b.spec.header.panels.push_back(p0);
        }
        auto host = make_host(&registry);
        host->set_spec(b.spec, 1);
        bool found = false;
        for (const auto &d : host->header().trace.plot_diagnostics) {
            if (d.code == "render_budget_exceeded") {
                found = true;
            }
        }
        check(found, "render_budget_exceeded：面板数超预算 → error");
    }
    {
        // render_timeout：把预算设成 0，任何一次渲染都超
        Fixture f;
        BuildResult b = build_plot_spec(f.result, f.binding);
        QwtPlotHost *host = make_qwt_host(&registry);
        check(host != nullptr, "render_timeout 前置：拿到具体宿主");
        if (host != nullptr) {
            host->set_render_budget_ms(0);
            host->set_spec(b.spec, 1);
            QImage img(320, 200, QImage::Format_ARGB32_Premultiplied);
            img.fill(Qt::white);
            QString e;
            host->render_to(&img, PlotTheme::light(), &e);
            bool found = false;
            for (const auto &d : host->header().trace.plot_diagnostics) {
                if (d.code == "render_timeout") {
                    found = true;
                }
            }
            check(found, "render_timeout：超过预算 → error（留痕，不静默）");
        }
        delete host;
    }
    {
        // display_points_adjusted：当前渲染器不做二次简化，所以**不会发出**。
        // 这条断言记录的是"它确实没发"——将来有人加 FilterPoints 就会变红，
        // 那时应该把断言改成"发了"。
        Fixture f;
        BuildResult b = build_plot_spec(f.result, f.binding);
        auto host = make_host(&registry);
        host->set_spec(b.spec, 1);
        bool found = false;
        for (const auto &d : host->header().trace.plot_diagnostics) {
            if (d.code == "display_points_adjusted") {
                found = true;
            }
        }
        check(!found,
              "display_points_adjusted：当前不做二次简化 → 不发出（加了 FilterPoints 就应改这条）");
    }
    {
        // theme_id_mismatch：spec 说 dark，实际宿主用 light。
        // 这条码存在的原因是"追溯记录与实际不符而图看起来完全正常"——
        // 不记的话，P7 按 spec 重建出来的图会和当时那张不一样，没人知道为什么。
        Fixture f;
        BuildResult b = build_plot_spec(f.result, f.binding);
        b.spec.header.theme_id = "dark";
        auto host = make_host(&registry);
        host->set_spec(b.spec, 1);
        bool found = false;
        domain::DiagLevel lvl = domain::DiagLevel::kError;
        for (const auto &d : host->header().trace.plot_diagnostics) {
            if (d.code == "theme_id_mismatch") {
                found = true;
                lvl = d.level;
            }
        }
        check(found && lvl == domain::DiagLevel::kWarn,
              "theme_id_mismatch：spec 声明与实际主题不一致 → warn（以实际为准但留痕）");
        // 一致时**不许**发：把 theme_id 改回 light，重设同一份 spec。
        // 注意 `set_spec()` 是整份替换（`spec_ = std::move(spec)`），
        // 上一轮诊断不会残留——所以期望是 0，不是 1。
        b.spec.header.theme_id = "light";
        host->set_spec(b.spec, 2);
        int n = 0;
        for (const auto &d : host->header().trace.plot_diagnostics) {
            if (d.code == "theme_id_mismatch") {
                ++n;
            }
        }
        check(n == 0, "theme_id_mismatch：一致时不发（改回 light 后诊断里没有这条）");
    }
    {
        // **诊断去重**：`rebuild()` 每次 `update_series()` 都跑，实时 60 Hz 下
        // 同一句诊断会被追加几千遍。判据：连刷 20 次，同码条数恒为 1。
        Fixture f;
        BuildResult b = build_plot_spec(f.result, f.binding);
        b.spec.header.theme_id = "dark"; // 制造一条稳定的 render 期码
        check(!b.spec.payload.series.empty(), "诊断去重前置：spec 里有 series");
        const domain::SeriesData base = b.spec.payload.series[0];
        auto host = make_host(&registry);
        host->set_spec(b.spec, 1);
        for (int i = 0; i < 20; ++i) {
            host->update_series(0, base, static_cast<std::uint64_t>(i + 2));
        }
        int n = 0;
        for (const auto &d : host->header().trace.plot_diagnostics) {
            if (d.code == "theme_id_mismatch") {
                ++n;
            }
        }
        check(n == 1, "诊断去重：20 次 update_series 后同码仍只有 1 条（不无限增长）");
    }
    {
        // T-VIEW-017：NaN/Inf 的渲染行为——**该段断线，不丢整条**。
        // 判据：整条图仍有墨迹（没变成空白），且诊断里有 nonfinite_points。
        Fixture f;
        f.result->outputs[1].data[2500] = std::numeric_limits<double>::quiet_NaN();
        BuildResult b = build_plot_spec(f.result, f.binding);
        bool diag = false;
        for (const auto &d : b.diagnostics) {
            if (d.code == "nonfinite_points") {
                diag = true;
            }
        }
        check(diag, "T-VIEW-017：NaN → nonfinite_points 诊断");
        std::unique_ptr<QwtPlotHost> host(make_qwt_host(&registry));
        host->set_spec(b.spec, 1);
        QImage img(640, 320, QImage::Format_ARGB32_Premultiplied);
        img.fill(Qt::white);
        QString e;
        const bool ok = host->render_to(&img, PlotTheme::light(), &e);
        check(ok, "T-VIEW-017：有 NaN 也能渲染完（不崩、不整条丢弃）");
        // 左右两半都要有墨迹：说明是"断一段"，不是"整条没画"
        int left_ink = 0;
        int right_ink = 0;
        for (int y = 0; y < img.height(); ++y) {
            for (int x = 0; x < img.width(); ++x) {
                if (img.pixel(x, y) != img.pixel(0, 0)) {
                    if (x < img.width() / 2) {
                        ++left_ink;
                    } else {
                        ++right_ink;
                    }
                }
            }
        }
        check(left_ink > 0 && right_ink > 0, "T-VIEW-017：NaN 两侧都有墨迹（断一段而非丢整条）");
    }

    // ---------------------------------------------------------------- 悬浮读数（T-VIEW-016）
    //
    // 用户口径（2026-11-09）：旧 WinForms 的三处图谱——源数据通道曲线、在线分析、
    // 离线分析——鼠标进图都能看到光标处的 x/y。DVA 一处都没有。
    //
    // 根因分两层，所以断言也分两层：
    //   1. `PlotHoverReadout` 本身：格式与显隐。这一层不经过任何真实鼠标也能判。
    //   2. `QwtPlotHost` 折线图**必须装交互**：`attach_interaction()` 曾经只在
    //      热力图分支被调用，于是所有折线图既没有框选放大、也收不到 MouseMove。
    //      这一条只能走 `readout_handler_` 回调（它由 CanvasWatcher 驱动）——
    //      直接调 `hover_at()` 会绕过根因，变成自证。
    {
        // 格式与旧系统逐字对齐（`UcSignalPlotPlot.cs:72` 的 `X:{0.000}` / `Y:{0.0000}`）
        check(PlotHoverReadout::format_xy(1.5, 0.25) == QStringLiteral("X:1.500\nY:0.2500"),
              "读数格式：X 3 位小数、Y 4 位小数（与旧系统一致）");
        check(PlotHoverReadout::format_xy(0.0, 0.0) == QStringLiteral("X:0.000\nY:0.0000"),
              "读数格式：0 写成 0.000 / 0.0000（不是光秃秃的 0）");
        // 谱图里 1e-7 量级的幅值：旧系统的 4 位小数会打成 0.0000——读数就成了谎。
        check(PlotHoverReadout::format_xy(0.0, 1e-7).contains(QStringLiteral("e-07")),
              "读数格式：1e-7 不被 4 位小数吞成 0.0000");
        check(PlotHoverReadout::format_xy(0.0, std::numeric_limits<double>::quiet_NaN())
                      .endsWith(QString::fromUtf8("—")),
              "读数格式：NaN 显示破折号（不把 nan 当数值显示）");
    }
    {
        // 折线图：读数对象在、鼠标移动能点亮、离开能熄灭。
        Fixture f;
        BuildResult b = build_plot_spec(f.result, f.binding);
        std::unique_ptr<QwtPlotHost> host(make_qwt_host(&registry));
        check(host != nullptr, "读数前置：拿到具体宿主");
        if (host != nullptr) {
            host->set_spec(b.spec, 1);
            QWidget *w = host->widget();
            w->resize(640, 480);
            w->show();
            QApplication::processEvents();

            const QList<QwtPlot *> plots = w->findChildren<QwtPlot *>();
            check(plots.size() == 1, "读数：单面板 spec → 一张 QwtPlot");
            if (!plots.isEmpty()) {
                QwtPlot *plot = plots.first();
                PlotHoverReadout *ro = plot->findChild<PlotHoverReadout *>();
                check(ro != nullptr, "读数：折线图挂了 PlotHoverReadout（不再只有热力图）");
                QWidget *canvas = plot->canvas();
                check(canvas != nullptr && canvas->width() > 40 && canvas->height() > 40,
                      "读数前置：画布有真实尺寸（否则下面的判据是空转）");
                if (ro != nullptr && canvas != nullptr && canvas->width() > 40) {
                    check(!ro->active(), "读数：鼠标没进来时不显示");
                    const QPoint at(canvas->width() / 2, canvas->height() / 2);
                    QMouseEvent move(QEvent::MouseMove, at, Qt::NoButton, Qt::NoButton,
                                     Qt::NoModifier);
                    QApplication::sendEvent(canvas, &move);
                    check(ro->active(), "读数：鼠标移入画布 → 出现");
                    check(ro->anchor() == at, "读数：锚点就是鼠标位置");
                    const double ex = plot->invTransform(QwtPlot::xBottom, at.x());
                    const double ey = plot->invTransform(QwtPlot::yLeft, at.y());
                    check(ro->text() == PlotHoverReadout::format_xy(ex, ey),
                          "读数：文本 = 该像素处 xBottom/yLeft 的数据坐标（轴没接反）");

                    QEvent leave(QEvent::Leave);
                    QApplication::sendEvent(canvas, &leave);
                    check(!ro->active(), "读数：鼠标离开 → 隐藏");
                }
            }
        }
    }
    {
        // **这一条抓的是根因**：折线图曾经完全没装交互。
        // 判据只能看 `readout_handler_` —— 它由 CanvasWatcher 驱动，而
        // CanvasWatcher 只在 `attach_interaction()` 里创建。
        Fixture f;
        BuildResult b = build_plot_spec(f.result, f.binding);
        std::unique_ptr<QwtPlotHost> host(make_qwt_host(&registry));
        if (host != nullptr) {
            int hits = 0;
            host->set_readout_handler([&hits](const ReadoutSample &s) {
                if (s.valid) {
                    ++hits;
                }
            });
            host->set_spec(b.spec, 1);
            QWidget *w = host->widget();
            w->resize(640, 480);
            w->show();
            QApplication::processEvents();
            const QList<QwtPlot *> plots = w->findChildren<QwtPlot *>();
            if (!plots.isEmpty() && plots.first()->canvas() != nullptr) {
                QWidget *canvas = plots.first()->canvas();
                const QPoint at(canvas->width() / 2, canvas->height() / 2);
                QMouseEvent move(QEvent::MouseMove, at, Qt::NoButton, Qt::NoButton, Qt::NoModifier);
                QApplication::sendEvent(canvas, &move);
                QElapsedTimer t;
                t.start();
                while (hits == 0 && t.elapsed() < 500) {
                    QApplication::processEvents(QEventLoop::AllEvents, 10);
                }
            }
            check(hits > 0, "根因：折线图装了交互（MouseMove → 60 Hz 节流 → ReadoutSample 回调）");
        }
    }
    {
        // 多面板（伯德图上下两幅）：每幅各一份读数，不是只有第一幅。
        Fixture f;
        BuildResult b = build_plot_spec(f.result, f.binding);
        const domain::PanelSpec p0 = b.spec.header.panels[0];
        b.spec.header.panels.push_back(p0);
        std::unique_ptr<QwtPlotHost> host(make_qwt_host(&registry));
        if (host != nullptr) {
            host->set_spec(b.spec, 1);
            QWidget *w = host->widget();
            w->resize(640, 480);
            QApplication::processEvents();
            const QList<QwtPlot *> plots = w->findChildren<QwtPlot *>();
            check(plots.size() == 2, "读数：两面板 spec → 两张 QwtPlot");
            int with_readout = 0;
            for (QwtPlot *p : plots) {
                if (p->findChild<PlotHoverReadout *>() != nullptr) {
                    ++with_readout;
                }
            }
            check(with_readout == plots.size() && with_readout > 0,
                  "读数：每个面板各一份（不是只有第一幅能读数）");
        }
    }
    {
        // 分解类图谱（EMD/EEMD/VMD）的绑定表里两条 y claim 都是 `expand:"rows"`
        // （imf panel 0 / mag panel 1）。骨架曾经把 expand claim 的 `panel` 也计入，
        // 于是最前面多出 2 个永远填不满的空面板，而渲染器对空面板一律写
        // 「数据长度不一致，无法绘制」——用户看到的是两个假故障。
        //
        // 判据：面板数 == imf 行数 + mag 行数，且**每个面板都至少挂一条系列**。
        auto result = std::make_shared<application::AnalysisResult>();
        result->result_id = 7;
        result->task_id = 7;
        result->op_id = "decomp.emd.all";
        result->quality = domain::QualityLevel::kExact;
        result->outputs.resize(4);
        constexpr int kRows = 3;
        constexpr int kCols = 16;
        result->outputs[0].output_id = "t";
        result->outputs[0].unit = "s";
        result->outputs[0].data.resize(kCols);
        for (int i = 0; i < kCols; ++i) {
            result->outputs[0].data[static_cast<std::size_t>(i)] = static_cast<double>(i) * 0.001;
        }
        result->outputs[1].output_id = "imf";
        result->outputs[1].unit = "g";
        result->outputs[1].dims = { static_cast<std::uint64_t>(kRows),
                                    static_cast<std::uint64_t>(kCols) };
        result->outputs[1].data.resize(static_cast<std::size_t>(kRows) * kCols);
        result->outputs[2].output_id = "freq";
        result->outputs[2].unit = "Hz";
        result->outputs[2].data.resize(kCols);
        for (int i = 0; i < kCols; ++i) {
            result->outputs[2].data[static_cast<std::size_t>(i)] = static_cast<double>(i) * 10.0;
        }
        result->outputs[3].output_id = "mag";
        result->outputs[3].unit = "g";
        result->outputs[3].dims = { static_cast<std::uint64_t>(kRows),
                                    static_cast<std::uint64_t>(kCols) };
        result->outputs[3].data.resize(static_cast<std::size_t>(kRows) * kCols);

        PlotBinding binding;
        binding.op_id = "decomp.emd.all";
        binding.kind = domain::PlotKind::kDecomposition;
        binding.form = domain::RenderForm::kMultiPanelLine;
        binding.display = domain::DisplayMode::kMinMaxBucket;
        BindingClaim ct;
        ct.output = "t";
        ct.output_index = 0;
        ct.role = "x";
        ct.axis = "uniform_time";
        ct.unit = "s";
        ct.label = "时间";
        binding.claims.push_back(ct);
        BindingClaim cimf;
        cimf.output = "imf";
        cimf.output_index = 1;
        cimf.role = "y";
        cimf.panel = 0;
        cimf.unit = "g";
        cimf.label = "分量";
        cimf.expand = "rows";
        binding.claims.push_back(cimf);
        BindingClaim cfreq;
        cfreq.output = "freq";
        cfreq.output_index = 2;
        cfreq.role = "x";
        cfreq.panel = 1;
        cfreq.panel_explicit = true;
        cfreq.axis = "frequency";
        cfreq.unit = "Hz";
        cfreq.label = "频率";
        binding.claims.push_back(cfreq);
        BindingClaim cmag;
        cmag.output = "mag";
        cmag.output_index = 3;
        cmag.role = "y";
        cmag.panel = 1;
        cmag.unit = "g";
        cmag.label = "幅值";
        cmag.expand = "rows";
        binding.claims.push_back(cmag);

        const BuildResult b = build_plot_spec(result, binding);
        check(b.ok, "分解图谱：spec 合法");
        check(b.spec.header.panels.size() == 2 * static_cast<std::size_t>(kRows),
              "分解图谱：面板数 = imf 行数 + mag 行数（不留空占位面板）");
        std::size_t empty_panels = 0;
        for (const domain::PanelSpec &panel : b.spec.header.panels) {
            if (panel.series_index.empty()) {
                ++empty_panels;
            }
        }
        check(empty_panels == 0, "分解图谱：每个面板都挂上了系列（不再出现假故障提示）");
        check(b.spec.payload.series.size() == 2 * static_cast<std::size_t>(kRows),
              "分解图谱：系列数 = imf 行数 + mag 行数");
    }
    {
        // 分解类算子的多面板图（EMD/EEMD/VMD 一张十几个面板）：宿主高度必须由
        // **窗口**决定、每格有下限、放不下的部分靠纵向滚动条——而不是把面板
        // 平均压缩、把窗口最小高度撑到屏幕外。
        Fixture f;
        BuildResult b = build_plot_spec(f.result, f.binding);
        const domain::PanelSpec p0 = b.spec.header.panels[0];
        for (int i = 0; i < 11; ++i) {
            b.spec.header.panels.push_back(p0);
        }
        b.spec.header.layout.cols = 2;
        std::unique_ptr<QwtPlotHost> host(make_qwt_host(&registry));
        if (host != nullptr) {
            host->set_spec(b.spec, 1);
            QWidget *w = host->widget();
            w->resize(800, 600);
            w->show();
            QApplication::processEvents();
            const QList<QwtPlot *> plots = w->findChildren<QwtPlot *>();
            check(plots.size() == 12, "多面板：12 个面板 → 12 张 QwtPlot");
            check(host->widget()->minimumSizeHint().height() <= 600,
                  "多面板：宿主的期望最小高度不随面板数增长（窗口不会被撑到屏幕外）");
            int min_h = 0;
            for (QwtPlot *p : plots) {
                min_h = std::max(min_h, p->minimumHeight());
            }
            check(min_h >= 200, "多面板：每格有固定最小高度（不被压成细线）");
            QScrollArea *area = w->findChild<QScrollArea *>();
            check(area != nullptr, "多面板：面板装在滚动区里");
            if (area != nullptr) {
                check(area->verticalScrollBar()->maximum() > 0,
                      "多面板：内容高于宿主 → 纵向滚动条可滚（能看全所有图）");
            }
        }
    }

    // ---------------------------------------------------------------- 另两处图谱的读数
    //
    // 源数据页的通道曲线（`ChannelCurvesView`）与在线分析的网格（`CurvePanelGrid`）
    // **不走 IPlotHost**——它们各自直接建 `QwtPlot`。所以修 `QwtPlotHost` 不会
    // 让它们跟着好，这里必须各自验一遍，否则"三处图谱都有读数"就是空话。
    {
        ChannelCurvesView view;
        ChannelCurveSnapshot snap;
        snap.generation = 1;
        snap.display_name = QStringLiteral("t.dxd");
        for (int ch = 0; ch < 2; ++ch) {
            ChannelCurveChannel c;
            c.name = QStringLiteral("通道%1").arg(ch);
            c.unit = QStringLiteral("g");
            for (int i = 0; i < 500; ++i) {
                c.x.push_back(static_cast<double>(i) / 100.0);
                c.y.push_back(std::sin(static_cast<double>(i) * 0.05) + ch);
            }
            c.sample_count = 500;
            snap.channels.push_back(c);
        }
        view.set_snapshot(snap, QStringLiteral("空"));
        view.resize(640, 700);
        view.show();
        QApplication::processEvents();
        check(view.plot_count() == 2, "通道曲线：两个通道 → 两张子图");
        const QList<QwtPlot *> plots = view.findChildren<QwtPlot *>();
        check(plots.size() == 2, "通道曲线：找到两张 QwtPlot");
        int active = 0;
        for (QwtPlot *p : plots) {
            PlotHoverReadout *ro = p->findChild<PlotHoverReadout *>();
            QWidget *cv = p->canvas();
            if (ro == nullptr || cv == nullptr || cv->width() < 40) {
                continue;
            }
            QMouseEvent move(QEvent::MouseMove, QPoint(cv->width() / 2, cv->height() / 2),
                             Qt::NoButton, Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(cv, &move);
            if (ro->active() && ro->text().startsWith(QStringLiteral("X:"))) {
                ++active;
            }
        }
        check(active == 2, "通道曲线：每张图都能悬浮读数（X: 开头）");
    }
    {
        CurvePanelGrid grid;
        grid.set_grid(1, 2);
        CurvePanel panel;
        panel.title = QStringLiteral("包络谱");
        panel.x_label = QStringLiteral("Hz");
        panel.y_label = QStringLiteral("g");
        CurveSeries s;
        for (int i = 0; i < 400; ++i) {
            s.x.push_back(static_cast<double>(i) * 10.0);
            s.y.push_back(std::sin(static_cast<double>(i) * 0.02));
        }
        panel.series.push_back(s);
        grid.set_panel(0, 0, panel);
        grid.set_panel(0, 1, panel);
        grid.resize(900, 420);
        grid.show();
        QApplication::processEvents();
        const QList<QwtPlot *> plots = grid.findChildren<QwtPlot *>();
        check(plots.size() == 2, "在线分析网格：两格 → 两张 QwtPlot");
        int active = 0;
        for (QwtPlot *p : plots) {
            PlotHoverReadout *ro = p->findChild<PlotHoverReadout *>();
            QWidget *cv = p->canvas();
            if (ro == nullptr || cv == nullptr || cv->width() < 40) {
                continue;
            }
            QMouseEvent move(QEvent::MouseMove, QPoint(cv->width() / 2, cv->height() / 2),
                             Qt::NoButton, Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(cv, &move);
            if (ro->active() && ro->text().startsWith(QStringLiteral("X:"))) {
                ++active;
            }
        }
        check(active == 2, "在线分析网格：每格都能悬浮读数（X: 开头）");
    }

    {
        // 极坐标（`plot.polar` → 极坐标图窗口）：x/y 换成**角度/半径**。
        // 这条路径用 `QwtPolarCanvas::invTransform()`，与直角坐标完全两套。
        Fixture f;
        f.binding.form = domain::RenderForm::kPolar;
        f.binding.kind = domain::PlotKind::kPolar;
        const BuildResult b = build_plot_spec(f.result, f.binding);
        check(b.ok, "极坐标：spec 合法（I-10 允许 kPolar + kLine）");
        IPlotRenderer *r = registry.find(domain::RenderForm::kPolar);
        check(r != nullptr, "极坐标：注册表里有 kPolar 渲染器");
        if (r != nullptr && b.ok) {
            std::unique_ptr<IPlotHost> host = r->create_host(nullptr);
            host->set_spec(b.spec, 1);
            QWidget *w = host->widget();
            w->resize(400, 400);
            w->show();
            QApplication::processEvents();
            PlotHoverReadout *ro = w->findChild<PlotHoverReadout *>();
            check(ro != nullptr, "极坐标：挂了读数");
            if (ro != nullptr && ro->canvas() != nullptr && ro->canvas()->width() > 40) {
                QWidget *cv = ro->canvas();
                QMouseEvent move(QEvent::MouseMove, QPoint(cv->width() / 2, cv->height() / 3),
                                 Qt::NoButton, Qt::NoButton, Qt::NoModifier);
                QApplication::sendEvent(cv, &move);
                check(ro->active(), "极坐标：鼠标移入 → 出现");
                check(ro->text().contains(QString::fromUtf8("角度"))
                              && ro->text().contains(QString::fromUtf8("半径")),
                      "极坐标：读数写的是角度/半径（不是 X:/Y:）");
            }
        }
    }

    // ---------------------------------------------------------------- C1：按面板解析横轴
    //
    // order.track 的 5 个面板各有自己的横轴（t_vib / t_theta / rpm_track / rpm_track / t_vib）。
    // 在 C1 之前，绑定表只有"一条 x"（取第一个 role==x 的 claim），于是每个面板都指向
    // 同一根长度不符的 x → sd.x 全 nullptr → 5 个空面板。C1 给 claim 加了 `panel`，
    // 让"这个面板的 x 是哪个输出"有了表达方式。
    {
        // 造一份 order.track 形态的结果：5 路 y，长度各异，各自对应一个 x。
        auto result = std::make_shared<application::AnalysisResult>();
        result->result_id = 42;
        result->op_id = "order.track";
        result->op_version = "1.0.0";
        result->engine_id = "test";
        result->input_fingerprint = "test:nohash";
        result->quality = domain::QualityLevel::kExact;

        const std::size_t N_vib = 12000;
        const std::size_t N_theta = 3386;
        const std::size_t N_rpm = 12;
        struct Out
        {
            const char *id;
            std::size_t n;
            double scale;
        };
        // 每个 y 与它解析到的 x 等长（专测"按面板取对横轴"这条机制，
        // 长度关系是否真实是 K7 的事）：
        //   面板 0 x=t_vib(N_vib) → y=x(N_vib)
        //   面板 1 x=t_theta(N_theta) → y=x_theta(N_theta)
        //   面板 2 x=rpm_track(N_rpm) → y=amp_track(N_rpm)
        //   面板 3 x=rpm_track(N_rpm) → y=angle_y(N_rpm)
        //   面板 4 x=t_vib(N_vib) → y=rpm_new(N_vib)
        const Out outs[] = {
            { "t_vib", N_vib, 1.0 },       { "x", N_vib, 0.001 },     { "t_theta", N_theta, 1.0 },
            { "x_theta", N_theta, 0.001 }, { "rpm_new", N_vib, 1.0 }, { "rpm_track", N_rpm, 1.0 },
            { "amp_track", N_rpm, 0.001 }, { "angle_y", N_rpm, 1.0 },
        };
        const std::size_t n_outs = sizeof(outs) / sizeof(outs[0]);
        result->outputs.resize(n_outs);
        for (std::size_t i = 0; i < n_outs; ++i) {
            result->outputs[i].output_id = outs[i].id;
            result->outputs[i].unit = (std::string(outs[i].id) == "x_theta") ? "g" : "s";
            result->outputs[i].data.resize(outs[i].n);
            for (std::size_t k = 0; k < outs[i].n; ++k) {
                result->outputs[i].data[k] = outs[i].scale * static_cast<double>(k);
            }
        }

        PlotBinding b;
        b.op_id = "order.track";
        b.kind = domain::PlotKind::kOrderTrack;
        b.form = domain::RenderForm::kMultiPanelLine;
        b.display = domain::DisplayMode::kMinMaxBucket;

        // 按 §3.6 的目标绑定：5 个面板，横轴各自声明。
        struct X
        {
            const char *out;
            std::uint8_t panel;
            const char *axis;
        };
        const X xs[] = {
            { "t_vib", 0, "uniform_time" }, { "t_theta", 1, "uniform_time" },
            { "rpm_track", 2, "rpm" },      { "rpm_track", 3, "rpm" },
            { "t_vib", 4, "uniform_time" },
        };
        for (const X &x : xs) {
            BindingClaim c;
            c.output = x.out;
            c.role = "x";
            c.panel = x.panel;
            c.panel_explicit = true; // C1 新增字段
            c.axis = x.axis;
            c.unit = (std::string(x.axis) == "rpm") ? "rpm" : "s";
            c.label = "横轴";
            for (std::size_t i = 0; i < n_outs; ++i) {
                if (result->outputs[i].output_id == x.out) {
                    c.output_index = i;
                }
            }
            b.claims.push_back(c);
        }
        const char *ys[] = { "x", "x_theta", "amp_track", "angle_y", "rpm_new" };
        for (std::size_t p = 0; p < 5; ++p) {
            BindingClaim c;
            c.output = ys[p];
            c.role = "y";
            c.panel = static_cast<std::uint8_t>(p);
            c.y_axis = 0;
            c.unit = (p == 0) ? "g" : (p == 3) ? "deg" : (p == 4) ? "rpm" : "g";
            c.label = "纵轴";
            for (std::size_t i = 0; i < n_outs; ++i) {
                if (result->outputs[i].output_id == ys[p]) {
                    c.output_index = i;
                }
            }
            b.claims.push_back(c);
        }

        const BuildResult built = build_plot_spec(result, b);
        check(built.spec.header.panels.size() == 5, "C1：order.track 生成 5 个面板");
        check(built.spec.header.series.size() == 5, "C1：order.track 生成 5 条系列");
        // 每条系列的 x 都非空且点数 ≥ 2（这就是"空面板"的反面）。
        bool all_wired = (built.spec.payload.series.size() == 5);
        for (std::size_t i = 0; i < built.spec.payload.series.size(); ++i) {
            const domain::SeriesData &sd = built.spec.payload.series[i];
            if (sd.x == nullptr || sd.count < 2) {
                all_wired = false;
            }
        }
        check(all_wired, "C1：5 条系列全部有可画的横轴（x 非空、点数≥2）");
        // 面板 1（角度域）的横轴必须是 t_theta（3386 点），不是共享的 t_vib（12000 点）。
        if (built.spec.header.panels.size() > 1) {
            const domain::PanelSpec &p1 = built.spec.header.panels[1];
            check(p1.series_index.size() == 1
                          && p1.series_index[0] < built.spec.payload.series.size(),
                  "C1：面板 1 挂了系列");
            if (!p1.series_index.empty()) {
                const domain::SeriesData &sd = built.spec.payload.series[p1.series_index[0]];
                check(sd.x != nullptr && sd.count == N_theta,
                      "C1：面板 1 的横轴是 t_theta（3386 点）");
            }
        }
    }

    // ---------------------------------------------------------------- C3：空曲线不静默
    //
    // 设计 §3.2 第 4 步 / §3.4 / K6：某条 series 的 x 与该面板可用横轴长度不符、
    // 且轴不能隐式推导时，**剔除该 series** 并记 `axis_shape_mismatch` **error**
    // （不是 warn）。C1 之前是 warn 且 series 留着但 0 点——用户只看到空框。
    {
        // 单面板单系列，x 长度 100、y 长度 5000 → 长度不符。
        auto result = std::make_shared<application::AnalysisResult>();
        result->result_id = 7;
        result->op_id = "spectrum.envelope";
        result->op_version = "1.0.0";
        result->engine_id = "test";
        result->input_fingerprint = "test:nohash";
        result->quality = domain::QualityLevel::kExact;
        result->outputs.resize(2);
        result->outputs[0].output_id = "freq";
        result->outputs[0].unit = "Hz";
        result->outputs[0].data.resize(100); // 与 y 不等长
        result->outputs[1].output_id = "mag";
        result->outputs[1].unit = "g";
        result->outputs[1].data.resize(5000);
        for (std::size_t i = 0; i < 5000; ++i) {
            result->outputs[1].data[i] = static_cast<double>(i);
        }

        PlotBinding b;
        b.op_id = "spectrum.envelope";
        b.kind = domain::PlotKind::kEnvelope;
        b.form = domain::RenderForm::kLine;
        b.display = domain::DisplayMode::kMinMaxBucket;
        // x 轴 none：不能隐式推导 → 长度不符只能剔除。
        BindingClaim cx;
        cx.output = "freq";
        cx.output_index = 0;
        cx.role = "x";
        cx.axis = "none";
        cx.label = "x";
        b.claims.push_back(cx);
        BindingClaim cy;
        cy.output = "mag";
        cy.output_index = 1;
        cy.role = "y";
        cy.panel = 0;
        cy.unit = "g";
        cy.label = "mag";
        b.claims.push_back(cy);

        const BuildResult built = build_plot_spec(result, b);
        bool has_err = false;
        bool has_warn_same = false;
        for (const auto &d : built.diagnostics) {
            if (d.code == "axis_shape_mismatch") {
                if (d.level == domain::DiagLevel::kError) {
                    has_err = true;
                }
                if (d.level == domain::DiagLevel::kWarn) {
                    has_warn_same = true;
                }
            }
        }
        check(has_err, "C3：x 与 y 不等长且轴不可隐式推导 → axis_shape_mismatch 是 error");
        check(!has_warn_same, "C3：同一情形不再发 warn（error 已覆盖）");
        check(built.spec.payload.series.empty(), "C3：该 series 被剔除（不是留着 0 点）");
        check(!built.ok, "C3：Builder 标记 ok=false（有 error）");
        // 面板不得再引用被剔除的 series（否则渲染器仍会按 0 点画空曲线）。
        bool panel_refs = false;
        for (const auto &pl : built.spec.header.panels) {
            if (!pl.series_index.empty()) {
                panel_refs = true;
            }
        }
        check(!panel_refs, "C3：被剔除 series 的面板不再引用它");
    }

    evidence.set_failures(failures);
    if (failures != 0) {
        std::printf("\n%d 条断言失败\n", failures);
        return 1;
    }
    std::printf("p6.interaction: PASS\n");
    return 0;
}
