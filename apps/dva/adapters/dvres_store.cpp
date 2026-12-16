// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `.dvres` 落盘结果库实现（P5-S2-07）。格式说明见头文件。

#include "dvres_store.h"

#include "dva/application/PathText.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

// ## 为什么不用 `<filesystem>`
//
// 麒麟 GCC 9.3 的 `std::filesystem` **实测不需要**额外链 `-lstdc++fs`（2026-10-28
// 在 `kylinv10sp1` 上用 `g++ 9.3.0-10kylin2` 双向验证：带与不带该库都编链通过、
// 结果一致；GCC 9.1 起 filesystem 符号已并入 libstdc++ 本体）。所以这里不用
// `<filesystem>` **不是**因为不能用，而是因为这几个操作只有 30 行（建目录、
// 列后缀、改名、删文件），自己写一遍换来的是"不引入 C++17 里最容易在旧
// libstdc++ 上漂移的那一块"，代价极低。
// `src/bridge/PluginHost.cpp` 与 `src/platform/Log.cpp` 都为此显式避开它。
// 这里跟着避开，而不是"反正 Windows 能过"——只在目标平台炸的依赖是最贵的一种。
//
// 只用 C 标准库的 `rename` / `remove`（两个平台都有、同卷原子）加一个
// 30 行的平台目录扫描。`rename` 的原子性正是 E2 第 ② 步（kill 后重启）的前提。

