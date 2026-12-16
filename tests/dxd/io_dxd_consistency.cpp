// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// io.dxd 全量一致性测试（P3-S4 的 L5 层 / T-IO-015 / DEV-001 ⑤）
//
// 与 golden 逐位比对，口径见 P3 详细设计 §8.2：
//   通道数 / 名字 / 单位 / sample_count / native_index  —— 完全相等
//   每通道全量 FNV-1a64（23,041,567 个 double 的位模式）—— 相等
//   每通道 10 个抽样点的位模式                        —— 相等
//   file_info 的 4 个 F64                             —— 相等
//
// 为什么是"全量哈希 + 抽样点"而不是"全量数据落盘"：176 MiB 的 golden 比样本
// 文件本身还大；而只存前 N 点又只覆盖头部。哈希覆盖 100%，抽样点用于在哈希
// 不等时定位"是系统性差异还是局部差异"。
//
// 为什么不用旧进程内实现当基线：`p0/src/io/DxdReader.cpp:155` 在 rc != 0 时
// `continue`，转速通道（恒返回 10）被整条丢弃。拿它做基线等于把"转速通道不
// 存在"写进 golden。基线改用 raw SDK（tools/gen_dxd_golden.py）。
//
// 用法：
//   DVA_DXD_SDK_PATH=<sdk 目录> ./dva_io_dxd_consistency <插件> <样本.dxd> <golden.json>

#include "dva/bridge/PluginHost.h"
#include "dva/bridge/Value.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

using namespace dva::bridge;

/// ctest 的 SKIP 返回码。**必须用真 SKIP 而不是"返回 0 + 打印 [SKIP]"**：
/// 后者在 ctest 眼里就是 Passed，于是"没有 SDK 的机器"会把 dxd 套件报成绿，
/// p3_gates.py 的"全 SKIP 即未执行"判定也永远不会触发（设计 §11.3 第 7 步）。
constexpr int kSkip = 77;

int failures = 0;

