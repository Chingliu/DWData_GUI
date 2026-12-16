// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// engine.m2c 的唯一导出符号（设计 §5.2：只导 dva_module_entry）。
// 三个元 op（catalog / plan / configure）在 S2 落地；分析算子从 S3 起接 m2c。

#include "dva/abi/dva_abi.h"

// 本文件承载的规格（trace_specs 要求实现文件里能 grep 到 REQ id）：
// REQ-ANA-001 频谱类 / REQ-ANA-002 时频类 / REQ-ANA-003 变转速 / REQ-ANA-004 分解类 /
// REQ-ANA-005 滤波与降采样 / REQ-ANA-006 特征 / REQ-ANA-007 齿轮 / REQ-ANA-008 引擎元算子

#include "analysis.h"
#include "catalog_data.h"
#include "dva/json/Json.h"
#include "fft_backend.h"
#include "dispatch.h"

#if DVA_ENGINE_WITH_M2C
#  include "m2c/m2c.hpp"
#endif

#include <atomic>
#include <cstring>
#include <string>
#include <string_view>

namespace dva {
namespace engine {

namespace {

std::atomic<int> g_in_flight{0};

const char *const kModuleId = "org.dva.engine.m2c";
const char *const kModuleVersion = "0.1.0-p4";

/// 找命名输入。**只用名字**，不用位置（设计 §4.6.2 的命名参数）。
const dva_value *find_input(const dva_value *inputs, uint32_t count, const char *name)
{
    for (uint32_t i = 0; i < count; ++i) {
        if (inputs[i].name != nullptr && std::strcmp(inputs[i].name, name) == 0) {
            return &inputs[i];
        }
    }
    return nullptr;
}

uint32_t do_catalog(dva_value *outputs, uint32_t output_count, char *error, uint64_t cap,
                    uint64_t *required)
{
    if (output_count < 1) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required, "engine.catalog 需要 1 个输出");
    }
    const char *json = catalog_json();
    OutputBatch batch(outputs, 1u);
    batch.add_text(json, std::strlen(json));
    return batch.commit(error, cap, required);
}

uint32_t do_configure(const dva_value *inputs, uint32_t input_count, dva_value *outputs,
                      uint32_t output_count, char *error, uint64_t cap, uint64_t *required)
{
    // 事务式（P4 审查 R03）：解析 → 校验 → 预检输出 → 查在飞 → 提交配置 → 写输出。
    // 任何一步失败都不许留下"后端已经切走、调用方却收到失败"的半提交状态。
    // P4 之前 select_backend() 在 output_count 检查之前就落了状态，那是可观测的副作用。
    const dva_value *backend = find_input(inputs, input_count, "fft_backend");
    if (backend == nullptr || backend->data == nullptr || backend->byte_size == 0) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required,
                    "缺少参数 \"fft_backend\"，本算子接受：fft_backend");
    }
    const auto *name = static_cast<const char *>(backend->data);
    const std::size_t length = static_cast<std::size_t>(backend->byte_size);
    const std::string_view text(name, length);
    const char *effective = nullptr;
    if (!parse_backend_name(text, &effective)) {
        return fail(DVA_STATUS_INVALID_VALUE, error, cap, required,
                    "未知的 fft_backend；允许 pocketfft 或 fftw");
    }
    // 未编入 FFTW 的构建里 `fft_backend_name()` 恒返回 "pocketfft"（fft.cpp 的
    // !M2C_WITH_FFTW 分支），于是"请求的名字 != 拿回来的名字"就是"本构建没编它"。
    // 必须在这里报 UNSUPPORTED：放过去会让 configure 返回 applied=1 而实际仍是
    // pocketfft —— 那正是目录/诊断"能力虚报"的同一类缺陷。
    if (text != std::string_view(effective)) {
        return fail(DVA_STATUS_UNSUPPORTED, error, cap, required,
                    "本构建未编入该 FFT 后端（只编了 pocketfft）");
    }
    if (output_count < 2) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required, "engine.configure 需要 2 个输出");
    }
    // 输出顺序按目录契约：outputs[0]=applied(f64)，outputs[1]=active_backend(utf8)。
    // 回填的是**生效的后端**而不是请求的后端：调用方要能确认接下来会拿到什么。
    OutputBatch batch(outputs, 2u);
    batch.add_f64(1.0);
    batch.add_text(effective, std::strlen(effective));
    // 先预检输出：装不下就不许动后端状态。
    uint32_t status = batch.precheck(error, cap, required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    // 有在飞调用时拒绝：切换是会话级动作，跑到一半换后端会让同一次分析自相矛盾
    // （§6.8.3 前提 5）。
    if (g_in_flight.load() != 0) {
        return fail(DVA_STATUS_INVALID_VALUE, error, cap, required,
                    "有在飞调用，拒绝切换 FFT 后端（§6.8.3 前提 5）");
    }
    const char *applied = nullptr;
    if (!select_backend(text, &applied)) {
        return fail(DVA_STATUS_INVALID_VALUE, error, cap, required,
                    "未知的 fft_backend；允许 pocketfft 或 fftw");
    }
    // select_backend 已成功，剩下的只有 memcpy，不可能再失败。
    return batch.commit(error, cap, required);
}