#ifdef _WIN32
#else
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace dva {
namespace app {

namespace {

// ---------------------------------------------------------------- 平台文件系统
//
// **全部走 `std::filesystem` + `path_from_utf8`**（DEV-025 的剩余项）。
//
// 旧写法是 `_access` / `_mkdir` / `_findfirst` / `std::rename`，它们按 **ACP(GBK)**
// 解释窄字符串，而本工程的窄字符串在 `/utf-8` 下是 UTF-8。后果与归档那次一样：
// 某些中文目录名在 GBK 下非法 → `MultiByteToWideChar` 失败 → CRT `fastfail`
// （0xC0000409），整个进程消失且没有任何日志。
//
// 换成 `fs::path` 之后，Windows 上走的是宽字符 API，编码问题从"每个调用点各自
// 小心"变成"只有一处转换"。

bool path_exists(const std::string &path)
{
    std::error_code ec;
    return std::filesystem::exists(application::path_from_utf8(path), ec);
}

bool make_one_dir(const std::string &path)
{
    std::error_code ec;
    return std::filesystem::create_directory(application::path_from_utf8(path), ec);
}

/// 递归建目录。逐段建，已存在就算成功。
bool ensure_dir(const std::string &dir)
{
    if (dir.empty()) {
        return false;
    }
    if (path_exists(dir)) {
        return true;
    }
    std::string cur;
    for (std::size_t i = 0; i < dir.size(); ++i) {
        const char c = dir[i];
        const bool sep = (c == '/' || c == '\\');
        if (sep && cur.size() > 0 && cur.back() != ':') {
            make_one_dir(cur);
        }
        cur.push_back(c);
    }
    make_one_dir(cur);
    return path_exists(dir);
}

/// 列出目录里以 `suffix` 结尾的普通文件名。
std::vector<std::string> list_with_suffix(const std::string &dir, const std::string &suffix)
{
    std::vector<std::string> hit;
    std::error_code ec;
    std::filesystem::directory_iterator it(application::path_from_utf8(dir), ec);
    if (ec) {
        return hit;
    }
    for (const auto &entry : it) {
        std::error_code fec;
        if (!entry.is_regular_file(fec) || fec) {
            continue;
        }
        const std::string name = application::path_to_utf8(entry.path().filename());
        if (name.size() > suffix.size()
            && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0) {
            hit.push_back(name);
        }
    }
    return hit;
}

bool remove_file(const std::string &path)
{
    std::error_code ec;
    return std::filesystem::remove(application::path_from_utf8(path), ec) && !ec;
}

/// 改名。Windows 的 `rename` 在目标已存在时失败，所以先删目标
/// （这个窗口不影响正确性：目标是一个**旧结果文件**，删掉它之后
/// 要么新文件到位、要么两者都没有，而 `query` 会把"没有"如实报成 not_found）。
bool rename_file(const std::string &from, const std::string &to)
{
    std::error_code ec;
    std::filesystem::rename(application::path_from_utf8(from),
                            application::path_from_utf8(to), ec);
    if (!ec) {
        return true;
    }
    remove_file(to);
    std::error_code ec2;
    std::filesystem::rename(application::path_from_utf8(from),
                            application::path_from_utf8(to), ec2);
    return !ec2;
}

} // namespace

namespace {

// ---------------------------------------------------------------- CRC32
//
// 自己实现而不是引 zlib：`apps` 层不引入新依赖（工程基线 DVA-EBS-001 只列了
// spdlog 与 nlohmann），而 CRC32 是 30 行、有标准校验值的确定性算法。
// 校验值在测试里对着 "123456789" → 0xCBF43926 钉住，不自证。

struct Crc32Table {
    std::uint32_t v[256];
    Crc32Table()
    {
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            v[i] = c;
        }
    }
};

const Crc32Table &crc_table()
{
    static const Crc32Table t;
    return t;
}

std::uint32_t crc32_of(const std::uint8_t *data, std::size_t n)
{
    const Crc32Table &t = crc_table();
    std::uint32_t c = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < n; ++i) {
        c = t.v[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

// ---------------------------------------------------------------- 字段 id

enum FieldId : std::uint32_t {
    kFResultId = 1,
    kFTaskId = 2,
    kFRequestId = 3,
    kFTestRunId = 4,
    kFChannelId = 5,
    kFBatchIndex = 6,
    kFBatchTotal = 7,
    kFInputSource = 8,
    kFInputFingerprint = 9,
    kFOpId = 10,
    kFOpVersion = 11,
    kFEngineId = 12,
    kFEngineVersion = 13,
    kFAppVersion = 14,
    kFPlatform = 15,
    kFArch = 16,
    kFQuality = 17,
    kFQualityNote = 18,
    kFPersistence = 19,
    kFTerminalState = 20,
    kFTerminalReason = 21,
    kFElapsedMs = 22,
    kFPlanPeak = 23,
    kFRssPeak = 24,
    kFStartedMs = 25,
    kFFinishedMs = 26,
    kFOutputs = 27,
    kFInputRanges = 28,
    kFDiagnostics = 29,
};

enum TypeCode : std::uint32_t {
    kTU32 = 1,
    kTU64 = 2,
    kTI64 = 3,
    kTStr = 4,
    kTBlob = 5,
};

constexpr std::uint8_t kMagic[8] = {'D', 'V', 'R', 'E', 'S', 0, 0, 0};
constexpr std::uint32_t kVersion = 1;

// ---------------------------------------------------------------- 写缓冲

class Writer {
public:
    void u8(std::uint8_t v) { buf_.push_back(v); }
    void u32(std::uint32_t v)
    {
        for (int i = 0; i < 4; ++i) {
            buf_.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu));
        }
    }
    void u64(std::uint64_t v)
    {
        for (int i = 0; i < 8; ++i) {
            buf_.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu));
        }
    }
    void i64(std::int64_t v) { u64(static_cast<std::uint64_t>(v)); }
    void f64(double v)
    {
        std::uint64_t bits = 0;
        std::memcpy(&bits, &v, sizeof(bits));
        u64(bits);
    }
    void str(const std::string &s)
    {
        u32(static_cast<std::uint32_t>(s.size()));
        buf_.insert(buf_.end(), s.begin(), s.end());
    }
    void blob(const std::vector<std::uint8_t> &b)
    {
        u32(static_cast<std::uint32_t>(b.size()));
        buf_.insert(buf_.end(), b.begin(), b.end());
    }
    void raw(const void *p, std::size_t n)
    {
        const std::uint8_t *c = static_cast<const std::uint8_t *>(p);
        buf_.insert(buf_.end(), c, c + n);
    }

    std::vector<std::uint8_t> &bytes() { return buf_; }
    const std::vector<std::uint8_t> &bytes() const { return buf_; }

private:
    std::vector<std::uint8_t> buf_;
};

