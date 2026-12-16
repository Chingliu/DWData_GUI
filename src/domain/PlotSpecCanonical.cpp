// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu

#include "dva/domain/PlotSpecCanonical.h"

#include <cstdio>
#include <string>

namespace dva {
namespace domain {

namespace {

void put_str(std::string *out, const char *key, const std::string &v)
{
    // 长度前缀：`key=<len>:<content>`。避免内容里含分隔符时的歧义。
    *out += key;
    *out += '=';
    *out += std::to_string(v.size());
    *out += ':';
    *out += v;
    *out += '\n';
}

void put_num(std::string *out, const char *key, double v)
{
    char buf[64];
    // %.17g 是 double 可无损往返的最短保证；默认 %g 只有 6 位有效数字，
    // 会让"两个不同的轴范围"产生同一个摘要 —— 那是静默的错判。
    std::snprintf(buf, sizeof(buf), "%.17g", v);
    *out += key;
    *out += '=';
    *out += buf;
    *out += '\n';
}

void put_u64(std::string *out, const char *key, std::uint64_t v)
{
    *out += key;
    *out += '=';
    *out += std::to_string(v);
    *out += '\n';
}

const char *kind_name(PlotKind k)
{
    static const char *names[] = { "time_series", "bode",      "envelope", "order_spectrum",
                                   "order_track", "order_rpm", "freq_rpm", "freq_time",
                                   "waterfall",   "polar",     "orbit",    "decomposition",
                                   "morphology",  "lttb",      "feature",  "trend",
                                   "other" };
    const auto i = static_cast<std::size_t>(k);
    return (i < sizeof(names) / sizeof(names[0])) ? names[i] : "other";
}

const char *form_name(RenderForm f)
{
    static const char *names[] = { "line",  "multi_panel_line", "heatmap",
                                   "polar", "parametric",       "bar" };
    const auto i = static_cast<std::size_t>(f);
    return (i < sizeof(names) / sizeof(names[0])) ? names[i] : "line";
}

const char *role_name(SeriesRole r)
{
    static const char *names[] = { "line", "band", "heat", "matrix", "bar", "parametric", "phase" };
    const auto i = static_cast<std::size_t>(r);
    return (i < sizeof(names) / sizeof(names[0])) ? names[i] : "line";
}

} // namespace

std::string canonical_spec_text(const PlotSpecHeader &h)
{
    std::string out;
    out.reserve(1024);

    // ---- A 区 ----
    put_str(&out, "spec_id", h.spec_id);
    put_str(&out, "kind", kind_name(h.kind));
    put_str(&out, "form", form_name(h.form));
    put_str(&out, "title", h.title);
    put_str(&out, "subtitle", h.subtitle);
    put_u64(&out, "layout.rows", h.layout.rows);
    put_u64(&out, "layout.cols", h.layout.cols);
    put_u64(&out, "panels", h.panels.size());
    for (std::size_t pi = 0; pi < h.panels.size(); ++pi) {
        const PanelSpec &p = h.panels[pi];
        const std::string at = "panel[" + std::to_string(pi) + "].";
        put_str(&out, (at + "title").c_str(), p.title);
        put_u64(&out, (at + "x_kind").c_str(), static_cast<std::uint64_t>(p.x_axis.kind));
        put_str(&out, (at + "x_label").c_str(), p.x_pres.label);
        put_str(&out, (at + "x_unit").c_str(), p.x_pres.unit);
        put_u64(&out, (at + "x_log").c_str(), p.x_pres.log_scale ? 1 : 0);
        put_u64(&out, (at + "y_axes").c_str(), p.y_axes.size());
        for (std::size_t ai = 0; ai < p.y_axes.size(); ++ai) {
            const std::string as = at + "y[" + std::to_string(ai) + "].";
            put_str(&out, (as + "label").c_str(), p.y_axes[ai].label);
            put_str(&out, (as + "unit").c_str(), p.y_axes[ai].unit);
            put_u64(&out, (as + "kind").c_str(),
                    static_cast<std::uint64_t>(p.y_axes[ai].value_kind));
        }
        put_u64(&out, (at + "series").c_str(), p.series_index.size());
        for (std::size_t si = 0; si < p.series_index.size(); ++si) {
            put_u64(&out, (at + "s[" + std::to_string(si) + "]").c_str(), p.series_index[si]);
        }
        put_u64(&out, (at + "legend").c_str(), p.legend ? 1 : 0);
        put_u64(&out, (at + "markers").c_str(), p.markers.size());
        for (std::size_t mi = 0; mi < p.markers.size(); ++mi) {
            const MarkerSpec &m = p.markers[mi];
            const std::string ms = at + "m[" + std::to_string(mi) + "].";
            put_u64(&out, (ms + "type").c_str(), static_cast<std::uint64_t>(m.type));
            put_num(&out, (ms + "value").c_str(), m.value);
            put_num(&out, (ms + "value_end").c_str(), m.value_end);
            put_str(&out, (ms + "label").c_str(), m.label);
        }
    }
    put_u64(&out, "series", h.series.size());
    for (std::size_t i = 0; i < h.series.size(); ++i) {
        const SeriesSpec &s = h.series[i];
        const std::string ss = "s[" + std::to_string(i) + "].";
        put_str(&out, (ss + "label").c_str(), s.label);
        put_str(&out, (ss + "role").c_str(), role_name(s.role));
        put_str(&out, (ss + "unit").c_str(), s.unit);
        put_u64(&out, (ss + "y_axis").c_str(), s.y_axis);
        put_u64(&out, (ss + "color").c_str(), s.style.color_slot);
        put_u64(&out, (ss + "width").c_str(), s.style.line_width);
        put_u64(&out, (ss + "symbol").c_str(), s.style.symbol_auto ? 1 : 0);
        put_u64(&out, (ss + "display").c_str(), static_cast<std::uint64_t>(s.display.mode));
    }

    // ---- B 区 ----
    put_u64(&out, "trace.result_id", h.trace.result_id);
    put_u64(&out, "trace.channel.test_run", h.trace.channel_ref.test_run_id);
    put_u64(&out, "trace.channel.id", h.trace.channel_ref.channel_id);
    put_str(&out, "trace.channel.fp", h.trace.channel_ref.input_fingerprint);
    put_u64(&out, "trace.task_id", h.trace.task_id);
    put_str(&out, "trace.op_id", h.trace.op_id);
    put_str(&out, "trace.op_version", h.trace.op_version);
    put_str(&out, "trace.engine_id", h.trace.engine_id);
    put_str(&out, "trace.engine_version", h.trace.engine_version);
    put_str(&out, "trace.params_digest", h.trace.parameters_digest);
    put_str(&out, "trace.input_fp", h.trace.input_fingerprint);
    put_u64(&out, "trace.ranges", h.trace.ranges.size());
    for (std::size_t i = 0; i < h.trace.ranges.size(); ++i) {
        const std::string rs = "trace.r[" + std::to_string(i) + "].";
        put_num(&out, (rs + "start").c_str(), h.trace.ranges[i].start);
        put_num(&out, (rs + "length").c_str(), h.trace.ranges[i].length);
        put_str(&out, (rs + "unit").c_str(), h.trace.ranges[i].unit);
    }
    put_u64(&out, "trace.quality", static_cast<std::uint64_t>(h.trace.quality));
    put_str(&out, "trace.quality_note", h.trace.quality_note);
    // 上游诊断原样进摘要：同一条码不同的 message 就是不同的图。
    put_u64(&out, "trace.diag", h.trace.diagnostics.size());
    for (std::size_t i = 0; i < h.trace.diagnostics.size(); ++i) {
        const std::string ds = "trace.d[" + std::to_string(i) + "].";
        put_str(&out, (ds + "code").c_str(), h.trace.diagnostics[i].code);
        put_str(&out, (ds + "msg").c_str(), h.trace.diagnostics[i].message);
    }
    put_u64(&out, "trace.plot_diag", h.trace.plot_diagnostics.size());
    for (std::size_t i = 0; i < h.trace.plot_diagnostics.size(); ++i) {
        const std::string ds = "trace.pd[" + std::to_string(i) + "].";
        put_str(&out, (ds + "code").c_str(), h.trace.plot_diagnostics[i].code);
        put_u64(&out, (ds + "level").c_str(),
                static_cast<std::uint64_t>(h.trace.plot_diagnostics[i].level));
    }
    put_u64(&out, "trace.produced_ms", static_cast<std::uint64_t>(h.trace.produced_unix_ms));

    // ---- C 区**不写**：runtime / theme_id ----
    return out;
}

} // namespace domain
} // namespace dva