uint32_t do_plan(const dva_value *inputs, uint32_t input_count, dva_value *outputs,
                 uint32_t output_count, char *error, uint64_t cap, uint64_t *required)
{
    const dva_value *op = find_input(inputs, input_count, "op_id");
    if (op == nullptr || op->data == nullptr || op->byte_size == 0) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required,
                    "缺少参数 \"op_id\"，本算子接受：op_id, params");
    }
    const char *op_id = static_cast<const char *>(op->data);
    const std::size_t length = static_cast<std::size_t>(op->byte_size);
    std::string_view name(op_id, length);

    // params 是可选输入（UTF8 JSON）。只取影响形状的四个键：n / threshold / k / l。
    // **缺** params 合法（按零参数算形状）；**给了但解析不了**必须报错——
    // 否则调用方拿到的是一个用零算出来的形状，看起来成功、实际错，比失败更难查
    // （P4 审查 R07 要求"参数非法"是可区分的一态）。
    PlanParams plan_params;
    if (const dva_value *raw = find_input(inputs, input_count, "params");
        raw != nullptr && raw->data != nullptr && raw->byte_size > 0) {
        json::Document doc;
        json::ParseError parse_error;
        if (!doc.parse(std::string_view(static_cast<const char *>(raw->data),
                                        static_cast<std::size_t>(raw->byte_size)),
                       &parse_error)) {
            return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required,
                        "参数 \"params\" 不是合法 JSON，engine.plan 无法据此计算输出形状");
        }
        const json::Value root = doc.root();
        plan_params.n = root.member("n").number(0.0);
        plan_params.has_n = plan_params.n > 0.0;
        plan_params.threshold = root.member("threshold").number(0.0);
        plan_params.k = root.member("k").number(0.0);
        plan_params.l = root.member("l").number(0.0);
    }
    std::string text = plan_json(name, plan_params);
    if (text.empty()) {
        // 空串有两个来源，必须分开报（P4 审查 R07）：
        //   * 内嵌目录解析失败 → 插件缺陷，所有 op 都查不到；
        //   * op 确实不在目录里 → 正常的未知输入。
        // P4 之前两种都报"尚未实现该算子（S2 只覆盖 plot.orbit / gear.fixed / gear.planet）"，
        // 既是过期文案，又会把"目录坏了"引向"没实现"这个错误方向。
        if (!plan_catalog_ready()) {
            return fail(DVA_STATUS_INTERNAL_ERROR, error, cap, required,
                        "插件内嵌的算子目录不可解析，engine.plan 不可用（插件缺陷）");
        }
        return fail(DVA_STATUS_UNSUPPORTED, error, cap, required,
                    "engine.plan 不认识的 op_id（不在算子目录里）");
    }
    if (output_count < 3) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required, "engine.plan 需要 3 个输出");
    }
    OutputBatch batch(outputs, 3u);
    batch.add_text(text.c_str(), text.size());
    batch.add_f64(1.0);
    batch.add_f64(1.0);
    return batch.commit(error, cap, required);
}

#if DVA_ENGINE_WITH_M2C

/// 读角度单位：缺省 deg（§15 第 3 项：默认按度，物理正确；rad 仅用于复刻原 bug）。
bool angle_in_degrees(const dva_value *inputs, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i) {
        if (inputs[i].name != nullptr && std::strcmp(inputs[i].name, "angle_unit") == 0
            && inputs[i].data != nullptr) {
            const char *text = static_cast<const char *>(inputs[i].data);
            const std::size_t length = static_cast<std::size_t>(inputs[i].byte_size);
            return !(length == 3 && std::memcmp(text, "rad", 3) == 0);
        }
    }
    return true;
}

