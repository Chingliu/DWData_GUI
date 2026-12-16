// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu

#include "dispatch.h"

#include "catalog_data.h"
#include "dva/abi/dva_output.h"
#include "dva/json/Json.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>

#if DVA_ENGINE_WITH_M2C
#  include "m2c/m2c.hpp"
#endif

namespace dva {
namespace engine {

uint32_t fail(uint32_t status, char *error, std::uint64_t capacity, std::uint64_t *required,
              const char *message)
{
    const std::size_t length = (message == nullptr) ? 0u : std::strlen(message);
    if (required != nullptr) {
        *required = static_cast<std::uint64_t>(length) + 1u; // 含结尾 NUL
    }
    if (error != nullptr && capacity > 0u) {
        const std::size_t copy = (length + 1u < capacity) ? length : static_cast<std::size_t>(capacity - 1u);
        if (copy > 0u) {
            std::memcpy(error, message, copy);
        }
        error[copy] = '\0';
    }
    return status;
}

bool read_f64(const dva_value *inputs, std::uint32_t count, const char *name, double *out)
{
    for (std::uint32_t i = 0; i < count; ++i) {
        if (inputs[i].name != nullptr && std::strcmp(inputs[i].name, name) == 0) {
            // 三件事一起查：类型、字节数、元素数。只查 byte_size 会放过
            // "声明 100 个元素却只给 8 字节"这种自相矛盾的描述符（ABI-SPEC §5.2）。
            if (inputs[i].type != DVA_VALUE_F64 || inputs[i].data == nullptr
                || inputs[i].byte_size != sizeof(double) || inputs[i].element_count != 1u) {
                return false;
            }
            std::memcpy(out, inputs[i].data, sizeof(double));
            return true;
        }
    }
    return false;
}

bool read_vec(const dva_value *inputs, std::uint32_t count, const char *name, const double **data,
              std::uint64_t *elements)
{
    for (std::uint32_t i = 0; i < count; ++i) {
        if (inputs[i].name != nullptr && std::strcmp(inputs[i].name, name) == 0) {
            const dva_value &in = inputs[i];
            if (in.type != DVA_VALUE_F64 || in.data == nullptr || in.byte_size == 0u) {
                return false;
            }
            // 溢出检查是 ABI-SPEC §5.2 的明文要求，不是防御性编程：
            // element_count * sizeof(double) 回绕后，"整倍数"和"相等"两条都会误判为通过。
            if (in.element_count > UINT64_MAX / sizeof(double)) {
                return false;
            }
            const std::uint64_t expected = in.element_count * sizeof(double);
            // 两条一起查才闭合：整倍数防"半个 double"，相等防"元素数比字节数大"。
            // 只查前者的话 element_count=1e9 / byte_size=8 仍然过，随后
            // `assign(ptr, ptr + count)` 就是越界读。
            if (in.byte_size % sizeof(double) != 0u || in.byte_size != expected) {
                return false;
            }
            *data = static_cast<const double *>(in.data);
            *elements = in.element_count;
            return true;
        }
    }
    return false;
}

bool inputs_alias_outputs(const dva_value *inputs, std::uint32_t input_count,
                          const dva_value *outputs, std::uint32_t output_count)
{
    for (std::uint32_t i = 0; i < input_count; ++i) {
        for (std::uint32_t o = 0; o < output_count; ++o) {
            if (dva::abi::ranges_overlap(inputs[i].data, inputs[i].byte_size, outputs[o].data,
                                         outputs[o].byte_capacity)) {
                return true;
            }
        }
    }
    return false;
}

OutputBatch::OutputBatch(dva_value *outputs, std::uint32_t count) : outputs_(outputs), count_(count)
{
    entries_.reserve(count);
}

void OutputBatch::add_vec(const double *data, std::uint64_t elements)
{
    // 空向量（elements==0）的 data() 可以是 nullptr——那是合法输出（例如某个中间
    // 序列为空），不是登记错误。只有"声明有元素却没有指针"才算插件缺陷。
    if (entries_.size() >= count_ || (data == nullptr && elements > 0u)) {
        overflow_ = true;
        return;
    }
    Entry entry;
    entry.type = DVA_VALUE_F64;
    entry.elements = elements;
    entry.bytes = elements * sizeof(double);
    entry.source = data;
    entries_.push_back(entry);
}

void OutputBatch::add_f64(double value)
{
    if (entries_.size() >= count_) {
        overflow_ = true;
        return;
    }
    Entry entry;
    entry.type = DVA_VALUE_F64;
    entry.elements = 1u;
    entry.bytes = sizeof(double);
    entry.source = nullptr; // 提交时取 &entries_[i].scalar
    entry.scalar = value;
    entries_.push_back(entry);
}

void OutputBatch::add_text(const char *text, std::uint64_t length)
{
    if (entries_.size() >= count_ || (text == nullptr && length > 0u)) {
        overflow_ = true;
        return;
    }
    Entry entry;
    entry.type = DVA_VALUE_UTF8;
    entry.elements = length;
    entry.bytes = length;
    entry.source = text;
    entries_.push_back(entry);
}

void OutputBatch::add_matrix(const double *flat, std::uint64_t elements, std::uint64_t rows,
                             std::uint64_t cols)
{
    if (entries_.size() + 3u > count_) {
        overflow_ = true;
        return;
    }
    add_vec(flat, elements);
    add_f64(static_cast<double>(rows));
    add_f64(static_cast<double>(cols));
}

std::uint32_t OutputBatch::precheck(char *error, std::uint64_t capacity, std::uint64_t *required)
{
    if (overflow_ || outputs_ == nullptr || entries_.size() > count_) {
        return fail(DVA_STATUS_INTERNAL_ERROR, error, capacity, required,
                    "插件缺陷：输出登记数与调用方给的槽位数不一致");
    }

    // 第一遍：header 合法性。任何一项不合法就整体拒绝，不允许"先写前两个"。
    //
    // `data == nullptr` 只在**声明了容量**时才算非法：`(nullptr, 0)` 是两段式调用
    // 的第一段（先问需要多大，再扩容），必须走 BUFFER_TOO_SMALL 而不是 INVALID_VALUE。
    // 这与 `dva_output.h` 的 precheck_outputs() 有意不同——它把"要写数据但 data 为空"
    // 一律判非法，而本仓库自己的两段式用法（engine_meta 的 catalog 容量 0、
    // io_data_plane 的 io.channels 容量 0）都依赖 `(nullptr, 0)` 能拿到所需长度。
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        const dva_value &v = outputs_[i];
        if (v.struct_size < sizeof(dva_value) || v.reserved != 0u) {
            return fail(DVA_STATUS_INVALID_VALUE, error, capacity, required,
                        "输出描述符非法：struct_size 过小或 reserved 非 0");
        }
        if (v.data == nullptr && v.byte_capacity > 0u) {
            return fail(DVA_STATUS_INVALID_VALUE, error, capacity, required,
                        "输出描述符非法：声明了容量但 data 为空");
        }
    }

