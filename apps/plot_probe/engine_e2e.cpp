// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu

#include "engine_e2e.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>

#include "dva/bridge/PluginHost.h"
#include "dva/bridge/Value.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace dva {
namespace probe {

namespace {

/// 读 `in_*.mbin`：`M2C1` + i32 version + i32 n + 裸 f64 小端。
/// 用 `QFile` 读：**中文路径下 `fopen` 打不开**（这是本仓第 3 次踩同一个坑：
/// qbin 读取、这里、还有 kylin 那边的脚本）。
bool read_mbin(const std::string &path, std::vector<double> *out)
{
    QFile f(QString::fromStdString(path));
    if (!f.open(QIODevice::ReadOnly)) {
        std::printf("[engine][dbg] open 失败：%s\n", f.errorString().toStdString().c_str());
        return false;
    }
    const QByteArray bytes = f.readAll();
    // **`in_*.mbin` 有 12 字节头**：magic "M2C1" + i32 version + i32 n（`make_inputs.py:39`）。
    // 第一版当裸 f64 读，96012 字节 % 8 = 4 才发现有头。
    static const int kHeader = 12;
    if (bytes.size() <= kHeader || std::memcmp(bytes.constData(), "M2C1", 4) != 0) {
        std::printf("[engine][dbg] 不是 M2C1 格式\n");
        return false;
    }
    const std::size_t n = static_cast<std::size_t>(bytes.size() - kHeader) / sizeof(double);
    out->resize(n);
    std::memcpy(out->data(), bytes.constData() + kHeader, n * sizeof(double));
    return true;
}

/// 读 qbin（与 `--qbin` 同一格式：32 字节头 + rows*cols 个 f64）。
bool read_qbin(const std::string &path, std::vector<double> *out, std::uint32_t *rows,
               std::uint32_t *cols)
{
    QFile f(QString::fromStdString(path)); // 中文路径：同 read_mbin
    if (!f.open(QIODevice::ReadOnly)) {
        return false;
    }
    const QByteArray bytes = f.readAll();
    if (bytes.size() < 32 || std::memcmp(bytes.constData(), "QWTB", 4) != 0) {
        return false;
    }
    std::memcpy(rows, bytes.constData() + 8, 4);
    std::memcpy(cols, bytes.constData() + 12, 4);
    const std::size_t n = static_cast<std::size_t>(*rows) * (*cols);
    if (static_cast<std::size_t>(bytes.size()) < 32 + n * sizeof(double)) {
        return false;
    }
    out->resize(n);
    std::memcpy(out->data(), bytes.constData() + 32, n * sizeof(double));
    return true;
}

/// 逐点相对误差的最大值。`denom` 取 max(|ref|, 1) 避免除零。
double max_rel_diff(const std::vector<double> &got, const std::vector<double> &ref)
{
    const std::size_t n = std::min(got.size(), ref.size());
    double worst = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        const double denom = std::max(std::fabs(ref[i]), 1.0);
        const double d = std::fabs(got[i] - ref[i]) / denom;
        worst = std::max(worst, d);
    }
    if (got.size() != ref.size()) {
        worst = 1e9; // 长度不等直接判最大差
    }
    return worst;
}

/// 角度端口的逐点误差：**按模 360 度算圆距离**，再除以 180 归一化。
///
/// 为什么不能用 `max_rel_diff`：`+180` 与 `-180` 是同一个方向，但线性相减得 360，
/// 相对差 = 360/180 = 2.0 —— 一条纯换算正确的输出会被判成"完全不一致"。
/// 2026-11-11 加 `plot.polar` 判据时就撞上这个：`f_r` 差 1.4e-17 全绿，`phases`
/// 报 2.0 全红，看着像算法错了，其实只差一个符号约定。
double max_angle_diff(const std::vector<double> &got, const std::vector<double> &ref)
{
    const std::size_t n = std::min(got.size(), ref.size());
    double worst = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        double d = std::fmod(std::fabs(got[i] - ref[i]), 360.0);
        if (d > 180.0) {
            d = 360.0 - d;
        }
        worst = std::max(worst, d / 180.0);
    }
    if (got.size() != ref.size()) {
        worst = 1e9;
    }
    return worst;
}

/// 一路输出与参照 qbin 的比对结果。
struct PortCheck
{
    const char *port;      ///< 引擎侧端口名（用于打印）
    const char *ref_name;  ///< 参照 qbin 的 `<page>.<ref_name>.qbin` 后缀
    const std::vector<double> *got;
    bool angle;            ///< 角度端口：按模 360 算圆距离
};