uint32_t do_orbit(const dva_value *inputs, uint32_t input_count, dva_value *outputs,
                  uint32_t output_count, char *error, uint64_t cap, uint64_t *required)
{
    const double *x = nullptr;
    const double *y = nullptr;
    std::uint64_t nx = 0;
    std::uint64_t ny = 0;
    if (!read_vec(inputs, input_count, "x", &x, &nx) || !read_vec(inputs, input_count, "y", &y, &ny)) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required,
                    "缺少参数 \"x\" 或 \"y\"（都是 f64_vec），本算子接受：x, y");
    }
    if (nx != ny) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required, "x 与 y 长度必须相同");
    }
    if (output_count < 3) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required, "plot.orbit 需要 3 个输出");
    }
    const Timer timer;
    m2c::Vec vx(x, x + nx);
    m2c::Vec vy(y, y + ny);
    m2c::Vec xo;
    m2c::Vec yo;
    const m2c::Status status = m2c::orbit_plot(vx, vy, xo, yo);
    if (status != m2c::Status::Ok) {
        return fail(DVA_STATUS_INVALID_VALUE, error, cap, required, m2c::last_error().c_str());
    }
    uint32_t st = 0;
    OutputBatch batch(outputs, 2u); // 最后一个输出是 diagnostics，不参与全量预检
    batch.add_vec(xo.data(), xo.size());
    batch.add_vec(yo.data(), yo.size());
    st = batch.commit(error, cap, required);
    if (st != DVA_STATUS_OK) {
        return st;
    }
    Diagnostics diag;
    diag.op_id = "plot.orbit";
    diag.fft_backend = "none";
    return finish_call(diag, timer, nx, xo.size() + yo.size(), inputs, input_count, &outputs[2]);
}

uint32_t do_gear(bool planet, const dva_value *inputs, uint32_t input_count, dva_value *outputs,
                 uint32_t output_count, char *error, uint64_t cap, uint64_t *required)
{
    const char *names_fixed[] = {"r1", "z1", "z2", "n", "d", "dd", "angle"};
    const char *names_planet[] = {"r1", "zr", "zs", "zp", "i", "n", "d", "dd", "angle"};
    const char *const *names = planet ? names_planet : names_fixed;
    const std::size_t count = planet ? 9u : 7u;
    double values[9] = {};
    for (std::size_t i = 0; i < count; ++i) {
        if (!read_f64(inputs, input_count, names[i], &values[i])) {
            std::string msg = std::string("缺少参数 \"") + names[i] + "\"";
            return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required, msg.c_str());
        }
    }
    const bool deg = angle_in_degrees(inputs, input_count);
    const std::uint32_t need = planet ? 10u : 7u; // 9/6 个标量 + diagnostics
    if (output_count < need) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required, "输出个数不足");
    }

    const Timer timer;
    double out_values[9] = {};
    std::uint32_t scalar_count = 0;
    if (planet) {
        m2c::GearPlanet result;
        const m2c::Status st = m2c::gear_planet(values[0], values[1], values[2], values[3], values[4],
                                                values[5], values[6], values[7], values[8], deg, result);
        if (st != m2c::Status::Ok) {
            return fail(DVA_STATUS_INVALID_VALUE, error, cap, required, m2c::last_error().c_str());
        }
        out_values[0] = result.K;
        out_values[1] = result.r2;
        out_values[2] = result.fm;
        out_values[3] = result.f1;
        out_values[4] = result.f2;
        out_values[5] = result.f3;
        out_values[6] = result.BPFO;
        out_values[7] = result.BPFI;
        out_values[8] = result.BFS;
        scalar_count = 9;
    } else {
        m2c::GearFixed result;
        const m2c::Status st = m2c::gear_fixed(values[0], values[1], values[2], values[3], values[4],
                                               values[5], values[6], deg, result);
        if (st != m2c::Status::Ok) {
            return fail(DVA_STATUS_INVALID_VALUE, error, cap, required, m2c::last_error().c_str());
        }
        out_values[0] = result.K;
        out_values[1] = result.r2;
        out_values[2] = result.fm;
        out_values[3] = result.BPFO;
        out_values[4] = result.BPFI;
        out_values[5] = result.BFS;
        scalar_count = 6;
    }

    OutputBatch batch(outputs, scalar_count);
    for (std::uint32_t i = 0; i < scalar_count; ++i) {
        batch.add_f64(out_values[i]);
    }
    const std::uint32_t st = batch.commit(error, cap, required);
    if (st != DVA_STATUS_OK) {
        return st;
    }
    Diagnostics diag;
    diag.op_id = planet ? "gear.planet" : "gear.fixed";
    diag.fft_backend = "none";
    return finish_call(diag, timer, 0u, static_cast<std::uint64_t>(scalar_count), inputs, input_count,
                  &outputs[scalar_count]);
}