// ---------------------------------------------------------------- 读游标

class Reader {
public:
    Reader(const std::uint8_t *p, std::size_t n) : p_(p), n_(n) {}

    bool ok() const { return ok_; }
    std::size_t remaining() const { return ok_ ? (n_ - off_) : 0; }

    std::uint8_t u8()
    {
        if (!need(1)) {
            return 0;
        }
        return p_[off_++];
    }
    std::uint32_t u32()
    {
        if (!need(4)) {
            return 0;
        }
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            v |= static_cast<std::uint32_t>(p_[off_ + i]) << (8 * i);
        }
        off_ += 4;
        return v;
    }
    std::uint64_t u64()
    {
        if (!need(8)) {
            return 0;
        }
        std::uint64_t v = 0;
        for (int i = 0; i < 8; ++i) {
            v |= static_cast<std::uint64_t>(p_[off_ + i]) << (8 * i);
        }
        off_ += 8;
        return v;
    }
    std::int64_t i64() { return static_cast<std::int64_t>(u64()); }
    double f64()
    {
        const std::uint64_t bits = u64();
        double v = 0.0;
        std::memcpy(&v, &bits, sizeof(v));
        return v;
    }
    std::string str()
    {
        const std::uint32_t len = u32();
        if (!need(len)) {
            return {};
        }
        std::string s(reinterpret_cast<const char *>(p_ + off_), len);
        off_ += len;
        return s;
    }

    /// 跳过 `n` 字节。**必须真的推进游标**——第一版只做了边界检查就返回，
    /// 于是"跳过 magic 8 字节"之后读到的还是 magic，版本号变成
    /// `0x45525644`（"DVRE" 的小端值），报出来是 `bad_version:1163023940`。
    /// 这类 bug 的症状是"每个字段都读错但没人崩"，所以它值得一句注释。
    bool skip(std::size_t n)
    {
        if (!need(n)) {
            return false;
        }
        off_ += n;
        return true;
    }

private:
    bool need(std::size_t n)
    {
        if (!ok_) {
            return false;
        }
        if (n_ - off_ < n) {
            ok_ = false;
            return false;
        }
        return true;
    }

    const std::uint8_t *p_ = nullptr;
    std::size_t n_ = 0;
    std::size_t off_ = 0;
    bool ok_ = true;
};

// ---------------------------------------------------------------- 复合值编码

void write_outputs(Writer &w, const std::vector<application::OutputDesc> &outputs)
{
    w.u32(static_cast<std::uint32_t>(outputs.size()));
    for (const application::OutputDesc &o : outputs) {
        w.str(o.output_id);
        w.u32(static_cast<std::uint32_t>(o.dims.size()));
        for (std::uint64_t d : o.dims) {
            w.u64(d);
        }
        w.str(o.unit);
        w.u32(static_cast<std::uint32_t>(o.axis.kind));
        if (o.axis.kind == domain::AxisSpec::Kind::uniform_time) {
            w.f64(o.axis.uniform.sample_rate_hz);
        }
        w.u8(o.quality.has_value() ? 1 : 0);
        if (o.quality.has_value()) {
            w.u32(static_cast<std::uint32_t>(*o.quality));
        }
        w.u32(static_cast<std::uint32_t>(o.dim_labels.size()));
        for (const std::string &s : o.dim_labels) {
            w.str(s);
        }
        w.u64(static_cast<std::uint64_t>(o.data.size()));
        for (double v : o.data) {
            w.f64(v);
        }
    }
}

