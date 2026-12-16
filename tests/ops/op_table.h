// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// tests/ops 的公共底座：算子清单 + 输入装配 + 调用封装。
//
// 为什么单独一个头而不是每个测试各写一遍：`tests/ops/` 的每个测试都要"对全部
// 25 个分析算子各跑一遍"，算子清单一旦有两份就必然漂移——漂移的表现是
// "never_partial 覆盖了 25 个、negative_all 只覆盖 22 个，没人发现"。
//
// 覆盖规格：REQ-ANA-001…008（设计 §4.5 / §6.4.1）

#pragma once

#include "dva/abi/dva_abi.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace dva {
namespace ops_test {

/// 输入装配器。**先登记、后取指针**：`std::vector` 扩容会让先前取到的
/// `data()` 悬垂，而 dva_value 里存的就是裸指针——这是这类测试最容易写错的地方。
class InputBag
{
public:
    void add_vec(const char *name, std::vector<double> values)
    {
        slots_.push_back(Slot{ name, Kind::kVec, static_cast<std::size_t>(vecs_.size()) });
        vecs_.push_back(std::move(values));
    }

    void add_f64(const char *name, double value)
    {
        slots_.push_back(Slot{ name, Kind::kF64, static_cast<std::size_t>(scalars_.size()) });
        scalars_.push_back(value);
    }

    void add_text(const char *name, std::string text)
    {
        slots_.push_back(Slot{ name, Kind::kText, 0u });
        texts_.push_back(std::move(text));
    }

    /// 生成 dva_value 数组（在全部登记完成后调用一次）。
    const std::vector<dva_value> &seal()
    {
        values_.clear();
        std::size_t text_index = 0;
        for (const Slot &slot : slots_) {
            dva_value value{};
            value.struct_size = static_cast<std::uint32_t>(sizeof(dva_value));
            value.name = slot.name;
            switch (slot.kind) {
            case Kind::kVec: {
                const std::vector<double> &v = vecs_[slot.index];
                value.type = DVA_VALUE_F64;
                value.data = const_cast<double *>(v.data());
                value.element_count = static_cast<std::uint64_t>(v.size());
                value.byte_size = value.element_count * sizeof(double);
                value.byte_capacity = value.byte_size;
                break;
            }
            case Kind::kF64: {
                value.type = DVA_VALUE_F64;
                value.data = const_cast<double *>(&scalars_[slot.index]);
                value.element_count = 1u;
                value.byte_size = sizeof(double);
                value.byte_capacity = sizeof(double);
                break;
            }
            case Kind::kText: {
                std::string &text = texts_[text_index++];
                value.type = DVA_VALUE_UTF8;
                value.data = const_cast<char *>(text.data());
                value.element_count = static_cast<std::uint64_t>(text.size());
                value.byte_size = value.element_count;
                value.byte_capacity = value.byte_size;
                break;
            }
            }
            values_.push_back(value);
        }
        return values_;
    }

private:
    enum class Kind { kVec, kF64, kText };
    struct Slot
    {
        const char *name;
        Kind kind;
        /// 在该 kind 对应容器里的下标（vecs_ / scalars_）。
        std::size_t index;
    };

    std::vector<Slot> slots_;
    std::vector<std::vector<double>> vecs_;
    std::vector<double> scalars_;
    std::vector<std::string> texts_;
    std::vector<dva_value> values_;
};

/// 一个算子的用例：op_id + 输出个数 + 数据输出个数（不含末尾 diagnostics）+ 输入装配。
struct OpCase
{
    const char *op_id;
    std::uint32_t output_count;
    /// 除最后一个 `diagnostics` 之外的数据输出个数。元 op 没有 diagnostics，
    /// 此时等于 output_count。
    std::uint32_t data_outputs;
    void (*build)(InputBag *bag);
};

/// 输出缓冲池：每个槽位一块连续内存，容量可单独收紧。
class OutputPool
{
public:
    /// 按 `count` 个槽位、每槽 `bytes[i]` 字节分配，并填成 `fill` 字节。
    void reset(const std::vector<std::uint64_t> &bytes, std::uint8_t fill)
    {
        buffers_.assign(bytes.size(), {});
        for (std::size_t i = 0; i < bytes.size(); ++i) {
            // +8 的余量让"收紧 1 个元素"仍然有可写的尾部，避免测到分配边界。
            buffers_[i].assign(static_cast<std::size_t>(bytes[i]) + 8u, fill);
        }
        values_.assign(bytes.size(), dva_value{});
        for (std::size_t i = 0; i < bytes.size(); ++i) {
            dva_value &v = values_[i];
            v.struct_size = static_cast<std::uint32_t>(sizeof(dva_value));
            v.type = DVA_VALUE_F64;
            v.data = buffers_[i].data();
            v.byte_capacity = bytes[i];
        }
    }