uint32_t do_bode(const dva_value *inputs, uint32_t input_count, dva_value *outputs,
                 uint32_t output_count, char *error, uint64_t cap, uint64_t *required)
{
    m2c::Vec data;
    double fs = 0.0;
    double n = 0.0;
    if (!read_data_fs_n(inputs, input_count, &data, &fs, &n)) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required,
                    "参数非法：需要 data(f64_vec)、fs(>0)，可选 n<=len(data)");
    }
    if (output_count < 4) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required,
                    "spectrum.bode 需要 4 个输出（freq/mag_db/phase_deg/diagnostics）");
    }
    const Timer timer;
    m2c::Vec freq;
    m2c::Vec mag_db;
    m2c::Vec phase_deg;
    const m2c::Status status = m2c::bode_plot(data, fs, n, freq, mag_db, phase_deg);
    if (status != m2c::Status::Ok) {
        return fail(DVA_STATUS_INVALID_VALUE, error, cap, required, m2c::last_error().c_str());
    }
    const m2c::Vec *vecs[3] = {&freq, &mag_db, &phase_deg};
    OutputBatch batch(outputs, 3u);
    for (int i = 0; i < 3; ++i) {
        batch.add_vec(vecs[i]->data(), vecs[i]->size());
    }
    const std::uint32_t st = batch.commit(error, cap, required);
    if (st != DVA_STATUS_OK) {
        return st;
    }
    Diagnostics diag;
    diag.op_id = "spectrum.bode";
    diag.fft_backend = effective_backend_name();
    return finish_call(diag, timer, data.size(), freq.size() + mag_db.size() + phase_deg.size(), inputs,
                  input_count, &outputs[3]);
}

uint32_t do_envelope(const dva_value *inputs, uint32_t input_count, dva_value *outputs,
                     uint32_t output_count, char *error, uint64_t cap, uint64_t *required)
{
    m2c::Vec data;
    double fs = 0.0;
    double n = 0.0;
    if (!read_data_fs_n(inputs, input_count, &data, &fs, &n)) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required,
                    "参数非法：需要 data(f64_vec)、fs(>0)，可选 n<=len(data)");
    }
    if (output_count < 3) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required,
                    "spectrum.envelope 需要 3 个输出（freq/mag/diagnostics）");
    }
    const Timer timer;
    m2c::Vec freq;
    m2c::Vec mag;
    const m2c::Status status = m2c::plotenvelope_f(data, fs, n, freq, mag);
    if (status != m2c::Status::Ok) {
        return fail(DVA_STATUS_INVALID_VALUE, error, cap, required, m2c::last_error().c_str());
    }
    OutputBatch batch(outputs, 2u);
    batch.add_vec(freq.data(), freq.size());
    batch.add_vec(mag.data(), mag.size());
    const std::uint32_t st = batch.commit(error, cap, required);
    if (st != DVA_STATUS_OK) {
        return st;
    }
    Diagnostics diag;
    diag.op_id = "spectrum.envelope";
    diag.fft_backend = effective_backend_name();
    return finish_call(diag, timer, data.size(), freq.size() + mag.size(), inputs, input_count,
                  &outputs[2]);
}

uint32_t do_order_fixed(const dva_value *inputs, uint32_t input_count, dva_value *outputs,
                        uint32_t output_count, char *error, uint64_t cap, uint64_t *required)
{
    m2c::Vec data;
    double fs = 0.0;
    double n = 0.0;
    if (!read_data_fs_n(inputs, input_count, &data, &fs, &n)) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required,
                    "参数非法：需要 data(f64_vec)、fs(>0)，可选 n<=len(data)");
    }
    double rpm = 0.0;
    if (!read_f64(inputs, input_count, "rpm", &rpm) || rpm <= 0.0) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required,
                    "缺少参数 \"rpm\"（>0，单位 rev/min），本算子接受：data, fs, n, rpm");
    }
    if (output_count < 3) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required,
                    "spectrum.order.fixed 需要 3 个输出（orders/amp/diagnostics）");
    }
    const Timer timer;
    m2c::Vec orders;
    m2c::Vec amp;
    const m2c::Status status = m2c::jcp(data, fs, n, rpm, orders, amp);
    if (status != m2c::Status::Ok) {
        return fail(DVA_STATUS_INVALID_VALUE, error, cap, required, m2c::last_error().c_str());
    }
    OutputBatch batch(outputs, 2u);
    batch.add_vec(orders.data(), orders.size());
    batch.add_vec(amp.data(), amp.size());
    const std::uint32_t st = batch.commit(error, cap, required);
    if (st != DVA_STATUS_OK) {
        return st;
    }
    Diagnostics diag;
    diag.op_id = "spectrum.order.fixed";
    diag.fft_backend = effective_backend_name();
    return finish_call(diag, timer, data.size(), orders.size() + amp.size(), inputs, input_count,
                  &outputs[2]);
}