    // 第二遍：容量。任一不足 → 回填**全部**所需长度（调用方一次扩容到位），
    // 然后返回，payload 一个字节都不动（ABI-SPEC §5.4 的 BUFFER_TOO_SMALL 行）。
    bool too_small = false;
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        if (outputs_[i].byte_capacity < entries_[i].bytes) {
            too_small = true;
            break;
        }
    }
    if (too_small) {
        for (std::size_t i = 0; i < entries_.size(); ++i) {
            outputs_[i].byte_size = entries_[i].bytes;
            outputs_[i].element_count = entries_[i].elements;
        }
        return DVA_STATUS_BUFFER_TOO_SMALL;
    }
    return DVA_STATUS_OK;
}

std::uint32_t OutputBatch::commit(char *error, std::uint64_t capacity, std::uint64_t *required)
{
    const std::uint32_t status = precheck(error, capacity, required);
    if (status != DVA_STATUS_OK) {
        return status;
    }
    // 提交阶段复用 ABI 的共享实现：memcpy + 回填 byte_size/element_count。
    // "怎么提交"只允许一份实现（ABI-SPEC §5.5 最后一段）。
    std::vector<dva::abi::output_req> reqs(entries_.size());
    std::vector<const void *> sources(entries_.size());
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        reqs[i].type = entries_[i].type;
        reqs[i].bytes = entries_[i].bytes;
        reqs[i].elements = entries_[i].elements;
        sources[i] = (entries_[i].source != nullptr) ? entries_[i].source : &entries_[i].scalar;
    }
    dva::abi::commit_outputs(outputs_, static_cast<std::uint32_t>(entries_.size()), reqs.data(),
                             sources.data());
    return DVA_STATUS_OK;
}