    dva_value *values() { return values_.data(); }
    std::uint32_t count() const { return static_cast<std::uint32_t>(values_.size()); }

    /// 把第 i 个槽位的容量收紧 `bytes`（不小于 0）。
    void shrink(std::uint32_t i, std::uint64_t bytes)
    {
        dva_value &v = values_[i];
        v.byte_capacity = (v.byte_capacity > bytes) ? (v.byte_capacity - bytes) : 0u;
    }

    /// 第 i 个槽位前 `bytes` 个字节是否仍然全是 `expected`。
    bool payload_is(std::uint32_t i, std::uint64_t bytes, std::uint8_t expected) const
    {
        const std::vector<std::uint8_t> &buf = buffers_[i];
        const std::uint64_t limit = (bytes < buf.size()) ? bytes : buf.size();
        for (std::uint64_t k = 0; k < limit; ++k) {
            if (buf[static_cast<std::size_t>(k)] != expected) {
                return false;
            }
        }
        return true;
    }

    std::uint64_t byte_size(std::uint32_t i) const { return values_[i].byte_size; }
    std::uint64_t element_count(std::uint32_t i) const { return values_[i].element_count; }

private:
    std::vector<std::vector<std::uint8_t>> buffers_;
    std::vector<dva_value> values_;
};

/// 统一的调用封装：顺带断言"引擎永不返回 PARTIAL"（设计 §7.6.1 末段）。
inline std::uint32_t invoke(const dva_module_api &api, const char *op_id, const dva_value *inputs,
                            std::uint32_t input_count, dva_value *outputs,
                            std::uint32_t output_count, std::string *error, int *failures)
{
    char buffer[1024] = {};
    std::uint64_t required = 0;
    const std::uint32_t status = api.invoke(nullptr, op_id, inputs, input_count, outputs,
                                            output_count, buffer, sizeof(buffer), &required);
    if (error != nullptr) {
        error->assign(buffer);
    }
    if (status == DVA_STATUS_PARTIAL && failures != nullptr) {
        std::printf("[FAIL] %s 返回了 PARTIAL（引擎侧禁用，设计 §7.6.1）\n", op_id);
        ++*failures;
    }
    return status;
}

/// 1024 点合成信号：50 Hz 正弦 + 一点噪声，fs = 1024。
inline std::vector<double> make_signal(std::size_t n = 1024)
{
    std::vector<double> v(n);
    for (std::size_t i = 0; i < n; ++i) {
        const double t = static_cast<double>(i) / 1024.0;
        v[i] = std::sin(2.0 * 3.14159265358979323846 * 50.0 * t);
    }
    return v;
}

/// 严格单调递增的转速序列（1200 → 2400 rpm），fs_speed = 10 Hz。
inline std::vector<double> make_speed(std::size_t n = 64)
{
    std::vector<double> v(n);
    for (std::size_t i = 0; i < n; ++i) {
        v[i] = 1200.0 + 1200.0 * static_cast<double>(i) / static_cast<double>(n - 1);
    }
    return v;
}

// ---------------------------------------------------------------- 各算子的输入装配
//
// 尺寸一律取小：这套测试对每个算子要跑十几次（逐槽位收紧），用 1024 点跑
// EMD/EEMD 会让 ctest 从秒级变成分钟级。分解类统一 128 点。

namespace cases {

inline void data_fs(InputBag *bag)
{
    bag->add_vec("data", make_signal());
    bag->add_f64("fs", 1024.0);
}

inline void data_fs_rpm(InputBag *bag)
{
    data_fs(bag);
    bag->add_f64("rpm", 1200.0);
}

inline void data_fs_speed(InputBag *bag)
{
    data_fs(bag);
    bag->add_vec("speed", make_speed());
    bag->add_f64("fs_speed", 10.0);
}

inline void data_fs_speed_otarget(InputBag *bag)
{
    data_fs_speed(bag);
    bag->add_f64("o_target", 2.0);
}

inline void orbit(InputBag *bag)
{
    std::vector<double> x = make_signal(512);
    std::vector<double> y = make_signal(512);
    bag->add_vec("x", std::move(x));
    bag->add_vec("y", std::move(y));
}

inline void gear_fixed(InputBag *bag)
{
    bag->add_f64("r1", 1500.0);
    bag->add_f64("z1", 23.0);
    bag->add_f64("z2", 71.0);
    bag->add_f64("n", 1480.0);
    bag->add_f64("d", 60.0);
    bag->add_f64("dd", 62.0);
    bag->add_f64("angle", 20.0);
}

inline void gear_planet(InputBag *bag)
{
    bag->add_f64("r1", 1500.0);
    bag->add_f64("zr", 84.0);
    bag->add_f64("zs", 20.0);
    bag->add_f64("zp", 32.0);
    bag->add_f64("i", 4.0);
    bag->add_f64("n", 1480.0);
    bag->add_f64("d", 60.0);
    bag->add_f64("dd", 62.0);
    bag->add_f64("angle", 20.0);
}

inline void lttb(InputBag *bag)
{
    data_fs(bag);
    bag->add_f64("threshold", 128.0);
}

inline void morphology(InputBag *bag)
{
    data_fs(bag);
    bag->add_f64("se_length", 8.0);
    bag->add_f64("num_iterations", 2.0);
}

inline void feature(InputBag *bag)
{
    data_fs(bag);
    bag->add_f64("l", 256.0);
    bag->add_f64("feature_id", 1.0);
}

inline void decomp_all(InputBag *bag)
{
    bag->add_vec("data", make_signal(128));
    bag->add_f64("fs", 1024.0);
}

inline void decomp_selected(InputBag *bag)
{
    decomp_all(bag);
    bag->add_f64("imf_index", 1.0);
}

inline void eemd_all(InputBag *bag)
{
    decomp_all(bag);
    bag->add_f64("nstd", 0.2);
    bag->add_f64("nr", 2.0);
    bag->add_f64("max_iter", 5.0);
}

inline void eemd_selected(InputBag *bag)
{
    eemd_all(bag);
    bag->add_f64("imf_index", 1.0);
}

inline void vmd_all(InputBag *bag)
{
    decomp_all(bag);
    bag->add_f64("alpha", 2000.0);
    bag->add_f64("k", 3.0);
}

inline void vmd_selected(InputBag *bag)
{
    vmd_all(bag);
    bag->add_f64("imf_index", 1.0);
}

inline void trend(InputBag *bag)
{
    std::vector<double> v(20);
    for (std::size_t i = 0; i < v.size(); ++i) {
        v[i] = 1.0 + 0.1 * static_cast<double>(i);
    }
    bag->add_vec("feature", std::move(v));
}

inline void waterfall(InputBag *bag)
{
    data_fs(bag);
    bag->add_f64("select_fs", 100.0);
}

inline void catalog(InputBag *) { }

inline void plan(InputBag *bag)
{
    bag->add_text("op_id", "spectrum.bode");
    bag->add_text("params", "{\"n\":1024}");
}

inline void configure(InputBag *bag)
{
    bag->add_text("fft_backend", "pocketfft");
}

} // namespace cases

/// 全部 28 个算子（25 个分析 + 3 个元）。顺序与 `ops/catalog.json` 一致，
/// `check_op_catalog.py` 的覆盖统计可以逐条对账。
inline const std::vector<OpCase> &op_cases()
{
    static const std::vector<OpCase> cases = {
        { "spectrum.bode", 4, 3, cases::data_fs },
        { "spectrum.envelope", 3, 2, cases::data_fs },
        { "spectrum.order.fixed", 3, 2, cases::data_fs_rpm },
        { "spectrum.order.variable", 3, 2, cases::data_fs_speed },
        { "timefreq.waterfall", 7, 6, cases::waterfall },
        { "timefreq.order_rpm", 6, 5, cases::data_fs_rpm },
        { "timefreq.order_rpm.variable", 6, 5, cases::data_fs_speed },
        { "timefreq.freq_rpm", 6, 5, cases::data_fs_rpm },
        { "timefreq.freq_rpm.variable", 6, 5, cases::data_fs_speed },
        { "timefreq.freq_time", 6, 5, cases::data_fs },
        { "plot.polar", 3, 2, cases::data_fs },
        { "plot.orbit", 3, 2, cases::orbit },
        { "order.track", 9, 8, cases::data_fs_speed_otarget },
        { "filter.morphology", 5, 4, cases::morphology },
        { "display.lttb", 5, 4, cases::lttb },
        { "feature.analysis", 5, 4, cases::feature },
        { "decomp.emd.all", 11, 10, cases::decomp_all },
        { "decomp.emd.selected", 5, 4, cases::decomp_selected },
        { "decomp.eemd.all", 11, 10, cases::eemd_all },
        { "decomp.eemd.selected", 5, 4, cases::eemd_selected },
        { "decomp.vmd.all", 11, 10, cases::vmd_all },
        { "decomp.vmd.selected", 5, 4, cases::vmd_selected },
        { "gear.fixed", 7, 6, cases::gear_fixed },
        { "gear.planet", 10, 9, cases::gear_planet },
        { "trend.svm", 2, 1, cases::trend },
        { "engine.catalog", 1, 1, cases::catalog },
        { "engine.plan", 3, 3, cases::plan },
        { "engine.configure", 2, 2, cases::configure },
    };
    return cases;
}

/// 有末尾 `diagnostics` 输出的算子：除元 op 之外全部有（设计 §7.7.1）。
inline bool has_diagnostics(const OpCase &c)
{
    return c.data_outputs < c.output_count;
}

} // namespace ops_test
} // namespace dva