uint32_t do_polar(const dva_value *inputs, uint32_t input_count, dva_value *outputs,
                  uint32_t output_count, char *error, uint64_t cap, uint64_t *required)
{
    m2c::Vec data;
    double fs = 0.0;
    double n = 0.0;
    if (!read_data_fs_n(inputs, input_count, &data, &fs, &n)) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required,
                    "参数非法：需要 data(f64_vec)、fs(>0)，可选 n<=len(data)");
    }
    if (output_count < 3) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required,
                    "plot.polar 需要 3 个输出（phases/f_r/diagnostics）");
    }
    const Timer timer;
    m2c::Vec phases;
    m2c::Vec f_r;
    const m2c::Status status = m2c::polar_plot(data, fs, n, phases, f_r);
    if (status != m2c::Status::Ok) {
        return fail(DVA_STATUS_INVALID_VALUE, error, cap, required, m2c::last_error().c_str());
    }
    // **弧度 → 度**：`ops/catalog.json` 把 `phases` 声明成 `unit:"deg"`（角度轴走
    // `PlotSpec.cpp:unit_for(kind==angle)` 的封闭词表，只认 "deg"），而
    // `m2c::polar_plot` 复刻的是 MATLAB 的 `angle(X_f)`——**弧度**。
    //
    // 换算放在**适配层**，不动库函数：`polar__sine20_o0` 的 golden 是拿 MCR 的弧度
    // 数组逐位比的，库一改，那条证据就作废。端口契约在出口兑现。
    //
    // 漏了这一步的后果不是"差一点"：`QwtPolarRenderer` 按声明把值当度交给 Qwt，
    // 弧度值最多 3.14，整圈只画到 3.14° —— 2026-11-11 现场那张"一根横线"就是它。
    constexpr double kRadToDeg = 57.295779513082320876798154814105;
    for (double &v : phases) {
        v *= kRadToDeg;
    }
    OutputBatch batch(outputs, 2u);
    batch.add_vec(phases.data(), phases.size());
    batch.add_vec(f_r.data(), f_r.size());
    const std::uint32_t st = batch.commit(error, cap, required);
    if (st != DVA_STATUS_OK) {
        return st;
    }
    Diagnostics diag;
    diag.op_id = "plot.polar";
    diag.fft_backend = effective_backend_name();
    return finish_call(diag, timer, data.size(), phases.size() + f_r.size(), inputs, input_count,
                  &outputs[2]);
}

uint32_t do_order_variable(const dva_value *inputs, uint32_t input_count, dva_value *outputs,
                           uint32_t output_count, char *error, uint64_t cap, uint64_t *required)
{
    m2c::Vec data;
    double fs = 0.0;
    double n = 0.0;
    if (!read_data_fs_n(inputs, input_count, &data, &fs, &n)) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required,
                    "参数非法：需要 data(f64_vec)、fs(>0)，可选 n<=len(data)");
    }
    const double *speed = nullptr;
    std::uint64_t speed_count = 0;
    double fs_speed = 0.0;
    if (!read_vec(inputs, input_count, "speed", &speed, &speed_count)
        || !read_f64(inputs, input_count, "fs_speed", &fs_speed) || fs_speed <= 0.0) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required,
                    "缺少参数 \"speed\"(f64_vec) 或 \"fs_speed\"(>0)，本算子接受：data, fs, n, speed, fs_speed");
    }
    // 转速必须**单调**：递增或递减皆可，且允许相邻相等。
    //
    // 口径与 MATLAB 原函数一致——`jcp_v.m:21-28` 是
    // `increasing = all(diff(speed) >= 0)` / `decreasing = all(diff(speed) <= 0)`，
    // 两者都允许等值步长，也允许整段降速（coast-down）。
    //
    // 旧实现要求**严格递增**（`speed[i] > speed[i-1]`），会把两类合法输入拒掉：
    //   1) 升速数据里的恒速平台段（`diff == 0`）——真实升速试验几乎必有；
    //   2) 整段降速数据。
    // 同一个文件在旧 WinForm 里能算、在这里报"转速非单调"，是**结论相反**，
    // 不是"更严格所以更好"。
    //
    // 方向由**第一个非零步长**确定，之后出现反向步长才算真非单调（设计 §7.2
    // 要求指出第一个违反点）。全等值的转速序列在这里放行，由
    // `angle_resample` 如实报"累积角度不足以进行插值"——那才是它的真实原因。
    {
        int direction = 0; // +1 递增 / -1 递减 / 0 = 前面全是等值，尚未确定
        for (std::uint64_t i = 1; i < speed_count; ++i) {
            const double step = speed[i] - speed[i - 1];
            if (step == 0.0) {
                continue;
            }
            const int sign = step > 0.0 ? 1 : -1;
            if (direction == 0) {
                direction = sign;
                continue;
            }
            if (sign != direction) {
                char text[192] = {};
                std::snprintf(text, sizeof(text),
                              "转速非单调：第 %llu 点 %g 与前一点 %g 反向（整体%s，下标从 0 起）",
                              static_cast<unsigned long long>(i), speed[i], speed[i - 1],
                              direction > 0 ? "递增" : "递减");
                return fail(DVA_STATUS_INVALID_VALUE, error, cap, required, text);
            }
        }
    }
    if (output_count < 3) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required,
                    "spectrum.order.variable 需要 3 个输出（freq/amp/diagnostics）");
    }
    const Timer timer;
    m2c::Vec speed_vec(speed, speed + speed_count);
    m2c::Vec freq;
    m2c::Vec amp;
    const m2c::Status status = m2c::jcp_v(data, fs, n, speed_vec, fs_speed, freq, amp);
    if (status != m2c::Status::Ok) {
        return fail(DVA_STATUS_INVALID_VALUE, error, cap, required, m2c::last_error().c_str());
    }
    OutputBatch batch(outputs, 2u);
    batch.add_vec(freq.data(), freq.size());
    batch.add_vec(amp.data(), amp.size());
    const std::uint32_t st = batch.commit(error, cap, required);
    if (st != DVA_STATUS_OK) {
        return st;
    }
    Diagnostics diag;
    diag.op_id = "spectrum.order.variable";
    diag.fft_backend = effective_backend_name();
    return finish_call(diag, timer, data.size(), freq.size() + amp.size(), inputs, input_count,
                  &outputs[2]);
}