/// 把若干路输出逐点比参照；返回不一致的条数，`compared` 回填实际比了几路。
///
/// **一条都没比时调用方必须判 NOT_RUN**：探针跑完、退出码 0、却什么都没验证，
/// 是"假绿"最典型的形态。
int compare_ports(const std::string &inputs_dir, const std::string &page,
                  const std::vector<PortCheck> &checks, int *compared)
{
    int bad = 0;
    *compared = 0;
    for (const PortCheck &it : checks) {
        std::vector<double> ref;
        std::uint32_t rows = 0;
        std::uint32_t cols = 0;
        // 参照数组在 `out/data_m2c/`（不是 `data_m2c/`）
        const std::string path =
            inputs_dir + "/../out/data_m2c/" + page + "." + it.ref_name + ".qbin";
        if (!read_qbin(path, &ref, &rows, &cols)) {
            std::printf("[engine][SKIP] 没有参照 %s\n", path.c_str());
            continue;
        }
        // 引擎输出长度可能比参照多（容量是按 n/2+2 给的），只比参照那么多点
        std::vector<double> trimmed(
            it.got->begin(),
            it.got->begin() + static_cast<long>(std::min(it.got->size(), ref.size())));
        const double diff =
            it.angle ? max_angle_diff(trimmed, ref) : max_rel_diff(trimmed, ref);
        const bool ok = diff < 1e-9;
        ++(*compared);
        // **格式串里不放中文**：MSVC 的 printf 静态检查在"中文 + 多个 %"的串上会
        // 数错转换符（C4477 假告警：把 `%.3e` 算成第 4 个参数）。假告警比没有告警
        // 更坏——真错位时也一样只报一条 warning。拼好整行再 `%s` 出去。
        char line[256] = { 0 };
        std::snprintf(line, sizeof(line), "[engine] %-10s n=%zu/%zu  max_%s_diff=%.3e  %s", it.port,
                      trimmed.size(), ref.size(), it.angle ? "angle" : "rel", diff,
                      ok ? "MATCH" : "**MISMATCH**");
        std::printf("%s\n", line);
        if (!ok) {
            ++bad;
        }
    }
    return bad;
}

/// 收尾：把 bad/compared 翻译成退出码与那一行结论。
int finish(int bad, int compared)
{
    if (compared == 0) {
        std::printf("ENGINE_E2E_NOT_RUN：没有可比对的参照数组\n");
        return 2;
    }
    if (bad == 0) {
        std::printf("ENGINE_E2E_OK（%d 路逐点一致）\n", compared);
        return 0;
    }
    std::printf("ENGINE_E2E_DIFF (%d 路不一致)\n", bad);
    return 1;
}

/// 找 `dva_engine_m2c.dll`。
///
/// **不能只按 cwd 找**：`plot_probe.exe` 落在 `bin/Release/` 或 `probe/Release/`，
/// 而构建树名由 `dva/tools/build.sh` 决定（`build/win-release`、`build/kylin-*`…），
/// 写死 `build/plugins/...` 在别的树里必然落空，于是加载失败 → NOT_RUN，
/// 门禁看起来"没配环境"，实际是路径猜错了。这里从可执行文件所在目录**向上**找。
///
/// 顺序：环境变量（现场排查用）→ 可执行文件附近 → cwd 附近的旧形态。
std::string resolve_plugin_dll()
{
    QStringList cands;
    const QByteArray env = qgetenv("DVA_ENGINE_M2C_DLL");
    if (!env.isEmpty()) {
        cands << QString::fromLocal8Bit(env);
    }
    const QDir exe_dir(QCoreApplication::applicationDirPath());
    for (const char *cfg : { "Release", "Debug" }) {
        // bin/Release -> ../../plugins/...；probe/Release -> ../../../plugins/...
        for (int up = 1; up <= 4; ++up) {
            QString prefix;
            for (int i = 0; i < up; ++i) {
                prefix += "../";
            }
            cands << exe_dir.filePath(prefix + "plugins/engine.m2c/" + cfg
                                      + "/dva_engine_m2c.dll");
        }
    }
    for (const char *cfg : { "Release", "Debug" }) {
        cands << QString("build/plugins/engine.m2c/%1/dva_engine_m2c.dll").arg(cfg)
              << QString("build-ui/plugins/engine.m2c/%1/dva_engine_m2c.dll").arg(cfg);
    }
    for (const QString &c : cands) {
        if (QFileInfo::exists(c)) {
            return QFileInfo(c).absoluteFilePath().toStdString();
        }
    }
    return std::string();
}