bool read_outputs(Reader &r, std::vector<application::OutputDesc> *out)
{
    const std::uint32_t n = r.u32();
    out->clear();
    out->reserve(n);
    for (std::uint32_t i = 0; i < n && r.ok(); ++i) {
        application::OutputDesc o;
        o.output_id = r.str();
        const std::uint32_t nd = r.u32();
        o.dims.reserve(nd);
        for (std::uint32_t k = 0; k < nd && r.ok(); ++k) {
            o.dims.push_back(r.u64());
        }
        o.unit = r.str();
        o.axis.kind = static_cast<domain::AxisSpec::Kind>(r.u32());
        if (o.axis.kind == domain::AxisSpec::Kind::uniform_time) {
            o.axis.uniform.sample_rate_hz = r.f64();
        }
        if (r.u8() != 0) {
            o.quality = static_cast<application::QualityLevel>(r.u32());
        }
        const std::uint32_t nl = r.u32();
        o.dim_labels.reserve(nl);
        for (std::uint32_t k = 0; k < nl && r.ok(); ++k) {
            o.dim_labels.push_back(r.str());
        }
        const std::uint64_t ndata = r.u64();
        // 防御：声明长度超过剩余字节数时不要 reserve（否则一个坏文件就能让
        // 进程申请 TB 级内存——这是"校验通过但内容是错的"之外的另一类坑）。
        if (!r.ok() || ndata * sizeof(double) > r.remaining()) {
            return false;
        }
        o.data.resize(static_cast<std::size_t>(ndata));
        for (std::uint64_t k = 0; k < ndata && r.ok(); ++k) {
            o.data[static_cast<std::size_t>(k)] = r.f64();
        }
        out->push_back(std::move(o));
    }
    return r.ok();
}

void write_ranges(Writer &w, const std::vector<application::InputRange> &ranges)
{
    w.u32(static_cast<std::uint32_t>(ranges.size()));
    for (const application::InputRange &r : ranges) {
        w.u64(r.start);
        w.u64(r.count);
        w.u64(r.requested_span);
        w.u64(r.original_count);
        w.u64(r.analysed_count);
        w.u32(static_cast<std::uint32_t>(r.policy));
        w.u64(r.cap_samples);
        w.str(r.policy_source);
        w.str(r.decision);
    }
}

bool read_ranges(Reader &r, std::vector<application::InputRange> *out)
{
    const std::uint32_t n = r.u32();
    out->clear();
    out->reserve(n);
    for (std::uint32_t i = 0; i < n && r.ok(); ++i) {
        application::InputRange v;
        v.start = r.u64();
        v.count = r.u64();
        v.requested_span = r.u64();
        v.original_count = r.u64();
        v.analysed_count = r.u64();
        v.policy = static_cast<application::InputPolicy>(r.u32());
        v.cap_samples = r.u64();
        v.policy_source = r.str();
        v.decision = r.str();
        out->push_back(std::move(v));
    }
    return r.ok();
}

void write_diagnostics(Writer &w, const std::vector<application::Diagnostic> &diags)
{
    w.u32(static_cast<std::uint32_t>(diags.size()));
    for (const application::Diagnostic &d : diags) {
        w.str(d.code);
        w.str(d.message);
        w.u8(d.truncated ? 1 : 0);
        w.u8(d.missing ? 1 : 0);
    }
}

bool read_diagnostics(Reader &r, std::vector<application::Diagnostic> *out)
{
    const std::uint32_t n = r.u32();
    out->clear();
    out->reserve(n);
    for (std::uint32_t i = 0; i < n && r.ok(); ++i) {
        application::Diagnostic d;
        d.code = r.str();
        d.message = r.str();
        d.truncated = (r.u8() != 0);
        d.missing = (r.u8() != 0);
        out->push_back(std::move(d));
    }
    return r.ok();
}