bool read_data_fs_n(const dva_value *inputs, std::uint32_t input_count,
                    std::vector<double> *data, double *fs, double *n)
{
    const double *ptr = nullptr;
    std::uint64_t count = 0;
    if (!read_vec(inputs, input_count, "data", &ptr, &count)) {
        return false;
    }
    if (!read_f64(inputs, input_count, "fs", fs) || !(*fs > 0.0)) {
        return false;
    }
    data->assign(ptr, ptr + count);
    *n = static_cast<double>(count);
    double requested = 0.0;
    if (read_f64(inputs, input_count, "n", &requested) && requested > 0.0) {
        if (requested > static_cast<double>(count)) {
            return false; // 请求超过实际样本数：拒绝，不截断
        }
        *n = requested;
    }
    return true;
}

std::uint32_t finish_call(Diagnostics &diag, const Timer &timer, std::uint64_t input_samples,
                          std::uint64_t output_elements, const dva_value *inputs,
                          std::uint32_t input_count, dva_value *out)
{
    diag.elapsed_ms = timer.elapsed_ms();
    diag.input_samples = input_samples;
    diag.output_elements = output_elements;
    diag.params_hash = params_hash(inputs, input_count);
    return write_diagnostics(diag, out);
}

namespace {

/// 目录里一个输出的静态描述（name / kind / shape_class）——**从嵌入的目录解析**，
/// 不再手抄：手抄的表和目录必然漂移，而漂移的表现是"plan 说有、run 说没有"。
struct PlanOutput
{
    std::string name;
    std::string kind;
    std::string shape_class;
};

struct Shape
{
    double rows = 0.0;
    double cols = 0.0;
    double elements = 0.0;
};

const std::map<std::string, std::vector<PlanOutput>, std::less<>> &plan_table()
{
    static const std::map<std::string, std::vector<PlanOutput>, std::less<>> table = [] {
        std::map<std::string, std::vector<PlanOutput>, std::less<>> built;
        json::Document doc;
        json::ParseError error;
        if (!doc.parse(catalog_json(), &error)) {
            return built;
        }
        const json::Value ops = doc.root().member("ops");
        for (std::size_t i = 0; i < ops.size(); ++i) {
            const json::Value op = ops.at(i);
            const std::string id(op.member("op_id").string());
            if (id.empty()) {
                continue;
            }
            std::vector<PlanOutput> outputs;
            const json::Value list = op.member("outputs");
            for (std::size_t j = 0; j < list.size(); ++j) {
                const json::Value item = list.at(j);
                PlanOutput out;
                out.name = std::string(item.member("name").string());
                out.kind = std::string(item.member("type").string());
                out.shape_class = std::string(item.member("shape_class").string());
                outputs.push_back(std::move(out));
            }
            built.emplace(id, std::move(outputs));
        }
        return built;
    }();
    return table;
}

/// 内嵌目录是否解析成功。用于把"目录坏了"与"这个 op 不存在"区分开：
/// 两者都让 `plan_json` 返回空串，但一个是插件缺陷（INTERNAL_ERROR）、
/// 一个是正常的未知参数（UNSUPPORTED）。混成一句话会让人查错方向。
bool catalog_parsed()
{
    static const bool ready = !plan_table().empty();
    return ready;
}

/// m2c 的 STFT 参数（与 spectrogram 调用点一致：win=1024, noverlap=512, nfft=4096）。
/// 这三个数字是**形状**的来源，不是可调参数；改了必须同步改这里，否则 plan 会静默偏离。
constexpr double kStftWin = 1024.0;
constexpr double kStftHop = 512.0;
constexpr double kStftNfreq = 4096.0 / 2.0 + 1.0;

/// 瀑布图（`timefreq.waterfall`）的 STFT 参数，**与其它时频算子不同**：
/// `waterfall_plot` 走 `spectrogram(seg, hamming(950), 300, 4090, fs)`
/// （`matlab2cpp/algo/stft_plots.cpp:22`，对应 `WaterfallPlot.m:18-21`）。
/// 又是三个"形状来源"的数字：改了必须同步改 `stft_plots.cpp`，否则 plan 与实际
/// 输出尺寸不符，宿主按估算的容量提交就会 `buffer_too_small`。
constexpr double kWaterfallWin = 950.0;
constexpr double kWaterfallHop = 950.0 - 300.0; // nwin - noverlap
constexpr double kWaterfallNfreq = 4090.0 / 2.0 + 1.0;
/// C 类（EMD/EEMD）的层数上界，与设计 §5.5.1 的 kMaxImf 一致。
constexpr double kMaxImf = 10.0;

double stft_frames(double n)
{
    if (n < kStftWin) {
        return 1.0; // MATLAB 语义：不足一窗给 1 帧（补零）
    }
    return std::floor((n - kStftWin) / kStftHop) + 1.0;
}

/// 瀑布图的帧数：与 `spectrogram` 的 `nframes = (n - nwin)/hop + 1` 同口径
/// （`matlab2cpp/core/stft.cpp:28`），不足一窗给 1 帧。
double waterfall_frames(double n)
{
    if (n < kWaterfallWin) {
        return 1.0;
    }
    return std::floor((n - kWaterfallWin) / kWaterfallHop) + 1.0;
}

/// 一个输出的形状。A/B 类给精确值，C 类给容量上界，推导不出来的给 0（宿主按容量重试）。
Shape shape_of(const std::string &op, const PlanOutput &out, const PlanParams &p)
{
    Shape shape;
    const bool is_diag = (out.name == "diagnostics");
    if (is_diag) {
        shape.elements = 8192.0; // 目录里 diagnostics 的 max_bytes
        return shape;
    }
    if (out.kind == "f64") {
        shape.rows = 1.0;
        shape.cols = 1.0;
        shape.elements = 1.0;
        return shape;
    }
    if (out.kind == "utf8") {
        shape.elements = 8192.0;
        return shape;
    }
    const double n = p.has_n ? p.n : 0.0;
    if (n <= 0.0) {
        return shape; // 没有 n 就报不出形状：0 表示"未知"，宿主按容量重试
    }

    const std::string name = out.name;
    // --- 原样透传 / 点数由 threshold 决定
    if (op == "plot.orbit") {
        shape.elements = n; // xo/yo 与输入等长
        return shape;
    }
    if (op == "display.lttb") {
        if (name == "t" || name == "d") {
            shape.elements = n;
        } else {
            shape.elements = (p.threshold > 0.0) ? p.threshold : 0.0;
        }
        return shape;
    }
    // --- 单边谱：n/2+1
    if (op == "spectrum.bode" || op == "plot.polar" || op == "spectrum.envelope") {
        shape.elements = std::floor(n / 2.0) + 1.0;
        return shape;
    }
    // --- 瀑布图：频率轴 = 4090/2+1，时间轴 = 帧数，amp 是 [频率 × 帧]。
    //
    // **不能套用上面 STFT 家族的 nfft/win**：`waterfall_plot` 用的是
    // hamming(950)/300/4090（`stft_plots.cpp:22`），不是 1024/512/4096。套错了
    // 不只是行列数偏一点：`amp` 的行数会少算，宿主按它提交必然 `buffer_too_small`。
    if (op == "timefreq.waterfall") {
        const double frames = waterfall_frames(n);
        if (name == "t" || name == "amp_at_fs") {
            shape.elements = frames;
        } else if (name == "f") {
            shape.elements = kWaterfallNfreq;
        } else if (out.kind == "f64_mat") {
            // amp 是 [nfreq x nframes]（`waterfall_plot` 的 `Matrix(st.S.rows, st.S.cols)`）
            shape.rows = kWaterfallNfreq;
            shape.cols = frames;
            shape.elements = shape.rows * shape.cols;
        }
        // amp_rows / amp_cols 是 f64 标量，走上面 `out.kind == "f64"` 的分支。
        return shape;
    }
    // --- STFT 家族：频率轴 = nfft/2+1，时间轴 = 帧数
    if (op == "timefreq.order_rpm" || op == "timefreq.freq_rpm" ||
        op == "timefreq.freq_time") {
        const double frames = stft_frames(n);
        if (name == "t" || name == "rpm_x") {
            shape.elements = frames;
        } else if (name == "f" || name == "freq_y" || name == "orders_y") {
            shape.elements = kStftNfreq;
        } else if (out.kind == "f64_mat") {
            // fre_time 的 S_z 是转置的（行=帧、列=频率），另两个是 [频率 × 帧]（§5.5.2）
            const bool transposed = (op == "timefreq.freq_time");
            shape.rows = transposed ? frames : kStftNfreq;
            shape.cols = transposed ? kStftNfreq : frames;
            shape.elements = shape.rows * shape.cols;
        }
        return shape;
    }
    // --- 分解：C 类给上界，VMD 按 k
    if (op == "decomp.emd.all" || op == "decomp.eemd.all" || op == "decomp.vmd.all") {
        if (name == "t") {
            shape.elements = n;
            return shape;
        }
        const double rows = (op == "decomp.vmd.all" && p.k > 0.0) ? p.k : kMaxImf;
        shape.rows = rows;
        shape.cols = n;
        shape.elements = rows * n;
        return shape;
    }
    // --- 特征：段数 = floor(n/l)
    if (op == "feature.analysis") {
        if (name == "time_series" || name == "feature") {
            shape.elements = (p.l > 0.0) ? std::floor(n / p.l) : 0.0;
        }
        return shape; // *_trends 的长度由内部趋势窗决定，不猜
    }
    // --- 形态学：t / denoised 与输入等长
    if (op == "filter.morphology") {
        if (name == "t" || name == "denoised") {
            shape.elements = n;
        }
        return shape;
    }
    // --- 阶次跟踪：t_vib 与输入等长，其余由转速插值决定
    if (op == "order.track") {
        if (name == "t_vib") {
            shape.elements = n;
        }
        return shape;
    }
    return shape;
}

} // namespace

bool plan_catalog_ready()
{
    return catalog_parsed();
}

std::string plan_json(std::string_view op_id, const PlanParams &params)
{
    const auto &table = plan_table();
    const auto it = table.find(op_id);
    if (it == table.end()) {
        return {};
    }
    std::string out;
    json::Writer writer(out);
    writer.begin_object();
    writer.key("op_id");
    writer.value(op_id);
    writer.key("outputs");
    writer.begin_array();
    for (const PlanOutput &desc : it->second) {
        const Shape shape = shape_of(it->first, desc, params);
        writer.begin_object();
        writer.key("name");
        writer.value(desc.name);
        writer.key("kind");
        writer.value(desc.kind);
        writer.key("shape_class");
        writer.value(desc.shape_class);
        writer.key("rows");
        writer.value(shape.rows);
        writer.key("cols");
        writer.value(shape.cols);
        writer.key("elements");
        writer.value(shape.elements);
        writer.end_object();
    }
    writer.end_array();
    writer.end_object();
    return out;
}

} // namespace engine
} // namespace dva