uint32_t do_waterfall(const dva_value *inputs, uint32_t input_count, dva_value *outputs,
                      uint32_t output_count, char *error, uint64_t cap, uint64_t *required)
{
    m2c::Vec data;
    double fs = 0.0;
    double n = 0.0;
    if (!read_data_fs_n(inputs, input_count, &data, &fs, &n)) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required,
                    "参数非法：需要 data(f64_vec)、fs(>0)，可选 n<=len(data)");
    }
    double select_fs = 0.0;
    if (!read_f64(inputs, input_count, "select_fs", &select_fs) || select_fs <= 0.0) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required,
                    "缺少参数 \"select_fs\"(>0, Hz)，本算子接受：data, fs, n, select_fs");
    }
    if (output_count < 7) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required,
                    "timefreq.waterfall 需要 7 个输出（t/f/amp/amp_rows/amp_cols/amp_at_fs/diagnostics）");
    }
    const Timer timer;
    m2c::Vec t;
    m2c::Vec f;
    m2c::Matrix amp;
    m2c::Vec amp_at_fs;
    const m2c::Status status = m2c::waterfall_plot(data, fs, n, select_fs, t, f, amp, amp_at_fs);
    if (status != m2c::Status::Ok) {
        return fail(DVA_STATUS_INVALID_VALUE, error, cap, required, m2c::last_error().c_str());
    }
    OutputBatch batch(outputs, 6u);
    batch.add_vec(t.data(), t.size());
    batch.add_vec(f.data(), f.size());
    batch.add_matrix(amp.v.data(), amp.v.size(), static_cast<std::uint64_t>(amp.rows),
                     static_cast<std::uint64_t>(amp.cols));
    batch.add_vec(amp_at_fs.data(), amp_at_fs.size());
    const std::uint32_t st = batch.commit(error, cap, required);
    if (st != DVA_STATUS_OK) {
        return st;
    }
    Diagnostics diag;
    diag.op_id = "timefreq.waterfall";
    diag.fft_backend = effective_backend_name();
    return finish_call(diag, timer, data.size(),
                  t.size() + f.size() + amp.v.size() + amp_at_fs.size(), inputs, input_count,
                  &outputs[6]);
}

