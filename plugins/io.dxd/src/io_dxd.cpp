// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// io.dxd 插件主体（P3-S3）：会话状态机 + 5 个 op + 入口。
//
// 这个文件实现 IO-DATA-PLANE-CONTRACT.md 的全部 op。实现顺序严格按契约
// §5.4.1 的六步，不得重排——重排会让"缓冲不足"与"部分读取"的优先级反转。
//
// 三件事在这里集中处理，因为它们互相纠缠：
//   1. reader 槽位池（§7.1）：SDK 没有 DWRemoveReader，槽位只能复用不能释放
//   2. 全局锁 + SetActiveReader（§7.2）：逻辑并发、物理串行
//   3. 时间戳契约（§6）：double 秒 + 一条统一原则"无法解释就失败，可疑就降级"

#define DVA_ABI_BUILDING_PLUGIN 1

#include "dva/abi/dva_abi.h"

#include "classify.h"
#include "sdk_binding.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace dva {
namespace io_dxd {
namespace {

// **op 集合的机器可读声明**——check_io_contract.py 的解析锚点。
//
// 为什么不靠正则扫全文：module_id 也是 "io.dxd" 这样的字符串字面量，扫全文会把它
// 误当成 op（v1 的 check_io_contract 就报过 "插件有但契约没定义：io.dxd"）。
// 显式数组既准确，又与契约文档 §5.0 的清单形成对称的双向检查。
constexpr const char *kOps[] = {
    "io.probe",
    "io.open",
    "io.channels",
    "io.read",
    "io.close",
};

using sdk::api;
using sdk::DWChannel;
using sdk::DWFileInfo;

// ---------------------------------------------------------------- 槽位池

/// 并发会话上限。P5 的模型是"少量文件并行、大量任务串行"，8 个够用；
/// 超过就该排队而不是继续开（ADR-0006 的复评触发条件之一是"实例要开多文件"）。
constexpr int kMaxSlots = 8;

struct slot_pool
{
    std::mutex mu;
    std::vector<int> free_slots;
    int high_water = 0;

    /// 借一个槽位。达上限返回 -1。
    int acquire()
    {
        std::lock_guard<std::mutex> g(mu);
        if (!free_slots.empty())
        {
            const int s = free_slots.back();
            free_slots.pop_back();
            return s;
        }
        if (high_water >= kMaxSlots)
        {
            return -1;
        }
        if (!sdk::instance().loaded())
        {
            return -1;
        }
        if (sdk::instance().add_reader() != sdk::DWSTAT_OK)
        {
            return -1;
        }
        return high_water++;
    }

    /// 归还槽位。**不调用任何 SDK 释放函数**——SDK 没有这个能力。
    void release(int slot)
    {
        if (slot < 0)
        {
            return;
        }
        std::lock_guard<std::mutex> g(mu);
        free_slots.push_back(slot);
    }
};

slot_pool &pool()
{
    static slot_pool p;
    return p;
}

/// 所有 SDK 调用必须持它。DWSetActiveReader 是全局状态，任何线程都可能改它。
std::mutex &sdk_mutex()
{
    static std::mutex m;
    return m;
}

// ---------------------------------------------------------------- 通道条目

struct channel_entry
{
    dva_channel_desc desc{};
    std::string name;
    std::string unit;
    int sdk_type = sdk::DW_CH_TYPE_SYNC;
    /// 是否已识别的 CH_TYPE（0/1/2）。未知值虽然映射成 ASYNC，
    /// 但**不获得 rc=10 的接受资格**（契约 §5.4.3 前置 2）。
    bool kind_known = true;
};

// ---------------------------------------------------------------- 会话

enum class state
{
    empty = 0,
    open = 1,
    closed = 2,
};

struct session
{
    state st = state::empty;
    int slot = -1;
    std::string path;
    double duration_s = 0.0;
    double file_sample_rate = 0.0;
    /// 文件里的原生通道总数（含本版不支持的：数组/文本/复数/未知 kind）。
    /// 与 io.channels 返回的"可读通道数"是**两个不同的数**（§4.3 / P1-8）。
    int native_channel_count = 0;
    std::vector<std::unique_ptr<channel_entry>> channels;
    /// 通道表是否已枚举。**不能只看 channels.empty()**：若整个文件全是本版
    /// 不支持的通道，channels 会一直是空的，于是每次 io.channels 都重新枚举、
    /// 把计数重复累加一遍。
    bool enumerated = false;
    unsupported_summary unsup;

    ~session()
    {
        if (st == state::open)
        {
            do_close();
        }
        pool().release(slot);
        slot = -1;
    }