// ---------------------------------------------------------------- 字段表

struct FieldEntry {
    std::uint32_t id = 0;
    std::uint32_t type = 0;
    std::uint64_t length = 0;
};

void put_u32_field(Writer &payload, std::vector<FieldEntry> &table, std::uint32_t id,
                   std::uint32_t v)
{
    table.push_back(FieldEntry{id, kTU32, 4});
    payload.u32(v);
}

void put_u64_field(Writer &payload, std::vector<FieldEntry> &table, std::uint32_t id,
                   std::uint64_t v)
{
    table.push_back(FieldEntry{id, kTU64, 8});
    payload.u64(v);
}

void put_i64_field(Writer &payload, std::vector<FieldEntry> &table, std::uint32_t id,
                   std::int64_t v)
{
    table.push_back(FieldEntry{id, kTI64, 8});
    payload.i64(v);
}

void put_str_field(Writer &payload, std::vector<FieldEntry> &table, std::uint32_t id,
                   const std::string &v)
{
    Writer tmp;
    tmp.str(v);
    table.push_back(FieldEntry{id, kTStr, tmp.bytes().size()});
    payload.raw(tmp.bytes().data(), tmp.bytes().size());
}

template <typename Fn>
void put_blob_field(Writer &payload, std::vector<FieldEntry> &table, std::uint32_t id, Fn fn)
{
    Writer tmp;
    fn(tmp);
    table.push_back(FieldEntry{id, kTBlob, tmp.bytes().size()});
    payload.raw(tmp.bytes().data(), tmp.bytes().size());
}

bool write_all(const std::string &path, const std::vector<std::uint8_t> &bytes)
{
    std::ofstream f(application::path_from_utf8(path), std::ios::binary | std::ios::trunc);
    if (!f) {
        return false;
    }
    if (!bytes.empty()) {
        f.write(reinterpret_cast<const char *>(bytes.data()),
                static_cast<std::streamsize>(bytes.size()));
    }
    f.flush();
    return f.good();
}

bool read_all(const std::string &path, std::vector<std::uint8_t> *bytes, std::string *err)
{
    std::ifstream f(application::path_from_utf8(path), std::ios::binary);
    if (!f) {
        *err = std::string(dvres_code::kNotFound) + ":" + path;
        return false;
    }
    f.seekg(0, std::ios::end);
    const std::streamoff n = f.tellg();
    if (n < 0) {
        *err = std::string(dvres_code::kIoError) + ":tellg";
        return false;
    }
    f.seekg(0, std::ios::beg);
    bytes->resize(static_cast<std::size_t>(n));
    if (n > 0) {
        f.read(reinterpret_cast<char *>(bytes->data()), n);
    }
    if (!f.good() && !f.eof()) {
        *err = std::string(dvres_code::kIoError) + ":read";
        return false;
    }
    return true;
}

} // namespace

// ---------------------------------------------------------------- 写

DvresResultStore::DvresResultStore(std::string directory) : dir_(std::move(directory)) {}

std::string DvresResultStore::path_of(application::ResultId id) const
{
    return dir_ + "/" + std::to_string(id) + ".dvres";
}