uint32_t do_lttb(const dva_value *inputs, uint32_t input_count, dva_value *outputs,
                 uint32_t output_count, char *error, uint64_t cap, uint64_t *required)
{
    m2c::Vec data;
    double fs = 0.0;
    double n = 0.0;
    if (!read_data_fs_n(inputs, input_count, &data, &fs, &n)) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required,
                    "参数非法：需要 data(f64_vec)、fs(>0)，可选 n<=len(data)");
    }
    double threshold = 0.0;
    if (!read_f64(inputs, input_count, "threshold", &threshold) || threshold < 3.0) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required,
                    "缺少参数 \"threshold\"（>=3 的目标点数），本算子接受：data, fs, threshold");
    }
    if (threshold >= n) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required,
                    "目标点数不小于输入点数，无需降采样（不静默放行）");
    }
    if (output_count < 5) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, cap, required,
                    "display.lttb 需要 5 个输出（t/d/t_sampled/sampled/diagnostics）");
    }
    const Timer timer;
    m2c::Vec t;
    m2c::Vec d;
    m2c::Vec t_sampled;
    m2c::Vec sampled;
    const m2c::Status status = m2c::lttb_process(data, fs, static_cast<int>(threshold), t, d,
                                                 t_sampled, sampled);
    if (status != m2c::Status::Ok) {
        return fail(DVA_STATUS_INVALID_VALUE, error, cap, required, m2c::last_error().c_str());
    }
    const m2c::Vec *vecs[4] = {&t, &d, &t_sampled, &sampled};
    OutputBatch batch(outputs, 4u);
    for (int i = 0; i < 4; ++i) {
        batch.add_vec(vecs[i]->data(), vecs[i]->size());
    }
    const std::uint32_t st = batch.commit(error, cap, required);
    if (st != DVA_STATUS_OK) {
        return st;
    }
    Diagnostics diag;
    diag.op_id = "display.lttb";
    diag.fft_backend = "none";
    return finish_call(diag, timer, data.size(),
                  t.size() + d.size() + t_sampled.size() + sampled.size(), inputs, input_count,
                  &outputs[4]);
}

#endif // DVA_ENGINE_WITH_M2C

uint32_t DVA_CALL invoke_impl(void *, const char *op_id, const dva_value *inputs, uint32_t input_count,
                              dva_value *outputs, uint32_t output_count, char *error,
                              uint64_t error_capacity, uint64_t *error_required)
{
    if (op_id == nullptr) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, error_capacity, error_required, "op_id 为空");
    }
    // 输入与输出不得重叠（ABI-SPEC §5.1）：重叠是未定义行为，插件必须主动拒绝，
    // 而不是把调用方的输入用自己的输出覆盖掉。放在入口统一做——26 个 op 各写一遍
    // 必然有漏的，漏掉的那个就是"结果错但不报错"。
    if (inputs_alias_outputs(inputs, input_count, outputs, output_count)) {
        return fail(DVA_STATUS_INVALID_ARGUMENT, error, error_capacity, error_required,
                    "输入与输出缓冲重叠（ABI-SPEC §5.1 禁止别名）");
    }
    // configure 是**控制操作**，不计入在飞数：它要判断的正是"别人在飞吗"。
    // 2026-10-25 实测：先自增再判断，会让 configure 永远看到自己在飞 -> 必然被拒。
    if (std::strcmp(op_id, "engine.configure") == 0) {
        return do_configure(inputs, input_count, outputs, output_count, error, error_capacity,
                            error_required);
    }

    ++g_in_flight;
    uint32_t status = DVA_STATUS_UNSUPPORTED;
    if (std::strcmp(op_id, "engine.catalog") == 0) {
        status = do_catalog(outputs, output_count, error, error_capacity, error_required);
    } else if (std::strcmp(op_id, "engine.plan") == 0) {
        status = do_plan(inputs, input_count, outputs, output_count, error, error_capacity,
                         error_required);
#if DVA_ENGINE_WITH_M2C
    } else if (std::strcmp(op_id, "plot.orbit") == 0) {
        status = do_orbit(inputs, input_count, outputs, output_count, error, error_capacity,
                          error_required);
    } else if (std::strcmp(op_id, "gear.fixed") == 0) {
        status = do_gear(false, inputs, input_count, outputs, output_count, error, error_capacity,
                         error_required);
    } else if (std::strcmp(op_id, "spectrum.bode") == 0) {
        status = do_bode(inputs, input_count, outputs, output_count, error, error_capacity,
                         error_required);
    } else if (std::strcmp(op_id, "spectrum.order.fixed") == 0) {
        status = do_order_fixed(inputs, input_count, outputs, output_count, error, error_capacity,
                                error_required);
    } else if (std::strcmp(op_id, "display.lttb") == 0) {
        status = do_lttb(inputs, input_count, outputs, output_count, error, error_capacity,
                         error_required);
    } else if (std::strcmp(op_id, "timefreq.waterfall") == 0) {
        status = do_waterfall(inputs, input_count, outputs, output_count, error, error_capacity,
                              error_required);
    } else if (std::strcmp(op_id, "spectrum.order.variable") == 0) {
        status = do_order_variable(inputs, input_count, outputs, output_count, error,
                                   error_capacity, error_required);
    } else if (std::strcmp(op_id, "plot.polar") == 0) {
        status = do_polar(inputs, input_count, outputs, output_count, error, error_capacity,
                          error_required);
    } else if (std::strcmp(op_id, "spectrum.envelope") == 0) {
        status = do_envelope(inputs, input_count, outputs, output_count, error, error_capacity,
                             error_required);
    } else if (std::strcmp(op_id, "gear.planet") == 0) {
        status = do_gear(true, inputs, input_count, outputs, output_count, error, error_capacity,
                         error_required);
    } else if (std::strcmp(op_id, "timefreq.order_rpm") == 0) {
        status = do_timefreq_order_rpm(inputs, input_count, outputs, output_count, error,
                                       error_capacity, error_required);
    } else if (std::strcmp(op_id, "timefreq.order_rpm.variable") == 0) {
        status = do_timefreq_order_rpm_variable(inputs, input_count, outputs, output_count, error,
                                                error_capacity, error_required);
    } else if (std::strcmp(op_id, "timefreq.freq_rpm") == 0) {
        status = do_timefreq_freq_rpm(inputs, input_count, outputs, output_count, error,
                                      error_capacity, error_required);
    } else if (std::strcmp(op_id, "timefreq.freq_rpm.variable") == 0) {
        status = do_timefreq_freq_rpm_variable(inputs, input_count, outputs, output_count, error,
                                               error_capacity, error_required);
    } else if (std::strcmp(op_id, "timefreq.freq_time") == 0) {
        status = do_timefreq_freq_time(inputs, input_count, outputs, output_count, error,
                                       error_capacity, error_required);
    } else if (std::strcmp(op_id, "order.track") == 0) {
        status = do_order_track(inputs, input_count, outputs, output_count, error, error_capacity,
                                error_required);
    } else if (std::strcmp(op_id, "filter.morphology") == 0) {
        status = do_morphology(inputs, input_count, outputs, output_count, error, error_capacity,
                               error_required);
    } else if (std::strcmp(op_id, "feature.analysis") == 0) {
        status = do_feature_analysis(inputs, input_count, outputs, output_count, error,
                                     error_capacity, error_required);
    } else if (std::strcmp(op_id, "decomp.emd.all") == 0) {
        status = do_emd_all(inputs, input_count, outputs, output_count, error, error_capacity,
                            error_required);
    } else if (std::strcmp(op_id, "decomp.emd.selected") == 0) {
        status = do_emd_selected(inputs, input_count, outputs, output_count, error,
                                 error_capacity, error_required);
    } else if (std::strcmp(op_id, "decomp.eemd.all") == 0) {
        status = do_eemd_all(inputs, input_count, outputs, output_count, error, error_capacity,
                             error_required);
    } else if (std::strcmp(op_id, "decomp.eemd.selected") == 0) {
        status = do_eemd_selected(inputs, input_count, outputs, output_count, error,
                                  error_capacity, error_required);
    } else if (std::strcmp(op_id, "decomp.vmd.all") == 0) {
        status = do_vmd_all(inputs, input_count, outputs, output_count, error, error_capacity,
                            error_required);
    } else if (std::strcmp(op_id, "decomp.vmd.selected") == 0) {
        status = do_vmd_selected(inputs, input_count, outputs, output_count, error,
                                 error_capacity, error_required);
    } else if (std::strcmp(op_id, "trend.svm") == 0) {
        status = do_trend_svm(inputs, input_count, outputs, output_count, error, error_capacity,
                              error_required);
#endif
    } else {
        status = fail(DVA_STATUS_UNSUPPORTED, error, error_capacity, error_required,
                      "未知 op_id（不在算子目录里）");
    }
    --g_in_flight;
    return status;
}

} // namespace