void check(bool ok, const char *what)
{
    if (!ok) {
        std::printf("[FAIL] %s\n", what);
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

// ---------------------------------------------------------------- FNV-1a64

constexpr std::uint64_t kFnvOffset = 0xCBF29CE484222325ULL;
constexpr std::uint64_t kFnvPrime = 0x100000001B3ULL;

/// 按 double 的**位模式**逐字节累加，小端序。
///
/// 与 tools/gen_dxd_golden.py 的 `struct.pack("<d")` 逐字节一致。
/// 为什么按位而不是按值：`-0.0` 与 `0.0` 数值相等但位模式不同，按值哈希会
/// 把"符号零"这类差异吞掉（§8.1）。
/// 增量哈希器。用对象而不是 `fnv1a64_add(h, v)` 这种两参数函数：
/// `(uint64_t, double)` 相邻且可互转，写反了编译器不报错
/// （clang-tidy 的 bugprone-easily-swappable-parameters 会拦）。
struct fnv64
{
    std::uint64_t h = kFnvOffset;

    void add(double v)
    {
        std::uint64_t bits = 0;
        std::memcpy(&bits, &v, sizeof(bits));
        for (int i = 0; i < 8; ++i) {
            h ^= (bits >> (8 * i)) & 0xFFULL; // 低字节先出 = 小端
            h *= kFnvPrime;
        }
    }
};

// ---------------------------------------------------------------- golden 解析
//
// 只解析本仓库生成的那种**行式 JSON**（每个通道一行），不做通用解析器。
// 为什么可以这么省：golden 由 tools/gen_dxd_golden.py 生成，格式由我们控制；
// 引入一个 JSON 库只为读一个自己写的文件，不划算。格式一旦变了，
// 这里会因为"字段缺失"直接报错，不会静默通过。

struct golden_point
{
    std::uint64_t index = 0;
    std::uint64_t bits = 0;
};

struct golden_channel
{
    int native_index = -1;
    std::string name;
    std::string unit;
    std::uint64_t sample_count = 0;
    std::uint64_t fnv = 0;
    bool has_fnv = false;
    /// 异步通道的时间戳全量哈希（§8.2：异步 ts 也要位级一致）。
    std::uint64_t ts_fnv = 0;
    bool has_ts_fnv = false;
    std::vector<golden_point> points;
};

struct golden_file
{
    double sample_rate = 0.0;
    double start_days = 0.0;
    double duration = 0.0;
    std::uint64_t native_channel_count = 0;
    std::vector<golden_channel> channels;
};

std::size_t find_after(const std::string &line, const char *key)
{
    const std::size_t pos = line.find(key);
    return pos == std::string::npos ? std::string::npos : pos + std::strlen(key);
}

bool read_uint(const std::string &line, const char *key, std::uint64_t *out)
{
    std::size_t pos = find_after(line, key);
    if (pos == std::string::npos) {
        return false;
    }
    std::uint64_t v = 0;
    bool any = false;
    while (pos < line.size() && line[pos] >= '0' && line[pos] <= '9') {
        v = v * 10 + static_cast<std::uint64_t>(line[pos] - '0');
        ++pos;
        any = true;
    }
    if (!any) {
        return false;
    }
    *out = v;
    return true;
}

bool read_hex64(const std::string &line, const char *key, std::uint64_t *out)
{
    std::size_t pos = find_after(line, key);
    if (pos == std::string::npos) {
        return false;
    }
    // golden 里的十六进制带 0x 前缀。不跳过的话 '0' 被当成一位十六进制、
    // 紧接着的 'x' 终止循环，结果是"解析成功但值为 0"——比解析失败更坏，
    // 因为后面会比出一片假的"位模式不符"（第一版就是这样）。
    if (pos + 1 < line.size() && line[pos] == '0'
        && (line[pos + 1] == 'x' || line[pos + 1] == 'X')) {
        pos += 2;
    }
    std::uint64_t v = 0;
    bool any = false;
    while (pos < line.size()) {
        const char c = line[pos];
        int d = -1;
        if (c >= '0' && c <= '9') {
            d = c - '0';
        } else if (c >= 'a' && c <= 'f') {
            d = c - 'a' + 10;
        } else if (c >= 'A' && c <= 'F') {
            d = c - 'A' + 10;
        } else {
            break;
        }
        v = (v << 4) | static_cast<std::uint64_t>(d);
        ++pos;
        any = true;
    }
    if (!any) {
        return false;
    }
    *out = v;
    return true;
}

bool read_quoted(const std::string &line, const char *key, std::string *out)
{
    std::size_t pos = find_after(line, key);
    if (pos == std::string::npos || pos >= line.size() || line[pos] != '"') {
        return false;
    }
    ++pos;
    const std::size_t end = line.find('"', pos);
    if (end == std::string::npos) {
        return false;
    }
    *out = line.substr(pos, end - pos);
    return true;
}

bool read_double(const std::string &line, const char *key, double *out)
{
    std::size_t pos = find_after(line, key);
    if (pos == std::string::npos) {
        return false;
    }
    const std::size_t end = line.find_first_of(",}\n", pos);
    const std::string text =
            line.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
    try {
        *out = std::stod(text);
    } catch (...) {
        return false;
    }
    return true;
}

/// 解析 `{"i": 123, "bits": "0x..."}` 的序列。
void parse_points(const std::string &line, std::vector<golden_point> *out)
{
    std::size_t pos = 0;
    while ((pos = line.find("{\"i\": ", pos)) != std::string::npos) {
        pos += 6;
        golden_point p;
        while (pos < line.size() && line[pos] >= '0' && line[pos] <= '9') {
            p.index = p.index * 10 + static_cast<std::uint64_t>(line[pos] - '0');
            ++pos;
        }
        const std::size_t bits_pos = line.find("\"bits\": \"", pos);
        if (bits_pos == std::string::npos) {
            break;
        }
        pos = bits_pos + 9;
        if (pos + 1 < line.size() && line[pos] == '0'
            && (line[pos + 1] == 'x' || line[pos + 1] == 'X')) {
            pos += 2; // 与 read_hex64 同理：0x 前缀不跳过会解析成 0
        }
        std::uint64_t v = 0;
        while (pos < line.size()) {
            const char c = line[pos];
            int d = -1;
            if (c >= '0' && c <= '9') {
                d = c - '0';
            } else if (c >= 'a' && c <= 'f') {
                d = c - 'a' + 10;
            } else if (c >= 'A' && c <= 'F') {
                d = c - 'A' + 10;
            } else {
                break;
            }
            v = (v << 4) | static_cast<std::uint64_t>(d);
            ++pos;
        }
        p.bits = v;
        out->push_back(p);
    }
}

bool load_golden(const char *path, golden_file *out)
{
    std::FILE *fh = std::fopen(path, "rb");
    if (fh == nullptr) {
        std::printf("  打不开 golden：%s\n", path);
        return false;
    }
    std::string text;
    char buf[4096];
    while (std::size_t n = std::fread(buf, 1, sizeof(buf), fh)) {
        text.append(buf, n);
    }
    std::fclose(fh);

    // 顶层字段（不在通道行里）
    std::size_t line_start = 0;
    while (line_start < text.size()) {
        std::size_t line_end = text.find('\n', line_start);
        if (line_end == std::string::npos) {
            line_end = text.size();
        }
        const std::string line = text.substr(line_start, line_end - line_start);
        line_start = line_end + 1;

        if (line.find("\"file_info\":") != std::string::npos) {
            read_double(line, "\"sample_rate\": ", &out->sample_rate);
            read_double(line, "\"start_store_time_days\": ", &out->start_days);
            read_double(line, "\"duration_s\": ", &out->duration);
        }
        if (line.find("\"native_channel_count\":") != std::string::npos) {
            read_uint(line, "\"native_channel_count\": ", &out->native_channel_count);
        }
        if (line.find("{\"index\": ") == std::string::npos) {
            continue;
        }

        golden_channel ch;
        std::uint64_t v = 0;
        if (read_uint(line, "\"index\": ", &v)) {
            ch.native_index = static_cast<int>(v);
        }
        read_quoted(line, "\"name\": ", &ch.name);
        read_quoted(line, "\"unit\": ", &ch.unit);
        read_uint(line, "\"sample_count\": ", &ch.sample_count);
        ch.has_fnv = read_hex64(line, "\"fnv1a64\": \"", &ch.fnv);
        ch.has_ts_fnv = read_hex64(line, "\"ts_fnv1a64\": \"", &ch.ts_fnv);
        parse_points(line, &ch.points);
        out->channels.push_back(ch);
    }
    return !out->channels.empty();
}

// ---------------------------------------------------------------- 插件调用

struct read_req
{
    int channel = 0;
    std::uint64_t start = 0;
    std::uint64_t count = 0;
};

/// 按块读，块缓冲由调用方持有（这里复用同一块 256K，不每块分配）。
invoke_reply read_block(const plugin_ref &p, void *inst, const read_req &req,
                        std::vector<double> &samples, std::vector<double> *ts)
{
    const double ch = static_cast<double>(req.channel);
    const double st = static_cast<double>(req.start);
    const double ct = static_cast<double>(req.count);
    std::vector<value> in;
    in.push_back(value::from_f64("channel", &ch, 1));
    in.push_back(value::from_f64("start", &st, 1));
    in.push_back(value::from_f64("count", &ct, 1));

    std::vector<value> out;
    out.push_back(value::writable_f64("samples", samples.data(), samples.size()));
    if (ts != nullptr) {
        // 异步通道必须同时给时间戳输出：契约规定 HAS_TIMESTAMPS 的通道缺这一路
        // 就返回 BUFFER_TOO_SMALL（第一版没传，1567 点的转速通道整块读失败）。
        out.push_back(value::writable_f64("timestamps", ts->data(), ts->size()));
    }
    return invoke(p, inst, "io.read", in, out);
}

constexpr std::uint64_t kBlock = 256ULL * 1024ULL; // 设计 §4.6 的分析场景参考值

} // namespace

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 4) {
        std::printf("用法：%s <插件路径> <样本.dxd> <golden.json>\n", argv[0]);
        return 2;
    }

    golden_file golden;
    if (!load_golden(argv[3], &golden)) {
        std::printf("GOLDEN_LOAD_FAILED\n");
        return 2;
    }
    std::printf("golden：%zu 通道，native_count=%llu，fs=%.3f\n", golden.channels.size(),
                static_cast<unsigned long long>(golden.native_channel_count), golden.sample_rate);

    plugin_host host;
    load_result lr = host.load(argv[1]);
    if (!lr.ok) {
        std::printf("[SKIP] 无法加载插件：%s\n", lr.error.c_str());
        return kSkip;
    }
    const std::vector<plugin_ref> all = host.plugins();
    const plugin_ref p = all.back();
    instance_result ir = create_instance(p);
    if (!ir.ok) {
        std::printf("INSTANCE_FAILED: %s\n", ir.error.c_str());
        return 2;
    }
    void *inst = ir.instance->handle();

    // ---- open ----
    std::string path = argv[2];
    std::vector<value> in;
    in.push_back(value::owned_utf8("path", path));
    double file_info[5] = { 0, 0, 0, 0, 0 };
    std::vector<value> out;
    out.push_back(value::writable_f64("file", file_info, 5));
    invoke_reply r = invoke(p, inst, "io.open", in, out);
    if (r.status == DVA_STATUS_UNSUPPORTED) {
        // 缺 SDK：这一层根本跑不了。返回真 SKIP，让 ctest 报 ***Skipped，
        // 而不是"返回 0 假装通过"。
        std::printf("[SKIP] 无法打开（多为缺 SDK）：%s\n", r.error.c_str());
        return kSkip;
    }
    if (!r.ok()) {
        std::printf("OPEN_FAILED: %s\n", r.error.c_str());
        return 2;
    }
    std::printf("open：fs=%.3f duration=%.3f start_days=%.6f native_count=%.0f\n", file_info[0],
                file_info[1], file_info[2], file_info[3]);

    // ---- 文件级字段 ----
    check(file_info[0] == golden.sample_rate, "file_info：sample_rate 逐位一致");
    check(file_info[1] == golden.duration, "file_info：duration 逐位一致");
    check(file_info[2] == golden.start_days, "file_info：start_store_time 逐位一致");
    check(static_cast<std::uint64_t>(file_info[3]) == golden.native_channel_count,
          "file_info：native_channel_count 一致");

    // ---- 通道描述符 ----
    std::vector<unsigned char> desc_buf;
    {
        std::vector<value> dout;
        dout.push_back(value::writable_bytes("channels", nullptr, 0));
        invoke_reply dr = invoke(p, inst, "io.channels", {}, dout);
        if (dr.status != DVA_STATUS_BUFFER_TOO_SMALL) {
            std::printf("CHANNELS_FAILED: status=%u\n", dr.status);
            return 2;
        }
        const std::size_t need = dr.outputs.empty() ? 0 : dr.outputs[0].byte_size();
        desc_buf.assign(need, 0);
        std::vector<value> dout2;
        dout2.push_back(value::writable_bytes("channels", desc_buf.data(), desc_buf.size()));
        dr = invoke(p, inst, "io.channels", {}, dout2);
        if (!dr.ok()) {
            std::printf("CHANNELS_FAILED: %s\n", dr.error.c_str());
            return 2;
        }
    }
    const auto *desc = reinterpret_cast<const dva_channel_desc *>(desc_buf.data());
    const std::size_t n_desc = desc_buf.size() / sizeof(dva_channel_desc);

    check(n_desc == golden.channels.size(), "channels：数量与 golden 一致");

    // ---- 逐通道全量比对 ----
    std::vector<double> block(kBlock, 0.0);
    std::vector<double> ts_block(kBlock, 0.0);
    for (const golden_channel &gc : golden.channels) {
        // 用 native_index 配对：会话内下标是插件自己排的，golden 记的是原生索引
        const dva_channel_desc *d = nullptr;
        for (std::size_t i = 0; i < n_desc; ++i) {
            if (desc[i].native_index == static_cast<std::uint64_t>(gc.native_index)) {
                d = &desc[i];
                break;
            }
        }
        if (d == nullptr) {
            std::printf("[FAIL] ch%d：插件没有这个原生索引的通道\n", gc.native_index);
            ++failures;
            continue;
        }
        const std::size_t session_id = static_cast<std::size_t>(d - desc);

        std::string tag = "ch" + std::to_string(gc.native_index);
        check(std::string(d->name) == gc.name, (tag + "：name 逐字节一致").c_str());
        check(std::string(d->unit) == gc.unit, (tag + "：unit 逐字节一致").c_str());
        check(d->sample_count == gc.sample_count, (tag + "：sample_count 一致").c_str());
        if (gc.sample_count == 0 || !gc.has_fnv) {
            continue;
        }

        const bool need_ts = (d->kind == DVA_CH_ASYNC);
        fnv64 hash;
        fnv64 hash_ts;
        std::uint64_t start = 0;
        std::uint64_t captured = 0;
        std::size_t point_cursor = 0;
        bool mismatch = false;
        while (start < gc.sample_count) {
            const std::uint64_t want =
                    (gc.sample_count - start < kBlock) ? (gc.sample_count - start) : kBlock;
            const invoke_reply rr =
                    read_block(p, inst, { static_cast<int>(session_id), start, want }, block,
                               need_ts ? &ts_block : nullptr);
            if (!rr.ok() || rr.outputs.empty() || rr.outputs[0].element_count() != want) {
                std::printf("[FAIL] %s：块 [%llu,+%llu) 读取异常 status=%u got=%llu err=%s\n",
                            tag.c_str(), static_cast<unsigned long long>(start),
                            static_cast<unsigned long long>(want), rr.status,
                            static_cast<unsigned long long>(
                                    rr.outputs.empty() ? 0 : rr.outputs[0].element_count()),
                            rr.error.c_str());
                ++failures;
                mismatch = true;
                break;
            }
            for (std::uint64_t i = 0; i < want; ++i) {
                hash.add(block[i]);
            }
            if (need_ts) {
                if (rr.outputs.size() < 2 || rr.outputs[1].element_count() != want) {
                    std::printf("[FAIL] %s：块 [%llu,+%llu) 时间戳缺失（got=%llu）\n", tag.c_str(),
                                static_cast<unsigned long long>(start),
                                static_cast<unsigned long long>(want),
                                static_cast<unsigned long long>(
                                        rr.outputs.size() < 2 ? 0 : rr.outputs[1].element_count()));
                    ++failures;
                    mismatch = true;
                    break;
                }
                for (std::uint64_t i = 0; i < want; ++i) {
                    hash_ts.add(ts_block[i]);
                }
            }
            // 抽样点：只在当前块内取，避免为它单独 seek
            while (point_cursor < gc.points.size()
                   && gc.points[point_cursor].index < start + want) {
                const golden_point &gp = gc.points[point_cursor];
                if (gp.index >= start) {
                    const double v = block[gp.index - start];
                    std::uint64_t bits = 0;
                    std::memcpy(&bits, &v, sizeof(bits));
                    if (bits != gp.bits) {
                        std::printf("[FAIL] %s：抽样点 i=%llu 位模式不符 got=0x%016llx "
                                    "want=0x%016llx\n",
                                    tag.c_str(), static_cast<unsigned long long>(gp.index),
                                    static_cast<unsigned long long>(bits),
                                    static_cast<unsigned long long>(gp.bits));
                        ++failures;
                        mismatch = true;
                    }
                    ++captured;
                }
                ++point_cursor;
            }
            start += want;
        }
        if (mismatch) {
            continue;
        }
        if (hash.h != gc.fnv) {
            std::printf("[FAIL] %s：全量 FNV-1a64 不符 got=0x%016llx want=0x%016llx\n", tag.c_str(),
                        static_cast<unsigned long long>(hash.h),
                        static_cast<unsigned long long>(gc.fnv));
            ++failures;
            continue;
        }
        if (gc.has_ts_fnv) {
            if (hash_ts.h != gc.ts_fnv) {
                std::printf("[FAIL] %s：时间戳全量 FNV-1a64 不符 got=0x%016llx want=0x%016llx\n",
                            tag.c_str(), static_cast<unsigned long long>(hash_ts.h),
                            static_cast<unsigned long long>(gc.ts_fnv));
                ++failures;
                continue;
            }
            std::printf("[PASS] %s：时间戳 %llu 点全量哈希一致（0x%016llx）\n", tag.c_str(),
                        static_cast<unsigned long long>(gc.sample_count),
                        static_cast<unsigned long long>(hash_ts.h));
        }
        std::printf("[PASS] %s：%llu 点全量哈希一致（0x%016llx），%llu 个抽样点位模式一致\n",
                    tag.c_str(), static_cast<unsigned long long>(gc.sample_count),
                    static_cast<unsigned long long>(hash.h),
                    static_cast<unsigned long long>(captured));
    }

    // ---- close 幂等 ----
    const invoke_reply c1 = invoke(p, inst, "io.close", {}, {});
    const invoke_reply c2 = invoke(p, inst, "io.close", {}, {});
    check(c1.ok() && c2.ok(), "close：幂等（两次都 OK）");

    if (failures == 0) {
        std::printf("\nIO_DXD_CONSISTENCY_PASSED\n");
        return 0;
    }
    std::printf("\nIO_DXD_CONSISTENCY_FAILED: %d\n", failures);
    return 1;
}