bool DvresResultStore::commit(const application::AnalysisResult &result, std::string *err,
                              application::ResultId *canonical)
{
    // `ResultId == 0` 恒表示"没有结果"。允许写它会造出一个能被 `query(0)`
    // 查到的幽灵结果——而"0 表示没有"这条约定在 `TerminalCandidate` 里
    // 已经是判据（成功终态必须带非零 id）。
    if (result.result_id == 0) {
        *err = std::string(dvres_code::kInvalidId);
        return false;
    }

    Writer payload;
    std::vector<FieldEntry> table;

    put_u64_field(payload, table, kFResultId, result.result_id);
    put_u64_field(payload, table, kFTaskId, result.task_id);
    put_u64_field(payload, table, kFRequestId, result.request_id);
    put_u64_field(payload, table, kFTestRunId, result.test_run_id);
    put_u64_field(payload, table, kFChannelId, result.channel_id);
    put_u32_field(payload, table, kFBatchIndex, result.batch_index);
    put_u32_field(payload, table, kFBatchTotal, result.batch_total);
    put_str_field(payload, table, kFInputSource, result.input_source);
    put_str_field(payload, table, kFInputFingerprint, result.input_fingerprint);
    put_str_field(payload, table, kFOpId, result.op_id);
    put_str_field(payload, table, kFOpVersion, result.op_version);
    put_str_field(payload, table, kFEngineId, result.engine_id);
    put_str_field(payload, table, kFEngineVersion, result.engine_version);
    put_str_field(payload, table, kFAppVersion, result.app_version);
    put_str_field(payload, table, kFPlatform, result.platform);
    put_str_field(payload, table, kFArch, result.arch);
    put_u32_field(payload, table, kFQuality, static_cast<std::uint32_t>(result.quality));
    put_str_field(payload, table, kFQualityNote, result.quality_note);
    put_u32_field(payload, table, kFPersistence,
                  static_cast<std::uint32_t>(application::PersistenceState::kCommitted));
    put_u32_field(payload, table, kFTerminalState,
                  static_cast<std::uint32_t>(result.terminal_state));
    put_str_field(payload, table, kFTerminalReason, result.terminal_reason);
    put_u64_field(payload, table, kFElapsedMs, result.elapsed_ms);
    put_u64_field(payload, table, kFPlanPeak, result.plan_peak_bytes);
    put_u64_field(payload, table, kFRssPeak, result.rss_peak_bytes);
    put_i64_field(payload, table, kFStartedMs, result.started_unix_ms);
    put_i64_field(payload, table, kFFinishedMs, result.finished_unix_ms);
    put_blob_field(payload, table, kFOutputs,
                   [&](Writer &w) { write_outputs(w, result.outputs); });
    put_blob_field(payload, table, kFInputRanges,
                   [&](Writer &w) { write_ranges(w, result.input_ranges); });
    put_blob_field(payload, table, kFDiagnostics,
                   [&](Writer &w) { write_diagnostics(w, result.diagnostics); });

    // 头 + 字段表 + 载荷
    Writer file;
    file.raw(kMagic, sizeof(kMagic));
    file.u32(kVersion);
    file.u32(static_cast<std::uint32_t>(table.size()));
    for (const FieldEntry &e : table) {
        file.u32(e.id);
        file.u32(e.type);
        file.u64(e.length);
    }
    file.raw(payload.bytes().data(), payload.bytes().size());
    // CRC 覆盖到载荷结束（不含 CRC 自身）
    const std::uint32_t crc = crc32_of(file.bytes().data(), file.bytes().size());
    file.u32(crc);

    std::lock_guard<std::mutex> lock(mu_);

    if (!ensure_dir(dir_)) {
        *err = std::string(dvres_code::kIoError) + ":mkdir:" + dir_;
        return false;
    }

    const std::string final_path = path_of(result.result_id);
    const std::string tmp_path = final_path + ".tmp";
    if (!write_all(tmp_path, file.bytes())) {
        *err = std::string(dvres_code::kIoError) + ":write:" + tmp_path;
        return false;
    }
    // 先写临时文件再改名：kill -9 落在中途时，目标文件要么是完整旧版、要么是完整新版。
    if (!rename_file(tmp_path, final_path)) {
        remove_file(tmp_path);
        *err = std::string(dvres_code::kIoError) + ":rename";
        return false;
    }
    *err = dvres_code::kOk;
    // 文件存储没有内容键仲裁：id 就是文件名，不会出现"复用别人 id"的情况。
    if (canonical != nullptr) {
        *canonical = result.result_id;
    }
    return true;
}