/// `spectrum.bode`：`in_d.mbin`（12000 点），fs=12000。
int run_bode(bridge::plugin_ref plugin, const std::string &inputs_dir,
             const std::string &page)
{
    std::vector<double> data;
    const std::string mbin = inputs_dir + "/in_d.mbin";
    if (!read_mbin(mbin, &data)) {
        const QString qp = QString::fromStdString(mbin);
        std::printf("[engine][FAIL] 读不到 %s（exists=%d, 长度=%d）\n", mbin.c_str(),
                    QFile::exists(qp) ? 1 : 0, qp.size());
        return 2;
    }
    std::printf("[engine] 输入 %zu 点（in_d.mbin）\n", data.size());

    // 参数名取自 `ops/catalog.json` 的 params
    const double fs = 12000.0;
    const double n = static_cast<double>(data.size());
    std::vector<double> freq(data.size() / 2 + 2);
    std::vector<double> mag(freq.size());
    std::vector<double> phase(freq.size());
    char diag_buf[4096] = { 0 };

    std::vector<bridge::value> inputs;
    inputs.push_back(bridge::value::from_f64("data", data.data(), data.size()));
    inputs.push_back(bridge::value::from_f64("fs", &fs, 1));
    inputs.push_back(bridge::value::from_f64("n", &n, 1));

    std::vector<bridge::value> outputs;
    outputs.push_back(bridge::value::writable_f64("freq", freq.data(), freq.size()));
    outputs.push_back(bridge::value::writable_f64("mag_db", mag.data(), mag.size()));
    outputs.push_back(bridge::value::writable_f64("phase_deg", phase.data(), phase.size()));
    outputs.push_back(bridge::value::writable_utf8("diagnostics", diag_buf, sizeof(diag_buf)));

    const bridge::invoke_reply reply =
        bridge::invoke(plugin, nullptr, "spectrum.bode", inputs, outputs);
    std::printf("[engine] invoke status=%u ok=%d\n", reply.status, reply.ok() ? 1 : 0);
    if (!reply.ok()) {
        std::printf("[engine][FAIL] 引擎返回 %s\n", reply.error.c_str());
        return 1;
    }

    const PortCheck checks[] = {
        { "freq", "freq", &freq, false },
        { "mag_db", "mag", &mag, false },
        { "phase_deg", "phase", &phase, true }, // deg，且 ±180 会绕回
    };
    int compared = 0;
    const int bad = compare_ports(inputs_dir, page, std::vector<PortCheck>(checks, checks + 3),
                                  &compared);
    return finish(bad, compared);
}