    void do_close()
    {
        if (slot >= 0 && sdk::instance().loaded())
        {
            std::lock_guard<std::mutex> g(sdk_mutex());
            sdk::instance().set_active_reader(slot);
            sdk::instance().close_data_file();
        }
        st = state::closed;
        channels.clear();
        // **必须一起复位**：`enumerated` 与 `channels` 是一对状态，只清一个就会
        // 留下"说枚举过了、但表是空的"这种自相矛盾。
        //
        // 这个缺陷是 P5-S2-01 的适配器测出来的（真实后果，不是洁癖）：
        // 契约 §3.1 的 `Closed -- io.open --> Open` 是**合法边**，复用同一会话
        // 重开之后 `op_channels` 看到 `enumerated == true` 就跳过枚举，
        // 于是 `s->channels` 恒空、`need == 0`、返回 BUFFER_TOO_SMALL + 0 字节。
        // 宿主侧只能得出"这个文件没有通道"，M3 于是报 `kNoChannel`——
        // 一个合法文件被诊断成"没有通道"，而且每次都是这样，不是偶发。
        enumerated = false;
        // 不支持通道的计数同理：重开后会重新枚举一遍，不清零就是重复累加。
        unsup = unsupported_summary{};
    }
};

// ---------------------------------------------------------------- 参数辅助

const dva_value *find_input(const dva_value *in, std::uint32_t n, const char *name)
{
    if (in == nullptr)
    {
        return nullptr;
    }
    for (std::uint32_t i = 0; i < n; ++i)
    {
        if (in[i].name != nullptr && std::strcmp(in[i].name, name) == 0)
        {
            return &in[i];
        }
    }
    return nullptr;
}

dva_value *find_output(dva_value *out, std::uint32_t n, const char *name)
{
    if (out == nullptr)
    {
        return nullptr;
    }
    for (std::uint32_t i = 0; i < n; ++i)
    {
        if (out[i].name != nullptr && std::strcmp(out[i].name, name) == 0)
        {
            return &out[i];
        }
    }
    return nullptr;
}

std::uint32_t diag(char *buf, std::uint64_t cap, std::uint64_t *req, const std::string &msg)
{
    if (req != nullptr)
    {
        *req = msg.size() + 1u;
    }
    if (buf != nullptr && cap > 0)
    {
        const std::size_t n = (msg.size() + 1u < cap) ? msg.size() : (cap - 1u);
        std::memcpy(buf, msg.data(), n);
        buf[n] = '\0';
    }
    // 默认返回 INVALID_VALUE。**不能返回 OK**——v1 这里返回 OK，
    // 导致所有 `return diag(...)` 把失败当成功（冒烟测试里 open 失败但
    // 返回 OK，后续 channels 拿到空列表）。
    return DVA_STATUS_INVALID_VALUE;
}

/// 只写诊断文本、不决定状态码。
///
/// 为什么不复用 `diag`：`diag` 的返回值是 INVALID_VALUE（失败）。而"文件里有
/// 3 个通道本版读不了"不是调用失败——文件打开成功、其余通道可读，这是**成功
/// 但需要告知**的情形（契约 §10：诊断要点名五类原因，同时操作仍返回 OK）。
void note(char *buf, std::uint64_t cap, std::uint64_t *req, const std::string &msg)
{
    if (req != nullptr)
    {
        *req = msg.size() + 1u;
    }
    if (buf != nullptr && cap > 0)
    {
        const std::size_t n = (msg.size() + 1u < cap) ? msg.size() : (cap - 1u);
        std::memcpy(buf, msg.data(), n);
        buf[n] = '\0';
    }
}

bool read_index(const dva_value *v, std::uint64_t *out)
{
    if (v == nullptr || v->type != DVA_VALUE_F64 || v->element_count < 1 || v->data == nullptr)
    {
        return false;
    }
    const double d = static_cast<const double *>(v->data)[0];
    // 契约 §5.4.1 第 1 步：必须是 [0, 2^53) 内的整数值
    if (!std::isfinite(d) || d < 0.0 || std::floor(d) != d)
    {
        return false;
    }
    *out = static_cast<std::uint64_t>(d);
    return true;
}

// ---------------------------------------------------------------- 时间戳契约

/// §6.2 的有效域检查。返回 (ok, 原因)。
bool ts_domain_ok(const double *ts, std::size_t n, double duration_s, std::string *why)
{
    const double tol = std::max(1e-6, duration_s * 1e-6);
    for (std::size_t i = 0; i < n; ++i)
    {
        if (std::isnan(ts[i]))
        {
            *why = "时间戳第 " + std::to_string(i) + " 点未写入（哨兵残留）";
            return false;
        }
        if (!std::isfinite(ts[i]))
        {
            *why = "时间戳第 " + std::to_string(i) + " 点非有限";
            return false;
        }
        if (ts[i] < 0.0)
        {
            *why = "时间戳第 " + std::to_string(i) + " 点为负";
            return false;
        }
    }
    // 上界用**跨度**而不是绝对值。
    //
    // 原规则是 `ts[i] <= duration + tol`，它把"时间戳以文件起点为原点"当成了
    // 事实。P3-S5 用第二个真实样本证伪了这一点：`example_complex.dxd` 的
    // duration = 0.1755 s，而它的异步通道时间戳从 **62.274671 s** 开始（跨度
    // 0.174278 s，完全在时长内）。按原规则，这个**合法文件**会被判成
    // INTERNAL_ERROR 而打不开——正是"宁可报错不吞错"那条取舍反过来咬了合法数据。
    //
    // 有意义的约束是：一个通道的时间戳跨度不可能超过文件时长。绝对偏移是
    // 采集起点与存储起点的差，SDK 不解释它（§6.5 的纪元未知同理），我们也不该猜。
    if (n > 0)
    {
        const double span = ts[n - 1] - ts[0];
        if (span > duration_s + tol)
        {
            *why = "时间戳跨度 " + std::to_string(span) + " s 超过文件时长 "
                   + std::to_string(duration_s) + " s";
            return false;
        }
    }
    return true;
}

/// 严格递增检查。返回第一个违序位置，全部通过返回 n。
std::size_t ts_first_non_monotonic(const double *ts, std::size_t n)
{
    for (std::size_t i = 1; i < n; ++i)
    {
        if (!(ts[i] > ts[i - 1]))
        {
            return i;
        }
    }
    return n;
}

// ---------------------------------------------------------------- ops

std::uint32_t op_probe(const dva_value *in, std::uint32_t in_n, dva_value *out,
                       std::uint32_t out_n, char *err, std::uint64_t err_cap,
                       std::uint64_t *err_req)
{
    const dva_value *path = find_input(in, in_n, "path");
    if (path == nullptr || path->type != DVA_VALUE_UTF8 || path->data == nullptr)
    {
        return diag(err, err_cap, err_req, "缺少参数 path");
    }

    const sdk::load_result lr = sdk::load();
    dva_value *fmt = find_output(out, out_n, "format");
    dva_value *ver = find_output(out, out_n, "sdk_version");
    dva_value *reason = find_output(out, out_n, "reason");

    auto put = [](dva_value *v, const std::string &s) {
        if (v == nullptr || v->type != DVA_VALUE_UTF8 || v->data == nullptr
            || v->byte_capacity < s.size())
        {
            return false;
        }
        std::memcpy(v->data, s.data(), s.size());
        v->element_count = s.size();
        v->byte_size = s.size();
        return true;
    };

    if (!lr.ok)
    {
        put(fmt, "");
        put(ver, "");
        if (reason != nullptr)
        {
            put(reason, lr.reason);
        }
        return DVA_STATUS_UNSUPPORTED;
    }

    // 只做四件事：路径非空、扩展名、SDK 可用、能否读到通道表。
    // 不读样本、不扫 NaN（契约 §5.1 的职责边界）。
    const std::string p(reinterpret_cast<const char *>(path->data), path->byte_size);
    std::string ext = "dxd";
    const std::size_t dot = p.find_last_of('.');
    if (dot != std::string::npos)
    {
        std::string e = p.substr(dot + 1);
        for (auto &c : e)
        {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        if (e == "dxz" || e == "d7d" || e == "dxd")
        {
            ext = e;
        }
    }
    put(fmt, ext);
    put(ver, lr.version);

    // 第四件事：**真去开一次**（借一个临时槽位，开完立刻关、立刻还）。
    //
    // 只看扩展名等于没回答"能不能打开"——4 KB 垃圾字节命名成 .dxd 也会被判 OK，
    // 而契约 §5.1 要求损坏文件返回 UNSUPPORTED + 原因（"不允许 probe 因文件损坏
    // 而崩溃；损坏是 UNSUPPORTED"）。P3-S5 的 badfiles 用例就是靠这一条抓到的。
    // `p` 在上面算扩展名时已经取过了，这里复用（不要重复声明）。
    const int slot = pool().acquire();
    if (slot < 0)
    {
        // 槽位满不代表文件不可打开。probe 是只读探测，不该因为别的会话占满槽位
        // 就报"打不开"——那会让 UI 显示假原因。返回 OK + 诊断说明"未验证"。
        if (reason != nullptr)
        {
            put(reason, "槽位已满，未做打开验证");
        }
        return DVA_STATUS_OK;
    }

    DWFileInfo fi{};
    std::int32_t rc = sdk::DWSTAT_ERROR;
    {
        std::lock_guard<std::mutex> g(sdk_mutex());
        if (sdk::instance().set_active_reader(slot) == sdk::DWSTAT_OK)
        {
            rc = sdk::instance().open_data_file(p.c_str(), &fi);
            if (rc == sdk::DWSTAT_OK)
            {
                sdk::instance().close_data_file();
            }
        }
    }
    pool().release(slot);

    switch (rc)
    {
    case sdk::DWSTAT_OK:
        return DVA_STATUS_OK;
    case sdk::DWSTAT_ERROR_FILE_ALREADY_IN_USE:
        // 已被某个会话打开 → 格式一定是可识别的。若这里报 UNSUPPORTED，
        // "打开着的时候再 probe 一次"会得到与事实相反的结果（评审 P1-5）。
        return DVA_STATUS_OK;
    case sdk::DWSTAT_ERROR_FILE_CORRUPT:
        if (reason != nullptr)
        {
            put(reason, "文件损坏或格式不识别");
        }
        return DVA_STATUS_UNSUPPORTED;
    case sdk::DWSTAT_ERROR_FILE_CANNOT_OPEN:
        if (reason != nullptr)
        {
            put(reason, "无法打开文件（路径或权限问题）");
        }
        return DVA_STATUS_INVALID_VALUE;
    default:
        if (reason != nullptr)
        {
            put(reason, "打开失败，SDK 返回码 " + std::to_string(rc));
        }
        return DVA_STATUS_UNSUPPORTED;
    }
}

std::uint32_t op_open(session *s, const dva_value *in, std::uint32_t in_n, dva_value *out,
                      std::uint32_t out_n, char *err, std::uint64_t err_cap,
                      std::uint64_t *err_req)
{
    if (s->st == state::open)
    {
        return diag(err, err_cap, err_req, "同一实例重复 io.open");
    }
    const dva_value *path = find_input(in, in_n, "path");
    if (path == nullptr || path->type != DVA_VALUE_UTF8 || path->data == nullptr)
    {
        return diag(err, err_cap, err_req, "缺少参数 path");
    }
    dva_value *file = find_output(out, out_n, "file");
    if (file == nullptr || file->type != DVA_VALUE_F64 || file->data == nullptr
        || file->byte_capacity < 5u * sizeof(double))
    {
        return diag(err, err_cap, err_req, "io.open 需要 file 输出（F64[5]）");
    }

    const sdk::load_result lr = sdk::load();
    if (!lr.ok)
    {
        diag(err, err_cap, err_req, lr.reason);
        return DVA_STATUS_UNSUPPORTED; // 缺 SDK 是"能力缺失"，不是"参数错"
    }

    const int slot = pool().acquire();
    if (slot < 0)
    {
        diag(err, err_cap, err_req,
             "同时打开的文件数已达上限（" + std::to_string(kMaxSlots) + "）");
        return DVA_STATUS_INTERNAL_ERROR;
    }

    const std::string p(reinterpret_cast<const char *>(path->data), path->byte_size);

    DWFileInfo fi{};
    std::int32_t rc = sdk::DWSTAT_ERROR;
    {
        std::lock_guard<std::mutex> g(sdk_mutex());
        if (sdk::instance().set_active_reader(slot) != sdk::DWSTAT_OK)
        {
            pool().release(slot);
            return diag(err, err_cap, err_req, "切换 reader 槽位失败");
        }
        rc = sdk::instance().open_data_file(p.c_str(), &fi);
    }
    if (rc != sdk::DWSTAT_OK)
    {
        pool().release(slot); // S-4：open 失败必须立即归还槽位
        // 状态码必须按契约 §4.7 的表映射，不能一律 INVALID_VALUE：
        //   "文件损坏"不是调用方传错参数（那是 INVALID_VALUE 的语义），
        //   而是"这个格式本版读不了"→ UNSUPPORTED。混在一起会让上层把
        //   "换个文件试试"和"检查你的路径参数"两种完全不同的处置搞混。
        std::string why;
        std::uint32_t status = DVA_STATUS_INTERNAL_ERROR;
        switch (rc)
        {
        case sdk::DWSTAT_ERROR_FILE_CANNOT_OPEN:
            why = "无法打开文件（路径或权限问题）";
            status = DVA_STATUS_INVALID_VALUE;
            break;
        case sdk::DWSTAT_ERROR_FILE_ALREADY_IN_USE:
            why = "文件已被占用（可能已被本进程另一个会话或其它程序打开）";
            status = DVA_STATUS_INTERNAL_ERROR;
            break;
        case sdk::DWSTAT_ERROR_FILE_CORRUPT:
            why = "文件损坏或格式不识别";
            status = DVA_STATUS_UNSUPPORTED;
            break;
        default:
            why = "打开失败，SDK 返回码 " + std::to_string(rc);
            status = DVA_STATUS_INTERNAL_ERROR;
            break;
        }
        diag(err, err_cap, err_req, why);
        return status;
    }

    s->st = state::open;
    s->slot = slot;
    s->path = p;
    s->duration_s = fi.duration;
    s->file_sample_rate = fi.sample_rate;

    // 通道数在 open 时就能拿到：`DWGetChannelListCount` 只读元数据，不解码样本
    // （P-3 要测的就是这一步的耗时）。契约 §5.2 把 file[3] 定义为
    // native_channel_count，所以这里必须回填真实值——v1 写 0 并注释
    // "io.channels 之前还不知道"，但那个"不知道"是我们自己造成的：整个
    // P3-S4 的全量一致性比对因此报了一项 file_info 不符。
    {
        std::lock_guard<std::mutex> g(sdk_mutex());
        sdk::instance().set_active_reader(slot);
        const std::int32_t n = sdk::instance().get_channel_list_count();
        s->native_channel_count = (n > 0) ? n : 0; // 0 通道是合法状态（§7.6）
    }

    double *f = static_cast<double *>(file->data);
    f[0] = fi.sample_rate;
    f[1] = fi.duration;
    f[2] = fi.start_store_time; // 不透明值，纪元未知（§6.5）
    f[3] = static_cast<double>(s->native_channel_count);
    f[4] = 0.0; // flags
    file->element_count = 5;
    file->byte_size = 5u * sizeof(double);
    return DVA_STATUS_OK;
}

/// 把 SDK 的 CH_TYPE 映射成 dva kind，并记录是否已识别。
void map_kind(int sdk_type, std::uint32_t *kind, bool *known)
{
    switch (sdk_type)
    {
    case sdk::DW_CH_TYPE_SYNC:
        *kind = DVA_CH_SYNC;
        *known = true;
        return;
    case sdk::DW_CH_TYPE_ASYNC:
        *kind = DVA_CH_ASYNC;
        *known = true;
        return;
    case sdk::DW_CH_TYPE_SV:
        *kind = DVA_CH_SCALAR;
        *known = true;
        return;
    default:
        // 未知值按 ASYNC 保守处理（异步只会多读时间戳，同步会静默用错时间轴），
        // 但 known=false 让它拿不到 rc=10 的接受资格。
        *kind = DVA_CH_ASYNC;
        *known = false;
        return;
    }
}

std::uint32_t op_channels(session *s, dva_value *out, std::uint32_t out_n, char *err,
                          std::uint64_t err_cap, std::uint64_t *err_req)
{
    if (s->st != state::open)
    {
        return diag(err, err_cap, err_req, "io.channels 需要先 io.open");
    }
    dva_value *o = find_output(out, out_n, "channels");
    if (o == nullptr || o->type != DVA_VALUE_BYTES)
    {
        return diag(err, err_cap, err_req, "io.channels 需要 channels 输出（BYTES）");
    }

    api &a = sdk::instance();
    std::lock_guard<std::mutex> g(sdk_mutex());
    a.set_active_reader(s->slot);

    const std::int32_t n = a.get_channel_list_count();
    if (n <= 0)
    {
        // 0 通道是合法状态（§7.6），不是错误
        o->element_count = 0;
        o->byte_size = 0;
        return DVA_STATUS_OK;
    }

    std::vector<DWChannel> list(static_cast<std::size_t>(n));
    if (a.get_channel_list(list.data()) != sdk::DWSTAT_OK)
    {
        return diag(err, err_cap, err_req, "读取通道表失败");
    }

    // 只有第一次调用做枚举；之后复用（幂等，且保证指针稳定）
    if (!s->enumerated)
    {
        s->enumerated = true;
        for (const auto &c : list)
        {
            std::int32_t ch_type = 0;
            std::int32_t len = static_cast<std::int32_t>(sizeof(ch_type));
            if (a.get_channel_props(c.index, sdk::DW_CH_TYPE, &ch_type, &len) != sdk::DWSTAT_OK)
            {
                ch_type = sdk::DW_CH_TYPE_ASYNC; // 查询失败 → 保守
            }

            // kind 只算一次，分类和描述符都用它——算两次就有两个事实源，
            // 将来改一处忘另一处时，"能读但 kind 标错"会静默发生。
            std::uint32_t kind = DVA_CH_SYNC;
            bool kind_known = true;
            map_kind(ch_type, &kind, &kind_known);

            // 本版读不了的通道：不列进 io.channels，但要按五类计数并点名
            // （契约 §10）。不静默隐藏——用户看到"338 通道的列表只有 335 条"
            // 却不知道为什么，比看不到更糟。
            channel_traits traits;
            traits.array_size = c.array_size;
            traits.data_type = c.data_type;
            traits.ch_type = ch_type;
            traits.kind_known = kind_known;
            const unsupported cls = classify(traits);
            if (cls != unsupported::none)
            {
                s->unsup.add(cls, c.index);
                continue;
            }

            auto e = std::make_unique<channel_entry>();
            e->name.assign(c.name, strnlen(c.name, sizeof(c.name)));
            e->unit.assign(c.unit, strnlen(c.unit, sizeof(c.unit)));
            e->sdk_type = ch_type;

            e->kind_known = kind_known;

            const std::int64_t cnt = a.get_scaled_samples_count(c.index);
            const std::uint64_t sample_count =
                    (cnt > 0) ? static_cast<std::uint64_t>(cnt) : 0u;

            dva_channel_desc &d = e->desc;
            d.struct_size = static_cast<std::uint32_t>(sizeof(dva_channel_desc));
            d.kind = kind;
            d.sample_type = DVA_SAMPLE_F64; // SDK 已给 scaled double（§4.8）
            d.flags = DVA_CHANNEL_DESC_NAME_UTF8;
            if (kind == DVA_CH_ASYNC)
            {
                d.flags |= DVA_CHANNEL_DESC_HAS_TIMESTAMPS;
            }
            d.sample_rate = (kind == DVA_CH_SYNC) ? s->file_sample_rate : 0.0;
            d.sample_count = sample_count;
            d.native_index = static_cast<std::uint64_t>(c.index);
            // 指针指向本 entry 的 string —— entry 由 unique_ptr 持有，地址稳定，
            // 所以指针在实例生命周期内有效（契约 §8）
            d.name = e->name.c_str();
            d.unit = e->unit.c_str();

            s->channels.push_back(std::move(e));
        }
    }

    // 诊断在两次调用（BUFFER_TOO_SMALL 与正式那次）都写：调用方可能只看
    // 第二次的 error_buffer。
    if (s->unsup.total() > 0)
    {
        note(err, err_cap, err_req, s->unsup.text());
    }

    const std::size_t need = s->channels.size() * sizeof(dva_channel_desc);
    if (o->data == nullptr || o->byte_capacity < need)
    {
        o->element_count = s->channels.size();
        o->byte_size = need;
        return DVA_STATUS_BUFFER_TOO_SMALL;
    }

    auto *dst = static_cast<dva_channel_desc *>(o->data);
    for (std::size_t i = 0; i < s->channels.size(); ++i)
    {
        dst[i] = s->channels[i]->desc;
    }
    o->element_count = s->channels.size();
    o->byte_size = need;
    return DVA_STATUS_OK;
}

std::uint32_t op_read(session *s, const dva_value *in, std::uint32_t in_n, dva_value *out,
                      std::uint32_t out_n, char *err, std::uint64_t err_cap,
                      std::uint64_t *err_req, const dva_task_ctx *task)
{
    if (s->st != state::open)
    {
        return diag(err, err_cap, err_req, "io.read 需要先 io.open");
    }

    // ---- 第 1 步：校验三个索引参数 ----
    std::uint64_t channel = 0, start = 0, count = 0;
    if (!read_index(find_input(in, in_n, "channel"), &channel))
    {
        return diag(err, err_cap, err_req, "参数 channel 缺失或不是非负整数");
    }
    if (!read_index(find_input(in, in_n, "start"), &start))
    {
        return diag(err, err_cap, err_req, "参数 start 缺失或不是非负整数");
    }
    if (!read_index(find_input(in, in_n, "count"), &count) || count == 0)
    {
        return diag(err, err_cap, err_req, "参数 count 缺失、不是整数或为 0");
    }
    if (channel >= s->channels.size())
    {
        return diag(err, err_cap, err_req, "channel 越界");
    }

    channel_entry &ce = *s->channels[static_cast<std::size_t>(channel)];
    const std::uint64_t total = ce.desc.sample_count;
    if (start >= total)
    {
        return diag(err, err_cap, err_req, "start 越界（>= sample_count）");
    }

    // ---- 第 2 步：count 上限（SDK 的 count 是 int32）----
    if (count > 0x7FFFFFFFull)
    {
        return diag(err, err_cap, err_req,
                    "单次请求超过 SDK 上限（INT32_MAX），请分块（契约 §4.6.1）");
    }

    // ---- 第 3 步：want 是唯一决定"读多少"的地方 ----
    const std::uint64_t want = std::min(count, total - start);
    const bool needs_ts = (ce.desc.flags & DVA_CHANNEL_DESC_HAS_TIMESTAMPS) != 0;

    dva_value *vs = find_output(out, out_n, "samples");
    dva_value *vt = find_output(out, out_n, "timestamps");
    if (vs == nullptr || vs->type != DVA_VALUE_F64 || vs->data == nullptr)
    {
        return diag(err, err_cap, err_req, "缺少 samples 输出（F64）");
    }

    // ---- 第 4 步：容量检查（样本与时间戳**原子失败**）----
    const std::uint64_t need_bytes = want * sizeof(double);
    const bool samples_ok = vs->byte_capacity >= need_bytes;
    const bool ts_ok = !needs_ts
            || (vt != nullptr && vt->type == DVA_VALUE_F64 && vt->data != nullptr
                && vt->byte_capacity >= need_bytes);
    if (!samples_ok || !ts_ok)
    {
        vs->element_count = want;
        vs->byte_size = need_bytes;
        if (vt != nullptr)
        {
            vt->element_count = needs_ts ? want : 0u;
            vt->byte_size = needs_ts ? need_bytes : 0u;
        }
        return DVA_STATUS_BUFFER_TOO_SMALL;
    }

    // ---- 第 5 步：调 SDK ----
    double *samples = static_cast<double *>(vs->data);
    double *ts = needs_ts ? static_cast<double *>(vt->data) : nullptr;

    // 只污染 ts：它是 SDK 按索引算出来的，合法值不可能是 NaN（§4.7.1）。
    // data 不污染——传感器掉线时合法值就是 NaN，污染它会让"缺失"与"未写"无法区分。
    if (ts != nullptr)
    {
        std::fill_n(ts, static_cast<std::size_t>(want), std::numeric_limits<double>::quiet_NaN());
    }

    if (task != nullptr && task->cancelled != nullptr && task->cancelled(task->user) != 0)
    {
        return DVA_STATUS_CANCELLED; // 块间取消
    }

    std::int32_t rc = sdk::DWSTAT_ERROR;
    {
        std::lock_guard<std::mutex> g(sdk_mutex());
        if (sdk::instance().set_active_reader(s->slot) != sdk::DWSTAT_OK)
        {
            return diag(err, err_cap, err_req, "切换 reader 槽位失败");
        }
        rc = sdk::instance().get_scaled_samples(
                static_cast<std::int32_t>(ce.desc.native_index),
                static_cast<std::int64_t>(start), static_cast<std::int32_t>(want), samples, ts);
    }

    // ---- 第 6 步：判定（契约 §4.7.1 的判定表）----
    // 统一原则：时间戳「无法解释」就失败，「可疑」就降级。
    auto fail = [&](const std::string &why) {
        diag(err, err_cap, err_req, why);
        return DVA_STATUS_INTERNAL_ERROR;
    };

    const bool is_async = (ce.desc.kind == DVA_CH_ASYNC);
    std::string why;

    if (rc == sdk::DWSTAT_OK)
    {
        if (is_async && ts != nullptr)
        {
            if (!ts_domain_ok(ts, static_cast<std::size_t>(want), s->duration_s, &why))
            {
                return fail("rc=0 但 " + why);
            }
        }
    }
    else if (rc == sdk::DWSTAT_ERROR_CAN_NOT_SUPPORTED)
    {
        if (!is_async || !ce.kind_known)
        {
            // 只有"已识别的异步通道"才允许套用 rc=10 例外（契约 §5.4.3 前置 2）
            return fail("SDK 返回 rc=10（CAN_NOT_SUPPORTED），但该通道不满足接受条件");
        }
        if (ts == nullptr)
        {
            return fail("rc=10 的异步通道必须带时间戳输出");
        }
        if (!ts_domain_ok(ts, static_cast<std::size_t>(want), s->duration_s, &why))
        {
            return fail(why);
        }
    }
    else
    {
        std::string m;
        switch (rc)
        {
        case sdk::DWSTAT_ERROR_INVALID_INDEX:
            m = "SDK 报告通道索引非法";
            break;
        case sdk::DWSTAT_ERROR_INSUFFICENT_BUFFER:
            m = "SDK 报告缓冲不足";
            break;
        default:
            m = "SDK 返回码 " + std::to_string(rc);
            break;
        }
        diag(err, err_cap, err_req, m);
        return (rc == sdk::DWSTAT_ERROR_INVALID_INDEX) ? DVA_STATUS_INVALID_VALUE
                                                       : DVA_STATUS_INTERNAL_ERROR;
    }

    // data 的 NaN 是合法缺失（只降质量）；Inf 物理上不可能（拒绝）
    for (std::uint64_t i = 0; i < want; ++i)
    {
        if (std::isinf(samples[i]))
        {
            return fail("样本第 " + std::to_string(i) + " 点是 Inf（物理量不应无穷）");
        }
    }

    vs->element_count = want;
    vs->byte_size = need_bytes;
    if (vt != nullptr)
    {
        vt->element_count = needs_ts ? want : 0u;
        vt->byte_size = needs_ts ? need_bytes : 0u;
    }

    // 非单调：可定位，降级不失败
    if (is_async && ts != nullptr)
    {
        const std::size_t bad = ts_first_non_monotonic(ts, static_cast<std::size_t>(want));
        if (bad < static_cast<std::size_t>(want))
        {
            // 诊断里说明，但状态码仍是 OK/PARTIAL
            diag(err, err_cap, err_req,
                 "时间戳第 " + std::to_string(bad) + " 点非严格递增（可定位，已降级）");
        }
    }

    // ---- 返回码：want < count 是 PARTIAL，不是失败 ----
    return (want < count) ? DVA_STATUS_PARTIAL : DVA_STATUS_OK;
}

std::uint32_t op_close(session *s, char *err, std::uint64_t err_cap, std::uint64_t *err_req)
{
    (void)err;
    (void)err_cap;
    if (err_req != nullptr)
    {
        *err_req = 0;
    }
    if (s->st == state::open)
    {
        s->do_close();
    }
    s->st = state::closed;
    return DVA_STATUS_OK; // 幂等
}

// ---------------------------------------------------------------- dispatch

std::uint32_t dispatch(void *instance, const char *op_id, const dva_value *in,
                       std::uint32_t in_n, dva_value *out, std::uint32_t out_n, char *err,
                       std::uint64_t err_cap, std::uint64_t *err_req)
{
    if (err_req != nullptr)
    {
        *err_req = 0;
    }
    if (op_id == nullptr)
    {
        return DVA_STATUS_INVALID_VALUE;
    }
    auto *s = static_cast<session *>(instance);
    if (s == nullptr)
    {
        if (err != nullptr && err_cap > 0)
        {
            std::snprintf(err, static_cast<std::size_t>(err_cap), "instance 为空");
        }
        return DVA_STATUS_INVALID_ARGUMENT;
    }

    const std::string op(op_id);
    if (op == "io.probe")
    {
        return op_probe(in, in_n, out, out_n, err, err_cap, err_req);
    }
    if (op == "io.open")
    {
        return op_open(s, in, in_n, out, out_n, err, err_cap, err_req);
    }
    if (op == "io.channels")
    {
        return op_channels(s, out, out_n, err, err_cap, err_req);
    }
    if (op == "io.close")
    {
        return op_close(s, err, err_cap, err_req);
    }
    if (op == "io.read")
    {
        // 宿主可能走 invoke（不带 task）也可能走 invoke_ex；两条路径都要能读，
        // 否则"插件有 invoke_ex 但宿主没传 task"时会得到 UNSUPPORTED。
        return op_read(s, in, in_n, out, out_n, err, err_cap, err_req, nullptr);
    }
    return DVA_STATUS_UNSUPPORTED;
}

std::uint32_t dispatch_ex(void *instance, const char *op_id, const dva_value *in,
                          std::uint32_t in_n, dva_value *out, std::uint32_t out_n,
                          const dva_task_ctx *task, char *err, std::uint64_t err_cap,
                          std::uint64_t *err_req)
{
    if (op_id != nullptr && std::strcmp(op_id, "io.read") == 0)
    {
        auto *s = static_cast<session *>(instance);
        if (s == nullptr)
        {
            return DVA_STATUS_INVALID_ARGUMENT;
        }
        return op_read(s, in, in_n, out, out_n, err, err_cap, err_req, task);
    }
    return dispatch(instance, op_id, in, in_n, out, out_n, err, err_cap, err_req);
}

std::uint32_t DVA_CALL create_instance(void * /*host_context*/, void **out_instance,
                                       char *err, std::uint64_t err_cap, std::uint64_t *err_req)
{
    if (err_req != nullptr)
    {
        *err_req = 0;
    }
    if (out_instance == nullptr)
    {
        return DVA_STATUS_INVALID_ARGUMENT;
    }
    *out_instance = nullptr;
    auto *s = new (std::nothrow) session();
    if (s == nullptr)
    {
        diag(err, err_cap, err_req, "无法分配会话对象");
        return DVA_STATUS_INTERNAL_ERROR;
    }
    *out_instance = s;
    return DVA_STATUS_OK;
}

std::uint32_t DVA_CALL destroy_instance(void *instance, char *err, std::uint64_t err_cap,
                                        std::uint64_t *err_req)
{
    if (err_req != nullptr)
    {
        *err_req = 0;
    }
    (void)err;
    (void)err_cap;
    delete static_cast<session *>(instance);
    return DVA_STATUS_OK;
}

} // namespace
} // namespace io_dxd
} // namespace dva