std::optional<application::ResultId> DvresResultStore::find_by_cache_key(std::string_view)
{
    // 文件存储没有索引。**如实不命中**（= 不缓存），不做目录扫描：
    // 扫一遍要读每个文件的头，代价比重新算还高，而且没有权威性（可能有多份）。
    return std::nullopt;
}

// ---------------------------------------------------------------- 读

bool DvresResultStore::read_file(const std::string &path, application::AnalysisResult *out,
                                 std::string *err)
{
    std::vector<std::uint8_t> bytes;
    if (!read_all(path, &bytes, err)) {
        return false;
    }
    // 最小长度：magic(8) + version(4) + count(4) + crc(4)
    if (bytes.size() < 20) {
        *err = std::string(dvres_code::kTruncated) + ":" + std::to_string(bytes.size());
        return false;
    }
    if (std::memcmp(bytes.data(), kMagic, sizeof(kMagic)) != 0) {
        *err = dvres_code::kBadMagic;
        return false;
    }

    // CRC 先校验：内容是错的就没必要再解析（也避免"半解析出半个结果"）。
    const std::size_t body = bytes.size() - 4;
    Reader tail(bytes.data() + body, 4);
    const std::uint32_t expect_crc = tail.u32();
    const std::uint32_t actual_crc = crc32_of(bytes.data(), body);
    if (expect_crc != actual_crc) {
        *err = std::string(dvres_code::kCrcMismatch) + ":" + std::to_string(expect_crc) + "!="
               + std::to_string(actual_crc);
        return false;
    }

    Reader r(bytes.data(), body);
    r.skip(sizeof(kMagic));
    const std::uint32_t version = r.u32();
    if (version != kVersion) {
        *err = std::string(dvres_code::kBadVersion) + ":" + std::to_string(version);
        return false;
    }
    const std::uint32_t count = r.u32();
    // 字段表自身不能超出文件（防御一个荒谬的 count）
    if (static_cast<std::size_t>(count) * 12 > r.remaining()) {
        *err = std::string(dvres_code::kTruncated) + ":field_table";
        return false;
    }

    std::vector<FieldEntry> table;
    table.reserve(count);
    for (std::uint32_t i = 0; i < count && r.ok(); ++i) {
        FieldEntry e;
        e.id = r.u32();
        e.type = r.u32();
        e.length = r.u64();
        table.push_back(e);
    }
    if (!r.ok()) {
        *err = std::string(dvres_code::kTruncated) + ":field_table";
        return false;
    }

    application::AnalysisResult res;
    bool seen_result_id = false;
    bool seen_task_id = false;
    bool seen_op_id = false;
    bool seen_outputs = false;

    for (const FieldEntry &e : table) {
        if (e.length > r.remaining()) {
            *err = std::string(dvres_code::kTruncated) + ":field_" + std::to_string(e.id);
            return false;
        }
        Reader f(bytes.data() + (body - r.remaining()), static_cast<std::size_t>(e.length));
        switch (e.id) {
        case kFResultId:
            res.result_id = f.u64();
            seen_result_id = true;
            break;
        case kFTaskId:
            res.task_id = f.u64();
            seen_task_id = true;
            break;
        case kFRequestId:
            res.request_id = f.u64();
            break;
        case kFTestRunId:
            res.test_run_id = f.u64();
            break;
        case kFChannelId:
            res.channel_id = f.u64();
            break;
        case kFBatchIndex:
            res.batch_index = f.u32();
            break;
        case kFBatchTotal:
            res.batch_total = f.u32();
            break;
        case kFInputSource:
            res.input_source = f.str();
            break;
        case kFInputFingerprint:
            res.input_fingerprint = f.str();
            break;
        case kFOpId:
            res.op_id = f.str();
            seen_op_id = true;
            break;
        case kFOpVersion:
            res.op_version = f.str();
            break;
        case kFEngineId:
            res.engine_id = f.str();
            break;
        case kFEngineVersion:
            res.engine_version = f.str();
            break;
        case kFAppVersion:
            res.app_version = f.str();
            break;
        case kFPlatform:
            res.platform = f.str();
            break;
        case kFArch:
            res.arch = f.str();
            break;
        case kFQuality:
            res.quality = static_cast<application::QualityLevel>(f.u32());
            break;
        case kFQualityNote:
            res.quality_note = f.str();
            break;
        case kFPersistence:
            res.persistence = static_cast<application::PersistenceState>(f.u32());
            break;
        case kFTerminalState:
            res.terminal_state = static_cast<application::TaskState>(f.u32());
            break;
        case kFTerminalReason:
            res.terminal_reason = f.str();
            break;
        case kFElapsedMs:
            res.elapsed_ms = f.u64();
            break;
        case kFPlanPeak:
            res.plan_peak_bytes = f.u64();
            break;
        case kFRssPeak:
            res.rss_peak_bytes = f.u64();
            break;
        case kFStartedMs:
            res.started_unix_ms = f.i64();
            break;
        case kFFinishedMs:
            res.finished_unix_ms = f.i64();
            break;
        case kFOutputs:
            if (!read_outputs(f, &res.outputs)) {
                *err = std::string(dvres_code::kTruncated) + ":outputs";
                return false;
            }
            seen_outputs = true;
            break;
        case kFInputRanges:
            if (!read_ranges(f, &res.input_ranges)) {
                *err = std::string(dvres_code::kTruncated) + ":ranges";
                return false;
            }
            break;
        case kFDiagnostics:
            if (!read_diagnostics(f, &res.diagnostics)) {
                *err = std::string(dvres_code::kTruncated) + ":diagnostics";
                return false;
            }
            break;
        default:
            // 不认识的字段：跳过（向前兼容靠**结构**，不靠纪律）
            break;
        }
        if (!r.skip(static_cast<std::size_t>(e.length))) {
            *err = std::string(dvres_code::kTruncated) + ":skip_" + std::to_string(e.id);
            return false;
        }
    }

    // 必需字段缺席 → 不是"默认值凑合"，是文件不完整。
    // 少一个必需字段却读出一份"看起来正常"的结果，比直接失败危险得多。
    if (!seen_result_id || !seen_task_id || !seen_op_id || !seen_outputs) {
        *err = std::string(dvres_code::kIncompleteFile) + ":missing_required";
        return false;
    }

    *out = std::move(res);
    *err = dvres_code::kOk;
    return true;
}