/// `plot.polar`：`in_d50.mbin`（50000 点，**不是** `in_d.mbin`），fs=12000。
///
/// 为什么这条必须存在：`plot.polar` 的 `phases` 在 `ops/catalog.json` 里声明
/// `unit:"deg"`，而 `m2c::polar_plot` 复刻的是 MATLAB 的 `angle()`——**弧度**。
/// 2026-11-11 的"极坐标只剩一根横线"就是引擎少做了一次 rad→deg。
/// 这条比对是它唯一的判据：参照 `polar.theta.qbin` 是度，引擎要是退回弧度，
/// 最大相对差会到 1e0 量级，这里必红。
int run_polar(bridge::plugin_ref plugin, const std::string &inputs_dir,
              const std::string &page)
{
    std::vector<double> data;
    const std::string mbin = inputs_dir + "/in_d50.mbin";
    if (!read_mbin(mbin, &data)) {
        const QString qp = QString::fromStdString(mbin);
        std::printf("[engine][FAIL] 读不到 %s（exists=%d, 长度=%d）\n", mbin.c_str(),
                    QFile::exists(qp) ? 1 : 0, qp.size());
        return 2;
    }
    std::printf("[engine] 输入 %zu 点（in_d50.mbin）\n", data.size());

    // `case.json` 里这一页是 `PolarPlot(2,data[0:50000],fs,50000,0)`：
    // 只吃前 50000 点，fs 仍是 12000。**别拿 `in_d.mbin` 顶替**——长度不对，
    // 参照是 25001 点（50000/2+1），用 12000 点会得到 6001 点、逐点错位。
    const double fs = 12000.0;
    const double n = 50000.0;
    const std::size_t take = std::min<std::size_t>(data.size(), 50000);
    const std::size_t cap = take / 2 + 2;
    std::vector<double> phases(cap);
    std::vector<double> f_r(cap);
    char diag_buf[4096] = { 0 };

    std::vector<bridge::value> inputs;
    inputs.push_back(bridge::value::from_f64("data", data.data(), take));
    inputs.push_back(bridge::value::from_f64("fs", &fs, 1));
    inputs.push_back(bridge::value::from_f64("n", &n, 1));

    std::vector<bridge::value> outputs;
    outputs.push_back(bridge::value::writable_f64("phases", phases.data(), phases.size()));
    outputs.push_back(bridge::value::writable_f64("f_r", f_r.data(), f_r.size()));
    outputs.push_back(bridge::value::writable_utf8("diagnostics", diag_buf, sizeof(diag_buf)));

    const bridge::invoke_reply reply =
        bridge::invoke(plugin, nullptr, "plot.polar", inputs, outputs);
    std::printf("[engine] invoke status=%u ok=%d\n", reply.status, reply.ok() ? 1 : 0);
    if (!reply.ok()) {
        std::printf("[engine][FAIL] 引擎返回 %s\n", reply.error.c_str());
        return 1;
    }

    // 单位体检：声明 deg 的端口，值域必须落在 ±180。这一行不是判据（判据是下面的
    // 逐点比），但红了能一眼看出是"单位没换算"而不是"算法改了"。
    double peak = 0.0;
    for (double v : phases) {
        peak = std::max(peak, std::fabs(v));
    }
    std::printf("[engine] phases max|v| = %.6f（声明 unit=deg，应 <= 180）%s\n", peak,
                peak <= 180.0 + 1e-9 ? "" : "  <- 疑似弧度未换算");

    const PortCheck checks[] = {
        { "phases", "theta", &phases, true }, // deg，±180 会绕回
        { "f_r", "rho", &f_r, false },
    };
    int compared = 0;
    const int bad = compare_ports(inputs_dir, page, std::vector<PortCheck>(checks, checks + 2),
                                  &compared);
    return finish(bad, compared);
}

} // namespace

int run_engine_e2e(const std::string &inputs_dir, const std::string &page,
                   const std::string &catalog_path)
{
    (void)catalog_path;

    // 1) 加载本仓引擎插件（**走 ABI**，不是直接链静态库）
    // **先解析 manifest 再 load**：`load(const std::string&)` 那个重载是"库路径"，
    // 直接传 .json 会报 Win32 193（不是有效的 DLL）。两个重载签名只差一个类型，
    // 传错不会编译失败——这是接口设计上的坑，记在这里。
    const std::string manifest_path = "plugins/engine.m2c/engine.m2c.manifest.json";
    const bridge::manifest_result parsed = bridge::load_manifest(manifest_path);
    if (!parsed.ok) {
        std::printf("[engine][NOT_RUN] manifest 解析失败：%s\n", parsed.message.c_str());
        return 2;
    }
    // manifest 里没有 library 字段（m2c 的 manifest 只声明 entry_symbol），
    // 所以库路径要**显式补上**：`load_manifest` 会把它推成"与 manifest 同目录
    // 同 stem 的 .dll"（即 `plugins/engine.m2c/engine.m2c.dll`），而产物实际在
    // 构建树里，所以**无条件覆盖**。
    bridge::manifest decl = parsed.value;
    const std::string dll = resolve_plugin_dll();
    if (dll.empty()) {
        std::printf("[engine][NOT_RUN] 找不到 dva_engine_m2c.dll（可用 DVA_ENGINE_M2C_DLL 指定）\n");
        return 2;
    }
    decl.library_path = dll;
    std::printf("[engine] library=%s\n", decl.library_path.c_str());
    bridge::plugin_host host;
    const bridge::load_result loaded = host.load(decl);
    if (!loaded.ok) {
        std::printf("[engine][NOT_RUN] 加载插件失败：%s\n", loaded.error.c_str());
        return 2;
    }
    const bridge::plugin_ref plugin = host.plugins().at(0);
    std::printf("[engine] 插件已加载：%s\n", loaded.info.module_id.c_str());

    // 2) 按 page 分派。**未知 page 必须 NOT_RUN**：静默返回 0 会让门禁以为验过了。
    if (page == "bode") {
        return run_bode(plugin, inputs_dir, page);
    }
    if (page == "polar") {
        return run_polar(plugin, inputs_dir, page);
    }
    std::printf("[engine][NOT_RUN] 这一页还没有引擎端到端判据：%s\n", page.c_str());
    return 2;
}

} // namespace probe
} // namespace dva