extern "C" DVA_ABI_EXPORT std::uint32_t DVA_CALL dva_module_entry(std::uint32_t host_major,
                                                                 std::uint32_t host_minor,
                                                                 dva_module_api *out_api)
{
    if (out_api == nullptr || out_api->struct_size < DVA_ABI_API_V1_0_SIZE)
    {
        return DVA_STATUS_INVALID_ARGUMENT;
    }
    if (host_major != DVA_ABI_MAJOR || !DVA_ABI_HOST_MINOR_ACCEPTED(host_minor))
    {
        return DVA_STATUS_ABI_MISMATCH;
    }

    const std::uint32_t capacity = out_api->struct_size;
    std::memset(out_api, 0, sizeof(dva_module_api));
    out_api->struct_size = (capacity < static_cast<std::uint32_t>(sizeof(dva_module_api)))
            ? capacity
            : static_cast<std::uint32_t>(sizeof(dva_module_api));
    out_api->abi_major = DVA_ABI_MAJOR;
    out_api->abi_minor = DVA_ABI_MINOR;
    out_api->module_id = "io.dxd";
    out_api->module_version = "0.1.0-p3";
    out_api->invoke = &dva::io_dxd::dispatch;
    if (capacity >= DVA_ABI_API_V1_1_SIZE)
    {
        out_api->invoke_ex = &dva::io_dxd::dispatch_ex;
    }
    if (capacity >= DVA_ABI_API_V1_2_SIZE)
    {
        out_api->create_instance = &dva::io_dxd::create_instance;
        out_api->destroy_instance = &dva::io_dxd::destroy_instance;
    }
    return DVA_STATUS_OK;
}