uint32_t DVA_CALL module_entry(uint32_t host_major, uint32_t host_minor, dva_module_api *out_api)
{
    if (out_api == nullptr || out_api->struct_size < DVA_ABI_API_V1_0_SIZE) {
        return DVA_STATUS_INVALID_ARGUMENT;
    }
    if (host_major != DVA_ABI_MAJOR || !DVA_ABI_HOST_MINOR_ACCEPTED(host_minor)) {
        return DVA_STATUS_ABI_MISMATCH;
    }
    const uint32_t capacity = out_api->struct_size;
    std::memset(out_api, 0, capacity);
    out_api->abi_major = DVA_ABI_MAJOR;
    out_api->abi_minor = DVA_ABI_MINOR;
    out_api->module_id = kModuleId;
    out_api->module_version = kModuleVersion;
    out_api->invoke = &invoke_impl;
    out_api->struct_size = capacity < sizeof(dva_module_api) ? capacity : sizeof(dva_module_api);
    return DVA_STATUS_OK;
}

} // namespace engine
} // namespace dva

extern "C" DVA_ABI_EXPORT uint32_t DVA_CALL dva_module_entry(uint32_t host_major,
                                                            uint32_t host_minor,
                                                            dva_module_api *out_api)
{
    return dva::engine::module_entry(host_major, host_minor, out_api);
}
