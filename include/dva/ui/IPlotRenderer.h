// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 渲染器与宿主接口（P6-S2，设计 §9.1 / §9.5 / ADR-0030）
//
// ## 交互为什么不在这里
//
// 渲染器只负责"画"（`can_render` / `create_host` / `render_offscreen`）。缩放、
// 平移、读数、区间选择全部在 `IPlotHost` 里。理由是离屏导出也会构造 host——
// 若交互长在渲染器上，`render_offscreen` 就会连带构造 zoomer/panner，
// 那是纯粹浪费，还会引入"导出时用户刚好在拖拽"的竞态。
//
// ## 能力协商按 `RenderForm` 而不是 `PlotKind`
//
// 16 种图 × 7 种能力 = 112 格；而能力只取决于形态（`kLine` 的 16 种图能力完全一样）。
// 责任分三段：renderer **声明**能力（与数据无关）→ host 结合数据**裁定**实际支持
// → 页面只按 `supported()` 启用按钮，不得自己判断 `PlotKind`。

#pragma once

#include "dva/domain/PlotSpec.h"
#include "dva/ui/PlotTheme.h"
#include "dva/ui/PlotTypes.h"

#include <QWidget>

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace dva {
namespace ui {

class IPlotHost;

class IPlotRenderer
{
public:
    virtual ~IPlotRenderer() = default;

    /// 本渲染器负责的形态。注册表按它索引，**不按 `PlotKind`**。
    virtual domain::RenderForm form() const = 0;

    /// 这条 spec 能不能由本渲染器画（不碰数据、不建 widget）。
    virtual bool can_render(const PlotSpecHeader &header) const = 0;

    /// 建一个宿主。`parent` 可为 nullptr（离屏导出用）。
    virtual std::unique_ptr<IPlotHost> create_host(QWidget *parent) = 0;

    /// 离屏渲染。**不调 `show()`**（S0 已实测可行，见 `P6-fonts-dpi.md`）。
    /// 失败时填 `err`（中文，可直接上屏），返回 false。
    virtual bool render_offscreen(const PlotSpec &spec, const PlotTheme &theme, QImage *out,
                                  QString *err) = 0;
};

/// 交互宿主。S2 只实现"能画 + 能换图 + 能报能力"，缩放/读数在 S4 补齐。
class IPlotHost
{
public:
    virtual ~IPlotHost() = default;

    /// 交给宿主的 widget。**同一个 host 只调用一次**；再次调用返回同一指针。
    /// 所有权：host 拥有 widget 生命周期，页面只借用（§9.3 规则 L-1…L-4）。
    virtual QWidget *widget() = 0;

    /// 换图（重建）。**同步完成校验与装配**，成功才替换；失败保留上一张图。
    virtual PlotUpdateResult set_spec(PlotSpec spec, std::uint64_t generation) = 0;

    /// 换数据（增量）。系列数必须与 header 一致，否则拒绝并记诊断。
    virtual PlotUpdateResult update_series(std::size_t index, SeriesData data,
                                           std::uint64_t generation) = 0;

    virtual std::uint64_t generation() const = 0;

    /// **实际支持**的能力（渲染器声明 ∩ 数据可用性）。页面只认这个。
    virtual InteractionFlags supported() const = 0;
    /// 只能打开 `supported()` 的子集；越界位被忽略并记诊断。
    virtual void set_interaction(InteractionFlags flags) = 0;

    virtual PlotViewport viewport() const = 0;
    virtual void set_viewport(const PlotViewport &vp) = 0;
    virtual void reset_viewport() = 0;

    virtual void set_readout_handler(std::function<void(const ReadoutSample &)>) = 0;
    virtual void set_range_handler(std::function<void(const PlotRange &)>) = 0;
    virtual void set_viewport_handler(std::function<void(const PlotViewport &)>) = 0;
    virtual void set_capabilities_handler(std::function<void(InteractionFlags)>) = 0;

    virtual bool export_image(const ExportRequest &req, std::string *err) = 0;

    /// 给「切面」一个目标值（3D 瀑布：切面频率，单位随该图的 bin 轴）。
    ///
    /// 值来自**分析参数**（旧窗 `FormOfflineWaterPlot.cs:41` 的 `CurrentOrderFre`
    /// = `select_fs`），不是从图里猜的：矩阵的 bin 轴步长未必整除这个值
    /// （实测 0..12800 Hz / 2046 bin，步长 6.26 Hz，161 Hz 落不到 bin 上），
    /// 猜"能量最大的那一行"会落到 12300 Hz 附近的噪声上。
    ///
    /// 默认**空实现**：只有 3D 瀑布有"切面"这个概念，二维宿主没有。
    virtual void set_slice_hint(double /*value*/) { }

    virtual const PlotSpecHeader &header() const = 0;
    virtual std::vector<domain::Diagnostic> diagnostics() const = 0;
};

} // namespace ui
} // namespace dva
