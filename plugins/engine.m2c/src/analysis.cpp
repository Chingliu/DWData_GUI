// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// P4-S3 后半段算子。见 analysis.h 的说明。
//
// 三条统一纪律（与 S3 前段一致，不是这里另立规矩）：
//   1. 参数按**名字**取，缺了就点名报出来（DEV-007：参数名是契约面）；
//   2. 越界/退化输入一律**拒绝**，不静默截断、不静默放行（C-18）；
//   3. 成功路径必须产出完整 diagnostics（设计 §7.7），耗时与规模由 finish_call 统一填。

#include "analysis.h"

#include "dispatch.h"
#include "fft_backend.h"

#if DVA_ENGINE_WITH_M2C
#  include "m2c/m2c.hpp"
#endif

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace dva {
namespace engine {

#if DVA_ENGINE_WITH_M2C

namespace {

/// 读一个"整数语义"的 f64 参数：非整数、超出 [lo, hi] 都拒绝。
bool read_int(const dva_value *inputs, std::uint32_t count, const char *name, int lo, int hi,
              int *out, std::string *why)
{
    double raw = 0.0;
    if (!read_f64(inputs, count, name, &raw)) {
        *why = std::string("缺少参数 \"") + name + "\"";
        return false;
    }
    const double rounded = std::floor(raw + 0.5);
    if (std::fabs(raw - rounded) > 1e-9) {
        *why = std::string("参数 \"") + name + "\" 必须是整数（收到 " + std::to_string(raw) + "）";
        return false;
    }
    if (rounded < static_cast<double>(lo) || rounded > static_cast<double>(hi)) {
        char text[128] = {};
        std::snprintf(text, sizeof(text), "参数 \"%s\" 超出范围 [%d, %d]（收到 %g）", name, lo, hi,
                      raw);
        *why = text;
        return false;
    }
    *out = static_cast<int>(rounded);
    return true;
}

/// 读转速序列（变转速算子的公共前置）：必须严格单调递增，报第一个违反点。
bool read_speed(const dva_value *inputs, std::uint32_t count, std::vector<double> *speed,
                double *fs_speed, std::string *why, bool *bad_value)
{
    *bad_value = false;
    const double *raw = nullptr;
    std::uint64_t elements = 0;
    if (!read_vec(inputs, count, "speed", &raw, &elements) || elements < 2) {
        *why = "缺少参数 \"speed\"（f64_vec，至少 2 点）";
        return false;
    }
    if (!read_f64(inputs, count, "fs_speed", fs_speed) || !(*fs_speed > 0.0)) {
        *why = "缺少参数 \"fs_speed\"（>0，Hz）";
        return false;
    }
    speed->assign(raw, raw + elements);
    for (std::size_t i = 1; i < speed->size(); ++i) {
        if (!((*speed)[i] > (*speed)[i - 1])) {
            char text[160] = {};
            std::snprintf(text, sizeof(text),
                          "转速非单调：第 %llu 点 %g 不大于前一点 %g（下标从 0 起）",
                          static_cast<unsigned long long>(i), (*speed)[i], (*speed)[i - 1]);
            *why = text;
            *bad_value = true; // 值非法（不是缺参数）：调用方据此选 INVALID_VALUE
            return false;
        }
    }
    return true;
}

/// 把 m2c::Status 翻成 ABI 状态码 + 中文诊断（m2c 的错误消息本来就是中文，直接透传）。
std::uint32_t from_m2c(m2c::Status status, char *error, std::uint64_t capacity,
                       std::uint64_t *required)
{
    if (status == m2c::Status::Ok) {
        return DVA_STATUS_OK;
    }
    const std::string message = m2c::last_error();
    return fail(status == m2c::Status::Arg ? DVA_STATUS_INVALID_ARGUMENT : DVA_STATUS_INVALID_VALUE,
                error, capacity, required,
                message.empty() ? "m2c 返回失败但没有诊断" : message.c_str());
}

/// 缺参数时的统一失败：把该算子接受的参数名列出来（照 ABI-SPEC 的失败路径要求）。
std::uint32_t missing(const char *op, const char *accepted, char *error, std::uint64_t capacity,
                      std::uint64_t *required, const std::string &why)
{
    const std::string message = std::string(op) + " 参数非法：" + why + "；本算子接受：" + accepted;
    return fail(DVA_STATUS_INVALID_ARGUMENT, error, capacity, required, message.c_str());
}

std::uint32_t need_outputs(const char *op, std::uint32_t need, std::uint32_t have, char *error,
                           std::uint64_t capacity, std::uint64_t *required)
{
    if (have >= need) {
        return DVA_STATUS_OK;
    }
    char text[160] = {};
    std::snprintf(text, sizeof(text), "%s 需要 %u 个输出（收到 %u）", op, need, have);
    return fail(DVA_STATUS_INVALID_ARGUMENT, error, capacity, required, text);
}

/// 三个矩阵输出 + 三个形状标量一起登记（imf / freq / mag 这类 ImfResult 结构）。
/// 只登记、不写调用方缓冲——提交由调用方的 OutputBatch::commit 统一做。
void add_imf_result(const m2c::ImfResult &result, OutputBatch *batch, std::uint64_t *elements)
{
    batch->add_vec(result.t.data(), result.t.size());
    const m2c::Matrix *mats[3] = {&result.imf, &result.X_FS, &result.Y_FS};
    for (int i = 0; i < 3; ++i) {
        const m2c::Matrix &matrix = *mats[i];
        batch->add_matrix(matrix.v.data(), matrix.v.size(),
                          static_cast<std::uint64_t>(matrix.rows),
                          static_cast<std::uint64_t>(matrix.cols));
        *elements += matrix.v.size();
    }
    *elements += result.t.size();
}

} // namespace

// ---------------------------------------------------------------- 时频：定转速

std::uint32_t do_timefreq_order_rpm(const dva_value *inputs, std::uint32_t input_count,
                                    dva_value *outputs, std::uint32_t output_count, char *error,
                                    std::uint64_t capacity, std::uint64_t *required)
{
    m2c::Vec data;
    double fs = 0.0;
    double n = 0.0;
    if (!read_data_fs_n(inputs, input_count, &data, &fs, &n)) {
        return missing("timefreq.order_rpm", "data, fs, n, rpm", error, capacity, required,
                       "需要 data(f64_vec)、fs(>0)，可选 n<=len(data)");
    }
    double rpm = 0.0;
    if (!read_f64(inputs, input_count, "rpm", &rpm) || !(rpm > 0.0)) {
        return missing("timefreq.order_rpm", "data, fs, n, rpm", error, capacity, required,
                       "缺少参数 \"rpm\"（>0，rev/min）");
    }
    std::uint32_t status = need_outputs("timefreq.order_rpm", 6, output_count, error, capacity,
                                        required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    const Timer timer;
    m2c::Vec rpm_x;
    m2c::Vec orders_y;
    m2c::Matrix mag_z;
    status = from_m2c(m2c::jczsp(data, fs, n, rpm, rpm_x, orders_y, mag_z), error, capacity,
                      required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    OutputBatch batch(outputs, 5u);
    batch.add_vec(rpm_x.data(), rpm_x.size());
    batch.add_vec(orders_y.data(), orders_y.size());
    batch.add_matrix(mag_z.v.data(), mag_z.v.size(), static_cast<std::uint64_t>(mag_z.rows),
                     static_cast<std::uint64_t>(mag_z.cols));
    status = batch.commit(error, capacity, required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    Diagnostics diag;
    diag.op_id = "timefreq.order_rpm";
    diag.fft_backend = effective_backend_name();
    return finish_call(diag, timer, data.size(),
                       rpm_x.size() + orders_y.size() + mag_z.v.size(), inputs, input_count,
                       &outputs[5]);
}

// ---------------------------------------------------------------- 时频：定转速（频率-转速）

std::uint32_t do_timefreq_freq_rpm(const dva_value *inputs, std::uint32_t input_count,
                                   dva_value *outputs, std::uint32_t output_count, char *error,
                                   std::uint64_t capacity, std::uint64_t *required)
{
    m2c::Vec data;
    double fs = 0.0;
    double n = 0.0;
    if (!read_data_fs_n(inputs, input_count, &data, &fs, &n)) {
        return missing("timefreq.freq_rpm", "data, fs, n, rpm", error, capacity, required,
                       "需要 data(f64_vec)、fs(>0)，可选 n<=len(data)");
    }
    double rpm = 0.0;
    if (!read_f64(inputs, input_count, "rpm", &rpm) || !(rpm > 0.0)) {
        return missing("timefreq.freq_rpm", "data, fs, n, rpm", error, capacity, required,
                       "缺少参数 \"rpm\"（>0，rev/min）");
    }
    std::uint32_t status = need_outputs("timefreq.freq_rpm", 6, output_count, error, capacity,
                                        required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    const Timer timer;
    m2c::Vec rpm_x;
    m2c::Vec freq_y;
    m2c::Matrix mag_z;
    status = from_m2c(m2c::plzsp(data, fs, n, rpm, rpm_x, freq_y, mag_z), error, capacity,
                      required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    OutputBatch batch(outputs, 5u);
    batch.add_vec(rpm_x.data(), rpm_x.size());
    batch.add_vec(freq_y.data(), freq_y.size());
    batch.add_matrix(mag_z.v.data(), mag_z.v.size(), static_cast<std::uint64_t>(mag_z.rows),
                     static_cast<std::uint64_t>(mag_z.cols));
    status = batch.commit(error, capacity, required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    Diagnostics diag;
    diag.op_id = "timefreq.freq_rpm";
    diag.fft_backend = effective_backend_name();
    return finish_call(diag, timer, data.size(),
                       rpm_x.size() + freq_y.size() + mag_z.v.size(), inputs, input_count,
                       &outputs[5]);
}

// ---------------------------------------------------------------- 时频：频率-时间

std::uint32_t do_timefreq_freq_time(const dva_value *inputs, std::uint32_t input_count,
                                    dva_value *outputs, std::uint32_t output_count, char *error,
                                    std::uint64_t capacity, std::uint64_t *required)
{
    m2c::Vec data;
    double fs = 0.0;
    double n = 0.0;
    if (!read_data_fs_n(inputs, input_count, &data, &fs, &n)) {
        return missing("timefreq.freq_time", "data, fs, n", error, capacity, required,
                       "需要 data(f64_vec)、fs(>0)，可选 n<=len(data)");
    }
    std::uint32_t status = need_outputs("timefreq.freq_time", 6, output_count, error, capacity,
                                        required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    const Timer timer;
    m2c::Vec f_x;
    m2c::Vec t_y;
    m2c::Matrix s_z;
    status = from_m2c(m2c::fre_time(data, fs, n, f_x, t_y, s_z), error, capacity, required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    OutputBatch batch(outputs, 5u);
    batch.add_vec(f_x.data(), f_x.size());
    batch.add_vec(t_y.data(), t_y.size());
    batch.add_matrix(s_z.v.data(), s_z.v.size(), static_cast<std::uint64_t>(s_z.rows),
                     static_cast<std::uint64_t>(s_z.cols));
    status = batch.commit(error, capacity, required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    Diagnostics diag;
    diag.op_id = "timefreq.freq_time";
    diag.fft_backend = effective_backend_name();
    return finish_call(diag, timer, data.size(), f_x.size() + t_y.size() + s_z.v.size(), inputs,
                       input_count, &outputs[5]);
}

// ---------------------------------------------------------------- 时频：变转速（两族共用）

namespace {

/// jczsp_v / plzsp_v 的共同前半段：data + speed + fs_speed，输出 x / y / z 三个。
template <typename Fn>
std::uint32_t run_variable_spectrum(const char *op_id, const char *accepted, Fn compute,
                                    const dva_value *inputs, std::uint32_t input_count,
                                    dva_value *outputs, std::uint32_t output_count, char *error,
                                    std::uint64_t capacity, std::uint64_t *required)
{
    m2c::Vec data;
    double fs = 0.0;
    double n = 0.0;
    if (!read_data_fs_n(inputs, input_count, &data, &fs, &n)) {
        return missing(op_id, accepted, error, capacity, required,
                       "需要 data(f64_vec)、fs(>0)，可选 n<=len(data)");
    }
    std::vector<double> speed;
    double fs_speed = 0.0;
    std::string why;
    bool bad_value = false;
    if (!read_speed(inputs, input_count, &speed, &fs_speed, &why, &bad_value)) {
        const std::string message = std::string(op_id) + " 参数非法：" + why;
        return fail(bad_value ? DVA_STATUS_INVALID_VALUE : DVA_STATUS_INVALID_ARGUMENT, error,
                    capacity, required, message.c_str());
    }
    std::uint32_t status = need_outputs(op_id, 6, output_count, error, capacity, required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    const Timer timer;
    m2c::Vec x;
    m2c::Vec y;
    m2c::Matrix z;
    status = from_m2c(compute(data, fs, n, speed, fs_speed, x, y, z), error, capacity, required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    OutputBatch batch(outputs, 5u);
    batch.add_vec(x.data(), x.size());
    batch.add_vec(y.data(), y.size());
    batch.add_matrix(z.v.data(), z.v.size(), static_cast<std::uint64_t>(z.rows),
                     static_cast<std::uint64_t>(z.cols));
    status = batch.commit(error, capacity, required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    Diagnostics diag;
    diag.op_id = op_id;
    diag.fft_backend = effective_backend_name();
    return finish_call(diag, timer, data.size(), x.size() + y.size() + z.v.size(), inputs,
                       input_count, &outputs[5]);
}

} // namespace

std::uint32_t do_timefreq_order_rpm_variable(const dva_value *inputs, std::uint32_t input_count,
                                             dva_value *outputs, std::uint32_t output_count,
                                             char *error, std::uint64_t capacity,
                                             std::uint64_t *required)
{
    return run_variable_spectrum(
        "timefreq.order_rpm.variable", "data, fs, n, speed, fs_speed",
        [](const m2c::Vec &data, double fs, double n, const m2c::Vec &speed, double fs_speed,
           m2c::Vec &x, m2c::Vec &y, m2c::Matrix &z) {
            return m2c::jczsp_v(data, fs, n, speed, fs_speed, x, y, z);
        },
        inputs, input_count, outputs, output_count, error, capacity, required);
}

std::uint32_t do_timefreq_freq_rpm_variable(const dva_value *inputs, std::uint32_t input_count,
                                            dva_value *outputs, std::uint32_t output_count,
                                            char *error, std::uint64_t capacity,
                                            std::uint64_t *required)
{
    return run_variable_spectrum(
        "timefreq.freq_rpm.variable", "data, fs, n, speed, fs_speed",
        [](const m2c::Vec &data, double fs, double n, const m2c::Vec &speed, double fs_speed,
           m2c::Vec &x, m2c::Vec &y, m2c::Matrix &z) {
            return m2c::plzsp_v(data, fs, n, speed, fs_speed, x, y, z);
        },
        inputs, input_count, outputs, output_count, error, capacity, required);
}

// ---------------------------------------------------------------- 阶次跟踪

std::uint32_t do_order_track(const dva_value *inputs, std::uint32_t input_count, dva_value *outputs,
                             std::uint32_t output_count, char *error, std::uint64_t capacity,
                             std::uint64_t *required)
{
    const char *accepted = "data, fs, n, speed, fs_speed, o_target";
    m2c::Vec data;
    double fs = 0.0;
    double n = 0.0;
    if (!read_data_fs_n(inputs, input_count, &data, &fs, &n)) {
        return missing("order.track", accepted, error, capacity, required,
                       "需要 data(f64_vec)、fs(>0)，可选 n<=len(data)");
    }
    std::vector<double> speed;
    double fs_speed = 0.0;
    std::string why;
    bool bad_value = false;
    if (!read_speed(inputs, input_count, &speed, &fs_speed, &why, &bad_value)) {
        const std::string message = std::string("order.track 参数非法：") + why;
        return fail(bad_value ? DVA_STATUS_INVALID_VALUE : DVA_STATUS_INVALID_ARGUMENT, error,
                    capacity, required, message.c_str());
    }
    double o_target = 0.0;
    if (!read_f64(inputs, input_count, "o_target", &o_target) || !(o_target > 0.0)) {
        return missing("order.track", accepted, error, capacity, required,
                       "缺少参数 \"o_target\"（>0，跟踪阶次）");
    }
    std::uint32_t status = need_outputs("order.track", 9, output_count, error, capacity, required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    const Timer timer;
    m2c::Vec t_vib;
    m2c::Vec x;
    m2c::Vec t_theta;
    m2c::Vec x_theta;
    m2c::Vec rpm_new;
    m2c::Vec rpm_track;
    m2c::Vec amp_track;
    m2c::Vec angle_y;
    status = from_m2c(m2c::order_track(data, fs, n, speed, fs_speed, o_target, t_vib, x, t_theta,
                                       x_theta, rpm_new, rpm_track, amp_track, angle_y),
                      error, capacity, required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    // **弧度 → 度**：`ops/catalog.json` 把 `angle_y` 声明成 `unit:"deg"`，而
    // `m2c::order_track` 复刻的是 MATLAB `unwrap(angle(ph_track))`——**弧度**。
    // 换算放在**适配层**，不动库函数（与 `do_polar` 同一纪律，见 `module_entry.cpp:444`）：
    // `order_track__sine20_o0` 的 golden 是拿 MCR 的弧度数组逐位比的，库一改
    // 那条证据就作废。端口契约在出口兑现。
    //
    // 漏了这一步的后果不是"差一点"：相位从 -1.5..9.8（弧度）变成 -85..561（度），
    // 差 57.3 倍，旧系统直接判成"量级不对"。D5。
    constexpr double kRadToDeg = 57.295779513082320876798154814105;
    for (double &v : angle_y) {
        v *= kRadToDeg;
    }
    const m2c::Vec *vecs[8] = {&t_vib, &x, &t_theta, &x_theta, &rpm_new, &rpm_track, &amp_track,
                               &angle_y};
    std::uint64_t elements = 0;
    OutputBatch batch(outputs, 8u);
    for (int i = 0; i < 8; ++i) {
        batch.add_vec(vecs[i]->data(), vecs[i]->size());
        elements += vecs[i]->size();
    }
    status = batch.commit(error, capacity, required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    Diagnostics diag;
    diag.op_id = "order.track";
    diag.fft_backend = effective_backend_name();
    return finish_call(diag, timer, data.size(), elements, inputs, input_count, &outputs[8]);
}

// ---------------------------------------------------------------- 形态学滤波（降噪）

std::uint32_t do_morphology(const dva_value *inputs, std::uint32_t input_count, dva_value *outputs,
                            std::uint32_t output_count, char *error, std::uint64_t capacity,
                            std::uint64_t *required)
{
    const char *accepted = "data, fs, n, se_length, num_iterations";
    m2c::Vec data;
    double fs = 0.0;
    double n = 0.0;
    if (!read_data_fs_n(inputs, input_count, &data, &fs, &n)) {
        return missing("filter.morphology", accepted, error, capacity, required,
                       "需要 data(f64_vec)、fs(>0)，可选 n<=len(data)");
    }
    std::string why;
    int se_length = 0;
    if (!read_int(inputs, input_count, "se_length", 3, 100000, &se_length, &why)) {
        return missing("filter.morphology", accepted, error, capacity, required, why);
    }
    int num_iterations = 0;
    if (!read_int(inputs, input_count, "num_iterations", 1, 1000, &num_iterations, &why)) {
        return missing("filter.morphology", accepted, error, capacity, required, why);
    }
    std::uint32_t status = need_outputs("filter.morphology", 5, output_count, error, capacity,
                                        required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    const Timer timer;
    m2c::Vec t;
    m2c::Vec denoised;
    m2c::Vec x_fs;
    m2c::Vec x_fr;
    status = from_m2c(m2c::iterative_morphological(data, fs, n, se_length, num_iterations, t,
                                                   denoised, x_fs, x_fr),
                      error, capacity, required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    const m2c::Vec *vecs[4] = {&t, &denoised, &x_fs, &x_fr};
    std::uint64_t elements = 0;
    OutputBatch batch(outputs, 4u);
    for (int i = 0; i < 4; ++i) {
        batch.add_vec(vecs[i]->data(), vecs[i]->size());
        elements += vecs[i]->size();
    }
    status = batch.commit(error, capacity, required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    Diagnostics diag;
    diag.op_id = "filter.morphology";
    diag.fft_backend = effective_backend_name();
    return finish_call(diag, timer, data.size(), elements, inputs, input_count, &outputs[4]);
}

// ---------------------------------------------------------------- 特征

std::uint32_t do_feature_analysis(const dva_value *inputs, std::uint32_t input_count,
                                  dva_value *outputs, std::uint32_t output_count, char *error,
                                  std::uint64_t capacity, std::uint64_t *required)
{
    const char *accepted = "data, fs, n, l, feature_id";
    m2c::Vec data;
    double fs = 0.0;
    double n = 0.0;
    if (!read_data_fs_n(inputs, input_count, &data, &fs, &n)) {
        return missing("feature.analysis", accepted, error, capacity, required,
                       "需要 data(f64_vec)、fs(>0)，可选 n<=len(data)");
    }
    std::string why;
    int seg_length = 0;
    if (!read_int(inputs, input_count, "l", 2, 100000000, &seg_length, &why)) {
        return missing("feature.analysis", accepted, error, capacity, required, why);
    }
    int feature_id = 0;
    // 35 项特征（select_feature 取值 1..35）；36..40 是 genFeatureEn 的实验项，默认不编入。
    if (!read_int(inputs, input_count, "feature_id", 1, 35, &feature_id, &why)) {
        return missing("feature.analysis", accepted, error, capacity, required, why);
    }
    std::uint32_t status = need_outputs("feature.analysis", 5, output_count, error, capacity,
                                        required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    const Timer timer;
    m2c::Vec time_series;
    m2c::Vec feature;
    m2c::Vec time_trends;
    m2c::Vec feature_trends;
    status = from_m2c(m2c::feature_analysis(data, fs, n, seg_length, feature_id, time_series,
                                            feature, time_trends, feature_trends),
                      error, capacity, required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    const m2c::Vec *vecs[4] = {&time_series, &feature, &time_trends, &feature_trends};
    std::uint64_t elements = 0;
    OutputBatch batch(outputs, 4u);
    for (int i = 0; i < 4; ++i) {
        batch.add_vec(vecs[i]->data(), vecs[i]->size());
        elements += vecs[i]->size();
    }
    status = batch.commit(error, capacity, required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    Diagnostics diag;
    diag.op_id = "feature.analysis";
    // 这里曾经写 "none"，是**错的**：35 个特征里 20 多个走 `fft_real` / `hilbert`
    // （`matlab2cpp/algo/feature.cpp:28/62/157/270/315`）。ADR-0009 决策 5 要求
    // 切换后端必须留痕，而这个字段就是留痕——在"最依赖 FFT 的算子"上写 none，
    // 等于让审计线索在最该准的地方断掉。2026-10-25 双后端实测时发现并修正。
    diag.fft_backend = effective_backend_name();
    diag.threads_used = 1;
    return finish_call(diag, timer, data.size(), elements, inputs, input_count, &outputs[4]);
}

// ---------------------------------------------------------------- 分解：EMD / EEMD / VMD

namespace {

/// emd_all / eemd_all / vmd_all 的共同后半段：t + imf + freq + mag 三组矩阵 + 记账。
std::uint32_t finish_imf_all(const char *op_id, const m2c::ImfResult &result, dva_value *outputs,
                             const dva_value *inputs, std::uint32_t input_count,
                             const Timer &timer, std::uint64_t input_samples, char *error,
                             std::uint64_t capacity, std::uint64_t *required)
{
    std::uint64_t elements = 0;
    OutputBatch batch(outputs, 10u);
    add_imf_result(result, &batch, &elements);
    const std::uint32_t status = batch.commit(error, capacity, required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    Diagnostics diag;
    diag.op_id = op_id;
    diag.fft_backend = effective_backend_name();
    diag.notes.push_back("IMF 层数由数据决定，输出行数是实际层数（plan 给的是容量上界）");
    return finish_call(diag, timer, input_samples, elements, inputs, input_count, &outputs[10]);
}

/// selected 变体的共同后半段：t + imf + x_fs + x_fr + 记账。
std::uint32_t finish_imf_selected(const char *op_id, const m2c::Vec &t, const m2c::Vec &imf,
                                  const m2c::Vec &x_fs, const m2c::Vec &x_fr, dva_value *outputs,
                                  const dva_value *inputs, std::uint32_t input_count,
                                  const Timer &timer, std::uint64_t input_samples, char *error,
                                  std::uint64_t capacity, std::uint64_t *required)
{
    const m2c::Vec *vecs[4] = {&t, &imf, &x_fs, &x_fr};
    std::uint64_t elements = 0;
    OutputBatch batch(outputs, 4u);
    for (int i = 0; i < 4; ++i) {
        batch.add_vec(vecs[i]->data(), vecs[i]->size());
        elements += vecs[i]->size();
    }
    const std::uint32_t status = batch.commit(error, capacity, required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    Diagnostics diag;
    diag.op_id = op_id;
    diag.fft_backend = effective_backend_name();
    return finish_call(diag, timer, input_samples, elements, inputs, input_count, &outputs[4]);
}

} // namespace

std::uint32_t do_emd_all(const dva_value *inputs, std::uint32_t input_count, dva_value *outputs,
                         std::uint32_t output_count, char *error, std::uint64_t capacity,
                         std::uint64_t *required)
{
    m2c::Vec data;
    double fs = 0.0;
    double n = 0.0;
    if (!read_data_fs_n(inputs, input_count, &data, &fs, &n)) {
        return missing("decomp.emd.all", "data, fs, n", error, capacity, required,
                       "需要 data(f64_vec)、fs(>0)，可选 n<=len(data)");
    }
    std::uint32_t status = need_outputs("decomp.emd.all", 11, output_count, error, capacity,
                                        required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    const Timer timer;
    m2c::ImfResult result;
    status = from_m2c(m2c::emd_all_imf(data, fs, n, result), error, capacity, required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    return finish_imf_all("decomp.emd.all", result, outputs, inputs, input_count, timer,
                          data.size(), error, capacity, required);
}

std::uint32_t do_emd_selected(const dva_value *inputs, std::uint32_t input_count,
                              dva_value *outputs, std::uint32_t output_count, char *error,
                              std::uint64_t capacity, std::uint64_t *required)
{
    const char *accepted = "data, fs, n, imf_index";
    m2c::Vec data;
    double fs = 0.0;
    double n = 0.0;
    if (!read_data_fs_n(inputs, input_count, &data, &fs, &n)) {
        return missing("decomp.emd.selected", accepted, error, capacity, required,
                       "需要 data(f64_vec)、fs(>0)，可选 n<=len(data)");
    }
    std::string why;
    int imf_index = 0;
    if (!read_int(inputs, input_count, "imf_index", 1, 64, &imf_index, &why)) {
        return missing("decomp.emd.selected", accepted, error, capacity, required, why);
    }
    std::uint32_t status = need_outputs("decomp.emd.selected", 5, output_count, error, capacity,
                                        required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    const Timer timer;
    m2c::Vec t;
    m2c::Vec imf;
    m2c::Vec x_fs;
    m2c::Vec x_fr;
    status = from_m2c(m2c::emd_selected_imf(data, fs, n, imf_index, t, imf, x_fs, x_fr), error,
                      capacity, required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    return finish_imf_selected("decomp.emd.selected", t, imf, x_fs, x_fr, outputs, inputs,
                               input_count, timer, data.size(), error, capacity, required);
}

std::uint32_t do_eemd_all(const dva_value *inputs, std::uint32_t input_count, dva_value *outputs,
                          std::uint32_t output_count, char *error, std::uint64_t capacity,
                          std::uint64_t *required)
{
    const char *accepted = "data, fs, n, nstd, nr, max_iter";
    m2c::Vec data;
    double fs = 0.0;
    double n = 0.0;
    if (!read_data_fs_n(inputs, input_count, &data, &fs, &n)) {
        return missing("decomp.eemd.all", accepted, error, capacity, required,
                       "需要 data(f64_vec)、fs(>0)，可选 n<=len(data)");
    }
    double nstd = 0.0;
    if (!read_f64(inputs, input_count, "nstd", &nstd) || !(nstd > 0.0)) {
        return missing("decomp.eemd.all", accepted, error, capacity, required,
                       "缺少参数 \"nstd\"（>0，噪声标准差比例）");
    }
    std::string why;
    int nr = 0;
    if (!read_int(inputs, input_count, "nr", 1, 1000, &nr, &why)) {
        return missing("decomp.eemd.all", accepted, error, capacity, required, why);
    }
    int max_iter = 0;
    if (!read_int(inputs, input_count, "max_iter", 1, 10000, &max_iter, &why)) {
        return missing("decomp.eemd.all", accepted, error, capacity, required, why);
    }
    std::uint32_t status = need_outputs("decomp.eemd.all", 11, output_count, error, capacity,
                                        required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    const Timer timer;
    m2c::ImfResult result;
    status = from_m2c(m2c::eemd_all_imf(data, fs, n, nstd, nr, max_iter, result), error, capacity,
                      required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    return finish_imf_all("decomp.eemd.all", result, outputs, inputs, input_count, timer,
                          data.size(), error, capacity, required);
}

std::uint32_t do_eemd_selected(const dva_value *inputs, std::uint32_t input_count,
                               dva_value *outputs, std::uint32_t output_count, char *error,
                               std::uint64_t capacity, std::uint64_t *required)
{
    const char *accepted = "data, fs, n, imf_index, nstd, nr, max_iter";
    m2c::Vec data;
    double fs = 0.0;
    double n = 0.0;
    if (!read_data_fs_n(inputs, input_count, &data, &fs, &n)) {
        return missing("decomp.eemd.selected", accepted, error, capacity, required,
                       "需要 data(f64_vec)、fs(>0)，可选 n<=len(data)");
    }
    std::string why;
    int imf_index = 0;
    if (!read_int(inputs, input_count, "imf_index", 1, 64, &imf_index, &why)) {
        return missing("decomp.eemd.selected", accepted, error, capacity, required, why);
    }
    double nstd = 0.0;
    if (!read_f64(inputs, input_count, "nstd", &nstd) || !(nstd > 0.0)) {
        return missing("decomp.eemd.selected", accepted, error, capacity, required,
                       "缺少参数 \"nstd\"（>0）");
    }
    int nr = 0;
    if (!read_int(inputs, input_count, "nr", 1, 1000, &nr, &why)) {
        return missing("decomp.eemd.selected", accepted, error, capacity, required, why);
    }
    int max_iter = 0;
    if (!read_int(inputs, input_count, "max_iter", 1, 10000, &max_iter, &why)) {
        return missing("decomp.eemd.selected", accepted, error, capacity, required, why);
    }
    std::uint32_t status = need_outputs("decomp.eemd.selected", 5, output_count, error, capacity,
                                        required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    const Timer timer;
    m2c::Vec t;
    m2c::Vec imf;
    m2c::Vec x_fs;
    m2c::Vec x_fr;
    status = from_m2c(m2c::eemd_selected_imf(data, fs, n, imf_index, nstd, nr, max_iter, t, imf,
                                             x_fs, x_fr),
                      error, capacity, required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    return finish_imf_selected("decomp.eemd.selected", t, imf, x_fs, x_fr, outputs, inputs,
                               input_count, timer, data.size(), error, capacity, required);
}

std::uint32_t do_vmd_all(const dva_value *inputs, std::uint32_t input_count, dva_value *outputs,
                         std::uint32_t output_count, char *error, std::uint64_t capacity,
                         std::uint64_t *required)
{
    const char *accepted = "data, fs, n, alpha, k";
    m2c::Vec data;
    double fs = 0.0;
    double n = 0.0;
    if (!read_data_fs_n(inputs, input_count, &data, &fs, &n)) {
        return missing("decomp.vmd.all", accepted, error, capacity, required,
                       "需要 data(f64_vec)、fs(>0)，可选 n<=len(data)");
    }
    double alpha = 0.0;
    if (!read_f64(inputs, input_count, "alpha", &alpha) || !(alpha > 0.0)) {
        return missing("decomp.vmd.all", accepted, error, capacity, required,
                       "缺少参数 \"alpha\"（>0，带宽约束）");
    }
    std::string why;
    int k = 0;
    if (!read_int(inputs, input_count, "k", 2, 32, &k, &why)) {
        return missing("decomp.vmd.all", accepted, error, capacity, required, why);
    }
    std::uint32_t status = need_outputs("decomp.vmd.all", 11, output_count, error, capacity,
                                        required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    const Timer timer;
    m2c::ImfResult result;
    status = from_m2c(m2c::vmd_all_imf(data, fs, n, alpha, k, result), error, capacity, required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    return finish_imf_all("decomp.vmd.all", result, outputs, inputs, input_count, timer,
                          data.size(), error, capacity, required);
}

std::uint32_t do_vmd_selected(const dva_value *inputs, std::uint32_t input_count,
                              dva_value *outputs, std::uint32_t output_count, char *error,
                              std::uint64_t capacity, std::uint64_t *required)
{
    const char *accepted = "data, fs, n, imf_index, alpha, k";
    m2c::Vec data;
    double fs = 0.0;
    double n = 0.0;
    if (!read_data_fs_n(inputs, input_count, &data, &fs, &n)) {
        return missing("decomp.vmd.selected", accepted, error, capacity, required,
                       "需要 data(f64_vec)、fs(>0)，可选 n<=len(data)");
    }
    std::string why;
    int imf_index = 0;
    if (!read_int(inputs, input_count, "imf_index", 1, 32, &imf_index, &why)) {
        return missing("decomp.vmd.selected", accepted, error, capacity, required, why);
    }
    double alpha = 0.0;
    if (!read_f64(inputs, input_count, "alpha", &alpha) || !(alpha > 0.0)) {
        return missing("decomp.vmd.selected", accepted, error, capacity, required,
                       "缺少参数 \"alpha\"（>0）");
    }
    int k = 0;
    if (!read_int(inputs, input_count, "k", 2, 32, &k, &why)) {
        return missing("decomp.vmd.selected", accepted, error, capacity, required, why);
    }
    if (imf_index > k) {
        return missing("decomp.vmd.selected", accepted, error, capacity, required,
                       "imf_index 不能大于 k");
    }
    std::uint32_t status = need_outputs("decomp.vmd.selected", 5, output_count, error, capacity,
                                        required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    const Timer timer;
    m2c::Vec t;
    m2c::Vec imf;
    m2c::Vec x_fs;
    m2c::Vec x_fr;
    status = from_m2c(m2c::vmd_selected_imf(data, fs, n, imf_index, alpha, k, t, imf, x_fs, x_fr),
                      error, capacity, required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    return finish_imf_selected("decomp.vmd.selected", t, imf, x_fs, x_fr, outputs, inputs,
                               input_count, timer, data.size(), error, capacity, required);
}

// ---------------------------------------------------------------- 趋势（SVM）

std::uint32_t do_trend_svm(const dva_value *inputs, std::uint32_t input_count, dva_value *outputs,
                           std::uint32_t output_count, char *error, std::uint64_t capacity,
                           std::uint64_t *required)
{
    const double *raw = nullptr;
    std::uint64_t elements = 0;
    if (!read_vec(inputs, input_count, "feature", &raw, &elements) || elements < 3) {
        return missing("trend.svm", "feature", error, capacity, required,
                       "缺少参数 \"feature\"（f64_vec，至少 3 点）");
    }
    std::uint32_t status = need_outputs("trend.svm", 2, output_count, error, capacity, required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    const Timer timer;
    m2c::Vec feature(raw, raw + elements);
    m2c::Vec t_sim2;
    status = from_m2c(m2c::svm_trend(feature, t_sim2), error, capacity, required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    OutputBatch batch(outputs, 1u);
    batch.add_vec(t_sim2.data(), t_sim2.size());
    status = batch.commit(error, capacity, required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    Diagnostics diag;
    diag.op_id = "trend.svm";
    diag.fft_backend = "none";
    diag.notes.push_back("libsvm ε-SVR 替代实现；与原 SVM_fun.m 的判据等级见目录 quality");
    return finish_call(diag, timer, elements, t_sim2.size(), inputs, input_count, &outputs[1]);
}

#endif // DVA_ENGINE_WITH_M2C

} // namespace engine
} // namespace dva