std::shared_ptr<const application::AnalysisResult> DvresResultStore::acquire(
        application::ResultId id)
{
    // 文件存储没有可共享的对象，只能读一次再交出去——**这不是零拷贝**，
    // 但它是"句柄比 erase 活得长"的必要条件：句柄一旦发出，文件删了也还有效。
    auto result = std::make_shared<application::AnalysisResult>();
    std::string err;
    if (!read_file(path_of(id), result.get(), &err)) {
        return nullptr;
    }
    return result;
}

bool DvresResultStore::query(application::ResultId id, application::AnalysisResult *out)
{
    std::string err;
    std::lock_guard<std::mutex> lock(mu_);
    return read_file(path_of(id), out, &err);
}

bool DvresResultStore::erase(application::ResultId id, std::string *err)
{
    std::lock_guard<std::mutex> lock(mu_);
    const std::string path = path_of(id);
    if (!path_exists(path)) {
        *err = dvres_code::kNotFound;
        return false;
    }
    if (!remove_file(path)) {
        *err = std::string(dvres_code::kIoError) + ":remove";
        return false;
    }
    *err = dvres_code::kOk;
    return true;
}

std::size_t DvresResultStore::size() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return list_with_suffix(dir_, ".dvres").size();
}

} // namespace app
} // namespace dva
