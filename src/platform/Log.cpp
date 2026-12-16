// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
#include "dva/platform/Log.h"

#include "dva/json/Json.h"

#include <spdlog/async.h>
#include <spdlog/sinks/dist_sink.h>
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(DVA_OS_WINDOWS)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <cerrno>
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <sys/types.h>
#  include <unistd.h>
#endif

namespace dva {
namespace log {
namespace {

// ---------------------------------------------------------------- 计数器
// submitted 在调用方线程自增，written 在 sink 线程自增。
// 差值就是"进了队列但从未落盘"的条数——这正是丢弃数，不需要 spdlog 提供内部钩子。
std::atomic<std::uint64_t> g_seq{ 0 };
std::atomic<std::uint64_t> g_submitted{ 0 };
std::atomic<std::uint64_t> g_accepted{ 0 };
std::atomic<std::uint64_t> g_written{ 0 };
std::atomic<std::uint64_t> g_filtered{ 0 };
std::atomic<std::uint64_t> g_write_failed{ 0 };
std::atomic<std::uint64_t> g_last_sink_error{ 0 };
std::atomic<std::uint64_t> g_last_dropped{ 0 };
std::atomic<std::uint64_t> g_internal_errors{ 0 };

// ---------------------------------------------------------------- 配置与状态
std::mutex g_mutex;
std::shared_ptr<spdlog::logger> g_logger;
// crash-tail 环形缓冲（§8.1）：复用 spdlog 的 ringbuffer_sink，与文件 sink 并列。
class CrashTailSink;
std::shared_ptr<CrashTailSink> g_ring;
std::atomic<CrashTailSink *> g_ring_raw{ nullptr };
std::string g_log_path;
std::string g_session_dir;
bool g_initialized = false;
bool g_log_enabled = true; // 运行时 log channel 开关（§4.3）
bool g_diag_enabled = true;
level g_default_level = level::info;

struct category_override
{
    const char *name;
    level lv;
};
constexpr std::size_t kMaxCategories = 16;
category_override g_categories[kMaxCategories] = {};
std::size_t g_category_count = 0;

// 会话级上下文：thread_local，因为 task/module/op 随操作变。
thread_local context t_context;

const char *const kSensitiveKeys[] = {
    "password", "passwd",     "pwd",  "secret", "token",       "apikey",
    "api_key",  "credential", "auth", "cookie", "private_key",
};
constexpr std::size_t kSensitiveKeyCount = sizeof(kSensitiveKeys) / sizeof(kSensitiveKeys[0]);

const char *const kSensitivePlaceholder = "***";

// ---------------------------------------------------------------- 工具
bool equals_ignore_case(const char *a, const char *b) noexcept
{
    if (a == nullptr || b == nullptr) {
        return false;
    }
    while (*a != '\0' && *b != '\0') {
        const unsigned char ca = static_cast<unsigned char>(*a);
        const unsigned char cb = static_cast<unsigned char>(*b);
        const unsigned char la =
                static_cast<unsigned char>((ca >= 'A' && ca <= 'Z') ? ca + 32 : ca);
        const unsigned char lb =
                static_cast<unsigned char>((cb >= 'A' && cb <= 'Z') ? cb + 32 : cb);
        if (la != lb) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

// 逐段建目录（logs 与 logs/<session>）。不用 <filesystem>：
// 只为两次建目录引入 C++17 里最易在旧 libstdc++ 上漂移的一块不划算
// （麒麟 GCC 9.3 实测**不需要** -lstdc++fs，所以这是取舍而非限制）。
bool ensure_directory(const std::string &path)
{
    if (path.empty()) {
        return false;
    }
    std::string partial;
    std::size_t index = 0;
    while (index < path.size()) {
        const std::size_t slash = path.find_first_of("/\\", index);
        const std::size_t end = (slash == std::string::npos) ? path.size() : slash;
        partial.append(path, index, end - index);
        if (!partial.empty()) {
#if defined(DVA_OS_WINDOWS)
            // 盘符本身（"C:"）不是目录：`CreateDirectoryA("C:")` 失败且
            // `GetLastError()` 不是 ALREADY_EXISTS（是 ACCESS_DENIED），于是
            // **绝对路径的 log_dir 一律建不出来**——而 `log.log_dir` 是用户
            // 可配的（设置页允许写绝对路径），失败表现是"日志一条都没有"。
            const bool is_drive = partial.size() == 2 && partial[1] == ':' && partial[0] != '\\'
                    && partial[0] != '/';
            const BOOL ok = is_drive ? TRUE : ::CreateDirectoryA(partial.c_str(), nullptr);
            const bool exists =
                    (ok != FALSE || is_drive) || (::GetLastError() == ERROR_ALREADY_EXISTS);
#else
            const int rc = ::mkdir(partial.c_str(), 0755);
            const bool exists = (rc == 0) || (errno == EEXIST);
#endif
            if (!exists) {
                return false;
            }
        }
        if (slash == std::string::npos) {
            break;
        }
        partial.push_back(path[slash]);
        index = slash + 1;
    }
    return true;
}

void append_iso8601(std::string &out)
{
    const auto now = std::chrono::system_clock::now();
    const auto seconds = std::chrono::time_point_cast<std::chrono::seconds>(now);
    const auto millis =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - seconds).count();
    const std::time_t tt = std::chrono::system_clock::to_time_t(seconds);
    std::tm tm_utc{};
#if defined(DVA_OS_WINDOWS)
    gmtime_s(&tm_utc, &tt);
#else
    gmtime_r(&tt, &tm_utc);
#endif
    char buffer[64] = {};
    std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02dT%02d:%02d:%02d.%03lldZ",
                  tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday, tm_utc.tm_hour,
                  tm_utc.tm_min, tm_utc.tm_sec, static_cast<long long>(millis));
    out.append(buffer);
}

// 只有**绝对路径**才需要压成 basename：用户名、机器名、盘符只出现在那里。
// 判定保守一点：`X://`、`\\`、`/` 开头。普通文本里的反斜杠（例如日志文案
// "back://// newline"）不是路径，压它会篡改消息——第一版就是这么错的，
// 把一条转义测试的 msg 切成了两半。
bool looks_like_absolute_path(const char *begin, const char *end) noexcept
{
    const std::ptrdiff_t length = end - begin;
    if (length < 3) {
        return false;
    }
    if (begin[0] == '/' || begin[0] == '\\') {
        return true;
    }
    const char first = begin[0];
    const bool drive = ((first >= 'A' && first <= 'Z') || (first >= 'a' && first <= 'z'));
    return drive && begin[1] == ':' && (begin[2] == '\\' || begin[2] == '/');
}

const char *basename_of(const char *text) noexcept
{
    if (text == nullptr) {
        return "";
    }
    const char *base = text;
    for (const char *p = text; *p != '\0'; ++p) {
        if (*p == '/' || *p == '\\') {
            base = p + 1;
        }
    }
    return base;
}

// 逐空白 token 脱敏：命中绝对路径的 token 换成 basename，其余原样保留。
std::string scrub_tokens(const char *text)
{
    if (text == nullptr) {
        return std::string();
    }
    std::string out;
    const char *p = text;
    while (*p != '\0') {
        const bool space = (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r');
        if (space) {
            out.push_back(*p);
            ++p;
            continue;
        }
        const char *start = p;
        while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
            ++p;
        }
        if (looks_like_absolute_path(start, p)) {
            const char *base = basename_of(start);
            out.append(base, static_cast<std::size_t>(p - (start + (base - start))));
        } else {
            out.append(start, static_cast<std::size_t>(p - start));
        }
    }
    return out;
}

// 自定义 sink：在真正落盘前计数。包装而不是继承 spdlog 的 sink 实现，
// 是为了不改动任何第三方代码。
class counting_file_sink final : public spdlog::sinks::base_sink<std::mutex>
{
public:
    explicit counting_file_sink(std::shared_ptr<spdlog::sinks::sink> inner)
        : inner_(std::move(inner))
    {
    }

protected:
    void sink_it_(const spdlog::details::log_msg &msg) override
    {
        // sink 侧失败（磁盘满、句柄失效）不应抛到 sink 线程外层——spdlog 的
        // base_sink 会在 err_handler_ 里吞掉，但我们要**计数可见**（§5.4）。
        inner_->log(msg);
        g_written.fetch_add(1, std::memory_order_relaxed);
    }
    void flush_() override { inner_->flush(); }

private:
    std::shared_ptr<spdlog::sinks::sink> inner_;
};

// 崩溃尾部专用预分配 ring。spdlog ringbuffer_sink_mt 的 last_formatted() 会取 mutex
// 并分配 vector/string，不能在 SEH/signal handler 中调用。此 sink 在正常 worker
// 线程格式化；固定槽位用 atomic byte + 发布序号，崩溃读取不获取锁、不分配内存。
class CrashTailSink final : public spdlog::sinks::base_sink<std::mutex>
{
public:
    static constexpr std::size_t kMaxCapacity = 10000;
    static constexpr std::size_t kMaxLine = 4096;

    struct Slot
    {
        std::atomic<std::uint64_t> sequence{ 0 };
        std::atomic<std::uint32_t> length{ 0 };
        std::array<std::atomic<unsigned char>, kMaxLine> bytes{};
    };

    explicit CrashTailSink(std::size_t capacity)
        : capacity_((std::min)(capacity, kMaxCapacity)), slots_(new Slot[capacity_])
    {
        for (std::size_t i = 0; i < capacity_; ++i) {
            for (auto &byte : slots_[i].bytes)
                byte.store(0, std::memory_order_relaxed);
        }
    }

    std::size_t capacity() const noexcept { return capacity_; }
    std::uint64_t latest() const noexcept { return next_.load(std::memory_order_acquire); }

    bool copy_slot(std::uint64_t seq, char *out, std::size_t capacity,
                   std::size_t *length) const noexcept
    {
        if (seq == 0 || out == nullptr || length == nullptr)
            return false;
        const Slot &slot = slots_[(seq - 1) % capacity_];
        if (slot.sequence.load(std::memory_order_acquire) != seq)
            return false;
        const std::uint32_t n = slot.length.load(std::memory_order_relaxed);
        if (n > capacity)
            return false;
        for (std::uint32_t i = 0; i < n; ++i) {
            out[i] = static_cast<char>(slot.bytes[i].load(std::memory_order_relaxed));
        }
        if (slot.sequence.load(std::memory_order_acquire) != seq)
            return false;
        *length = n;
        return true;
    }

protected:
    void sink_it_(const spdlog::details::log_msg &msg) override
    {
        spdlog::memory_buf_t formatted;
        this->formatter_->format(msg, formatted);
        const std::uint64_t seq = next_.fetch_add(1, std::memory_order_relaxed) + 1;
        Slot &slot = slots_[(seq - 1) % capacity_];
        slot.sequence.store(0, std::memory_order_release);
        // 超长 JSON 行不能截断后伪装成有效记录；该槽标记为空并跳过导出。
        if (formatted.size() > kMaxLine) {
            slot.length.store(0, std::memory_order_relaxed);
            slot.sequence.store(seq, std::memory_order_release);
            return;
        }
        const std::size_t n = formatted.size();
        for (std::size_t i = 0; i < n; ++i) {
            slot.bytes[i].store(static_cast<unsigned char>(formatted[i]),
                                std::memory_order_relaxed);
        }
        slot.length.store(static_cast<std::uint32_t>(n), std::memory_order_relaxed);
        slot.sequence.store(seq, std::memory_order_release);
    }
    void flush_() override { }

private:
    std::size_t capacity_;
    std::unique_ptr<Slot[]> slots_;
    std::atomic<std::uint64_t> next_{ 0 };
};

static_assert(std::atomic<unsigned char>::is_always_lock_free,
              "CrashTailSink byte atomics must be lock-free in crash context");
static_assert(std::atomic<std::uint64_t>::is_always_lock_free,
              "CrashTailSink sequence atomics must be lock-free in crash context");
static_assert(std::atomic<CrashTailSink *>::is_always_lock_free,
              "CrashTailSink pointer atomics must be lock-free in crash context");

spdlog::level::level_enum to_spdlog(level lv) noexcept
{
    switch (lv) {
    case level::trace:
        return spdlog::level::trace;
    case level::debug:
        return spdlog::level::debug;
    case level::info:
        return spdlog::level::info;
    case level::warn:
        return spdlog::level::warn;
    case level::error:
        return spdlog::level::err;
    case level::critical:
        return spdlog::level::critical;
    }
    return spdlog::level::info;
}

std::string session_directory_name()
{
    const auto now = std::chrono::system_clock::now();
    const std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm_utc{};
#if defined(DVA_OS_WINDOWS)
    gmtime_s(&tm_utc, &tt);
#else
    gmtime_r(&tt, &tm_utc);
#endif
#if defined(DVA_OS_WINDOWS)
    const unsigned long pid = static_cast<unsigned long>(::GetCurrentProcessId());
#else
    const unsigned long pid = static_cast<unsigned long>(::getpid());
#endif
    char buffer[64] = {};
    std::snprintf(buffer, sizeof(buffer), "%04d%02d%02d-%02d%02d%02d-%lu", tm_utc.tm_year + 1900,
                  tm_utc.tm_mon + 1, tm_utc.tm_mday, tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec,
                  pid);
    return std::string(buffer);
}

// 合并两份 context：next 中非空的字段覆盖 previous，空字段保留 previous。
// 用于 ContextScope（§4.2）。字符串仍是借用指针，不做拷贝。
context merge_scope(const context &previous, const context &next) noexcept
{
    context out = previous;
    const auto take = [](const char *candidate, const char *keep) {
        return (candidate != nullptr && candidate[0] != '\0') ? candidate : keep;
    };
    out.proc = take(next.proc, previous.proc);
    out.session = take(next.session, previous.session);
    out.task = take(next.task, previous.task);
    out.module = take(next.module, previous.module);
    out.op = take(next.op, previous.op);
    out.run_id = take(next.run_id, previous.run_id);
    out.span_id = take(next.span_id, previous.span_id);
    return out;
}

// channel 推导（§3.2 冻结）：cat=="diag" → diag，其余 → log。
channel channel_of_category(const char *cat) noexcept
{
    return (cat != nullptr && equals_ignore_case(cat, "diag")) ? channel::diag : channel::log;
}

} // namespace

// ---------------------------------------------------------------- 公开接口
const char *level_name(level lv) noexcept
{
    switch (lv) {
    case level::trace:
        return "trace";
    case level::debug:
        return "debug";
    case level::info:
        return "info";
    case level::warn:
        return "warn";
    case level::error:
        return "error";
    case level::critical:
        return "critical";
    }
    return "info";
}

const char *channel_name(channel ch) noexcept
{
    return (ch == channel::diag) ? "diag" : "log";
}

void set_context(const context &ctx) noexcept
{
    t_context = ctx;
}

context current_context() noexcept
{
    return t_context;
}

ContextScope::ContextScope(const context &next) noexcept : previous_(t_context)
{
    t_context = merge_scope(previous_, next);
}

ContextScope::~ContextScope() noexcept
{
    t_context = previous_;
}

// key / value 同为 const char*，理论上可调换。防呆同样靠测试：
// log_smoke 断言了 key 落在 "key" 位、value 落在值位，调换即刻红。
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
kv kv_text(const char *key, const char *value) noexcept
{
    kv out;
    out.key = (key != nullptr) ? key : "";
    out.value_kind = kv::kind::text;
    out.text = (value != nullptr) ? value : "";
    return out;
}

kv kv_int(const char *key, std::int64_t value) noexcept
{
    kv out;
    out.key = (key != nullptr) ? key : "";
    out.value_kind = kv::kind::integer;
    out.integer = value;
    return out;
}

kv kv_real(const char *key, double value) noexcept
{
    kv out;
    out.key = (key != nullptr) ? key : "";
    out.value_kind = kv::kind::real;
    out.real = value;
    return out;
}

// 不分配内存的包含匹配（大小写不敏感）：这个函数在每条日志的每个 kv 上都会跑，
// 而且它自己是 noexcept 的——为它分配 std::string 等于把 bad_alloc 变成 terminate。
bool contains_ci(const char *haystack, const char *needle) noexcept
{
    if (haystack == nullptr || needle == nullptr) {
        return false;
    }
    const std::size_t needle_len = std::strlen(needle);
    if (needle_len == 0) {
        return false;
    }
    for (const char *p = haystack; *p != '\0'; ++p) {
        std::size_t i = 0;
        while (i < needle_len && p[i] != '\0') {
            const unsigned char a = static_cast<unsigned char>(p[i]);
            const unsigned char b = static_cast<unsigned char>(needle[i]);
            const unsigned char la =
                    static_cast<unsigned char>((a >= 'A' && a <= 'Z') ? a + 32 : a);
            const unsigned char lb =
                    static_cast<unsigned char>((b >= 'A' && b <= 'Z') ? b + 32 : b);
            if (la != lb) {
                break;
            }
            ++i;
        }
        if (i == needle_len) {
            return true;
        }
    }
    return false;
}

bool is_sensitive_key(const char *key) noexcept
{
    if (key == nullptr) {
        return false;
    }
    for (std::size_t i = 0; i < kSensitiveKeyCount; ++i) {
        if (contains_ci(key, kSensitiveKeys[i])) {
            return true;
        }
    }
    return false;
}

const char *scrub_path(const char *text) noexcept
{
    return basename_of(text);
}

// 参数顺序（cat / event / msg）是文档化的约定，调用点读起来也自然；
// 换成结构体能让 clang-tidy 闭嘴，但每个调用点都要多写三行。
// 防呆靠测试：log_smoke 断言了三个参数分别落在哪个字段，顺序一换测试就红。
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
void write(level lv, const char *cat, const char *event, const char *msg, const kv *kvs,
           std::size_t kv_count) noexcept
{
    write_channel(channel_of_category(cat), lv, cat, event, msg, kvs, kv_count);
}

void write_channel(channel ch, level lv, const char *cat, const char *event, const char *msg,
                   const kv *kvs, std::size_t kv_count) noexcept
try {
    // 热路径（§5.2 预算 p99 ≤ 2 µs）：**一次**加锁读完所有需要的状态，
    // 锁外不再查询级别。之前是"取 logger 一次锁 + category_level() 再锁一次"，
    // 两次互斥在热路径上直接吃掉几百纳秒（2026-11-05 审计实测 p99 2.6–3.1 µs）。
    std::shared_ptr<spdlog::logger> logger;
    level effective = level::info;
    {
        std::lock_guard<std::mutex> guard(g_mutex);
        if (!g_initialized || !g_logger) {
            return; // 未初始化：不落盘，也不崩溃
        }
        // 运行时开关：关闭的 channel 计入 filtered，不进队列。
        if (ch == channel::diag) {
            if (!g_diag_enabled) {
                g_filtered.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        } else if (!g_log_enabled) {
            g_filtered.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        // 分类覆盖 > 默认（§6.1）；同一把锁里算完，避免第二次进出。
        effective = g_default_level;
        if (cat != nullptr && cat[0] != '\0') {
            for (std::size_t i = 0; i < g_category_count; ++i) {
                if (equals_ignore_case(g_categories[i].name, cat)) {
                    effective = g_categories[i].lv;
                    break;
                }
            }
        }
        logger = g_logger;
    }

    if (static_cast<int>(lv) < static_cast<int>(effective)) {
        // 被级别过滤：计入 filtered（§5.3），不算丢弃。不进序列化。
        g_filtered.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    // 用 `dva::json::Writer` 而不是手写拼接（宪法 C-25：禁手写转义）。
    std::string line;
    {
        json::Writer writer(line);
        writer.begin_object();
        writer.key("schema_version");
        writer.value(static_cast<long long>(kSchemaVersion));
        writer.key("ts");
        {
            std::string stamp;
            append_iso8601(stamp);
            writer.value(stamp);
        }
        writer.key("lvl");
        writer.value(level_name(lv));
        writer.key("channel");
        writer.value(channel_name(ch));
        writer.key("cat");
        writer.value(cat != nullptr ? cat : "");
        writer.key("proc");
        writer.value(t_context.proc != nullptr ? t_context.proc : "");
        writer.key("pid");
#if defined(DVA_OS_WINDOWS)
        writer.value(static_cast<long long>(::GetCurrentProcessId()));
#else
        writer.value(static_cast<long long>(::getpid()));
#endif
        writer.key("tid");
        // `tid` 只是"这一行出自哪个线程"的稳定标记，取哈希就够了，不要求可解释。
        //
        // 写法由 clang-tidy 决定：`hash` 返回 `size_t`（Linux LP64 上是 unsigned long），
        // 而 `Writer` 只收 `long long`。`static_cast<long long>(uint64_t)` 在 64 位平台
        // 上**同宽**，bugprone-misplaced-widening-cast 会判成"要么无效、要么丢精度"
        // （2026-11-05 连挂两轮就挂在这）。所以先显式收窄到 32 位、再真加宽到
        // long long：32 位足以区分线程，且这一次转换是货真价实的 widening。
        const std::uint32_t tid_marker = static_cast<std::uint32_t>(
                std::hash<std::thread::id>{}(std::this_thread::get_id()));
        writer.value(static_cast<long long>(tid_marker));
        writer.key("seq");
        // `g_seq` 是 `std::atomic<std::uint64_t>`，`fetch_add` 返回 uint64_t。
        // 直接 `static_cast<long long>(uint64_t + 1)` 在 64 位平台上是**同宽**转换，
        // bugprone-misplaced-widening-cast 与 tid 那处一样会判"无效或丢精度"
        // ——2026-11-05 的 CI 就是红在这一行（我先前一直盯着 tid，看错了）。
        // seq 语义上远小于 2^63，先按位与钳到有符号正区间再转，转换不再可疑。
        const std::uint64_t seq_value = g_seq.fetch_add(1, std::memory_order_relaxed) + 1;
        writer.value(static_cast<long long>(seq_value & 0x7fffffffffffffffULL));
        writer.key("session");
        writer.value(t_context.session != nullptr ? t_context.session : "");
        writer.key("task");
        writer.value(t_context.task != nullptr ? t_context.task : "");
        writer.key("module");
        writer.value(t_context.module != nullptr ? t_context.module : "");
        writer.key("op");
        writer.value(t_context.op != nullptr ? t_context.op : "");
        // 可选关联字段：非空才写（§3.1）。
        if (t_context.run_id != nullptr && t_context.run_id[0] != '\0') {
            writer.key("run_id");
            writer.value(t_context.run_id);
        }
        if (t_context.span_id != nullptr && t_context.span_id[0] != '\0') {
            writer.key("span_id");
            writer.value(t_context.span_id);
        }
        writer.key("event");
        writer.value(event != nullptr ? event : "");
        writer.key("msg");
        writer.value(scrub_tokens(msg != nullptr ? msg : ""));

        if (kvs != nullptr && kv_count > 0) {
            writer.key("kv");
            writer.begin_object();
            for (std::size_t i = 0; i < kv_count; ++i) {
                writer.key(kvs[i].key != nullptr ? kvs[i].key : "");
                switch (kvs[i].value_kind) {
                case kv::kind::text:
                    writer.value(is_sensitive_key(kvs[i].key)
                                         ? std::string(kSensitivePlaceholder)
                                         : scrub_tokens(kvs[i].text != nullptr ? kvs[i].text : ""));
                    break;
                case kv::kind::integer:
                    writer.value(static_cast<long long>(kvs[i].integer));
                    break;
                case kv::kind::real:
                    writer.value(kvs[i].real);
                    break;
                }
            }
            writer.end_object();
        }
        writer.end_object();
    }

    // 计数点放在级别过滤**之后**：被过滤的消息从未入队，不算丢弃。
    // submitted 保持旧语义（进入提交路径），accepted 表示"真的进了队列"。
    g_submitted.fetch_add(1, std::memory_order_relaxed);
    g_accepted.fetch_add(1, std::memory_order_relaxed);

    logger->log(to_spdlog(lv), "{}", line);
    if (lv == level::critical) {
        logger->flush(); // §3.6：critical 立即 flush
    }
} catch (...) {
    // 函数级 try：上面整段体（含 std::string 构造）都可能抛 bad_alloc，
    // 而 write() 是 noexcept——不接住就是 std::terminate。
    // 接住但不沉默：计数让"日志子系统在坏"变得可观测。
    g_internal_errors.fetch_add(1, std::memory_order_relaxed);
}

void set_default_level(level lv) noexcept
{
    std::lock_guard<std::mutex> guard(g_mutex);
    g_default_level = lv;
}

void set_category_level(const char *cat, level lv) noexcept
{
    if (cat == nullptr || cat[0] == '\0') {
        return;
    }
    std::lock_guard<std::mutex> guard(g_mutex);
    for (std::size_t i = 0; i < g_category_count; ++i) {
        if (equals_ignore_case(g_categories[i].name, cat)) {
            g_categories[i].lv = lv;
            return;
        }
    }
    if (g_category_count < kMaxCategories) {
        g_categories[g_category_count].name = cat; // 指向调用方的静态字符串
        g_categories[g_category_count].lv = lv;
        ++g_category_count;
    }
}

level category_level(const char *cat) noexcept
{
    if (cat != nullptr && cat[0] != '\0') {
        std::lock_guard<std::mutex> guard(g_mutex);
        for (std::size_t i = 0; i < g_category_count; ++i) {
            if (equals_ignore_case(g_categories[i].name, cat)) {
                return g_categories[i].lv;
            }
        }
        return g_default_level;
    }
    std::lock_guard<std::mutex> guard(g_mutex);
    return g_default_level;
}

std::uint64_t submitted_count() noexcept
{
    return g_submitted.load(std::memory_order_relaxed);
}

std::uint64_t accepted_count() noexcept
{
    return g_accepted.load(std::memory_order_relaxed);
}

std::uint64_t written_count() noexcept
{
    return g_written.load(std::memory_order_relaxed);
}

std::uint64_t filtered_count() noexcept
{
    return g_filtered.load(std::memory_order_relaxed);
}

std::uint64_t write_failed_count() noexcept
{
    return g_write_failed.load(std::memory_order_relaxed);
}

std::uint64_t last_sink_error_code() noexcept
{
    return g_last_sink_error.load(std::memory_order_relaxed);
}

// pending 只是近似：调用线程计数 +1、sink 线程 +1 时无法原子对齐。
// 用 accepted - written 近似，负值钳到 0。
std::uint64_t pending_count() noexcept
{
    const std::uint64_t accepted = g_accepted.load(std::memory_order_relaxed);
    const std::uint64_t written = g_written.load(std::memory_order_relaxed);
    return accepted > written ? accepted - written : 0;
}

// 丢弃数 = 已提交 - 已落盘。两个计数都在**排空之后**采样才准：
// 运行中采样会把"还在队列里"误判成"已丢弃"（第一版实测：正常写入也报 dropped=1）。
// 权威值在 shutdown() 里给出（那里会先排空），运行中调用只能当近似值看（§5.3）。
std::uint64_t dropped_count() noexcept
{
    const std::uint64_t submitted = g_submitted.load(std::memory_order_relaxed);
    const std::uint64_t written = g_written.load(std::memory_order_relaxed);
    if (submitted > written) {
        return submitted - written;
    }
    return g_last_dropped.load(std::memory_order_relaxed);
}

void reset_counters() noexcept
try {
    g_submitted.store(0, std::memory_order_relaxed);
    g_accepted.store(0, std::memory_order_relaxed);
    g_written.store(0, std::memory_order_relaxed);
    g_filtered.store(0, std::memory_order_relaxed);
    g_write_failed.store(0, std::memory_order_relaxed);
    g_last_sink_error.store(0, std::memory_order_relaxed);
    g_last_dropped.store(0, std::memory_order_relaxed);
    g_internal_errors.store(0, std::memory_order_relaxed);
} catch (...) {
    g_internal_errors.fetch_add(1, std::memory_order_relaxed);
}

// 内部失败计数：被 try/catch 接住的异常都记在这里。
// 空 catch 会把"日志子系统坏了"藏起来，而这个项目的立场是"静默的失败比失败更糟"。
std::uint64_t internal_error_count() noexcept
{
    return g_internal_errors.load(std::memory_order_relaxed);
}

bool init(const config &cfg) noexcept
{
    std::lock_guard<std::mutex> guard(g_mutex);
    if (g_initialized) {
        return true;
    }
    try {
        const std::string session = session_directory_name();
        const std::string directory = std::string(cfg.log_dir) + "/" + session;
        if (!ensure_directory(cfg.log_dir) || !ensure_directory(directory)) {
            return false;
        }
        const std::string file = directory + "/dva.log";
        g_log_path = file;
        g_session_dir = directory;

        auto inner = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
                file, cfg.max_file_bytes, cfg.max_files);
        // 默认 pattern 会在每行前加 "[时间] [logger名] [级别] "，那一行就不再是
        // "以 { 开头、以 } 结尾"的 JSON 对象了。
        // 注意要设在**内层 sink** 上：我们包装它，但 inner_->log(msg) 仍会用
        // inner 自己的 formatter；设在 logger 上对 async_logger 无效
        // （前端的 sinks_ 是空的，真正干活的 sink 在 worker 侧）。
        inner->set_pattern("%v");
        auto counting = std::make_shared<counting_file_sink>(inner);

        // crash-tail 环形缓冲（§8.1）：**不复用** spdlog 的 ringbuffer_sink——
        // 它的 last_formatted() 会取 mutex 并分配 vector（ADR-LOG-001 证据），
        // 崩溃路径不能用。这里用固定槽 lock-free 的 CrashTailSink。
        // 容量为 0 时不装。ring 的内容是**已序列化的行**，崩溃路径只需把它
        // 拷到预打开句柄，不做 JSON。
        std::vector<spdlog::sink_ptr> sinks;
        if (cfg.crash_ring_capacity > 0) {
            g_ring = std::make_shared<CrashTailSink>(cfg.crash_ring_capacity);
            g_ring_raw.store(g_ring.get(), std::memory_order_release);
            sinks.push_back(g_ring); // 先记 crash tail，文件 sink 失败也不丢上下文
        } else {
            g_ring.reset();
            g_ring_raw.store(nullptr, std::memory_order_release);
        }
        sinks.push_back(counting);
        auto dist = std::make_shared<spdlog::sinks::dist_sink_mt>(sinks);
        dist->set_pattern("%v");

        if (cfg.async) {
            // spdlog 1.17 的 init_thread_pool 只有 (队列大小, 线程数)；
            // 溢出策略是**每个 logger** 的属性，在 async_logger 构造时给。
            spdlog::init_thread_pool(cfg.queue_capacity, 1);
            g_logger = std::make_shared<spdlog::async_logger>(
                    "dva", std::move(dist), spdlog::thread_pool(),
                    spdlog::async_overflow_policy::overrun_oldest);
        } else {
            g_logger = std::make_shared<spdlog::logger>("dva", std::move(dist));
        }
        g_logger->set_error_handler([](const std::string &) {
            g_write_failed.fetch_add(1, std::memory_order_relaxed);
            g_last_sink_error.store(static_cast<std::uint64_t>(errno), std::memory_order_relaxed);
        });
        g_logger->set_level(spdlog::level::trace); // 级别过滤在 facade 做，sink 全收
        g_logger->flush_on(spdlog::level::warn);
        spdlog::register_logger(g_logger);
        g_seq.store(0, std::memory_order_relaxed);
        g_log_enabled = cfg.enabled;
        g_diag_enabled = cfg.diag_enabled;
        g_default_level = cfg.default_level;
        g_initialized = true;
        return true;
    } catch (...) {
        g_internal_errors.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
}

bool init(const char *log_dir) noexcept
{
    config cfg;
    cfg.log_dir = (log_dir != nullptr) ? log_dir : "logs";
    return init(cfg);
}

void shutdown() noexcept
{
    std::shared_ptr<spdlog::logger> logger;
    {
        std::lock_guard<std::mutex> guard(g_mutex);
        if (!g_initialized) {
            return;
        }
        logger = g_logger; // 先不置 false：汇总行要走 write() 的同一套 schema
    }

    // 等待队列"静止"（settled）。两条出口：
    //   a) written 追平 submitted —— 队列排空且无丢弃（常见路径）；
    //   b) written 停止增长超过 250ms —— 队列已空且**发生过丢弃**：被丢的
    //      消息永远不会写盘，written 注定追不上 submitted，此时
    //      submitted - written 恰好就是真实丢弃数。
    // 不能只等"written 超过进入 shutdown 前的值"（第三版实测：第一条消息
    // 落盘就满足，哨兵还挂在队列里，正常写入也被报成 dropped=1）；也不能只等
    // "追平"（有丢弃时永远等不到，突发场景空等 30s）。250ms 无增长在
    // worker 存活的前提下足以断定队列已空。
    const auto settled = [&]() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        std::uint64_t last_written = g_written.load(std::memory_order_relaxed);
        int stall_ms = 0;
        while (true) {
            const std::uint64_t written = g_written.load(std::memory_order_relaxed);
            const std::uint64_t submitted = g_submitted.load(std::memory_order_relaxed);
            if (written >= submitted) {
                return true;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                return false; // worker 卡死或有并发写入者：dropped 不可信
            }
            if (written == last_written) {
                ++stall_ms;
                if (stall_ms >= 250) {
                    return false; // 静止：发生过丢弃，数字是准的
                }
            } else {
                stall_ms = 0;
                last_written = written;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };

    // 第一步：排空异步队列。async_logger::flush() 只是**入队**一条 flush 消息，
    // 不等待落盘；不排空就采样丢弃数，"还在队列里"会被误判成"已丢弃"
    //（第一版实测：只写两条也报 dropped=1）。做法是发一条哨兵再等静止——
    // 静止时，先于哨兵的消息一定都已落盘或被丢弃。
    write(level::info, "platform", "log.drain", "关闭前排空异步队列");
    const bool drained = settled();

    // 第二步：汇总一条 warn：dropped=N。静默丢日志比丢日志更糟（§3.6）。
    // 用 write() 而不是手拼字符串：手拼的那行缺 ts/pid/…，会破坏"一行一事件"的
    // 统一 schema（第一版就是这么错的，schema 校验测试立刻抓到）。
    const std::uint64_t submitted = g_submitted.load(std::memory_order_relaxed);
    const std::uint64_t written = g_written.load(std::memory_order_relaxed);
    const std::uint64_t dropped_estimate = (submitted > written) ? (submitted - written) : 0;
    // 只有 drain 证明队列静止后 dropped 才可信；超时/静止不代表队列一定空。
    // 用 -1 明确表示 unknown，避免把"仍在队列的消息"冒充丢弃。
    const std::int64_t dropped = drained ? static_cast<std::int64_t>(dropped_estimate) : -1;
    g_last_dropped.store(drained ? dropped_estimate : 0, std::memory_order_relaxed);
    kv fields[2] = { kv_int("dropped", dropped), kv_int("drain_timeout", drained ? 0 : 1) };
    const std::uint64_t submitted_before_summary = g_submitted.load(std::memory_order_relaxed);
    write(level::warn, "platform", "log.shutdown", "队列丢弃汇总", fields, 2);

    // 第三步：等汇总行自己落盘，再关 spdlog。否则 spdlog::shutdown() 与
    // worker 竞速——汇总行偶尔还没被处理就随注册表一起被丢弃，于是
    // submitted 比 written 永远多 1，之后任何人采样 dropped 都会看到假阳性
    //（platform.log 偶发失败的另一个来源，2026-10-23 实测定位）。
    // 汇总行被级别过滤时不会入队，此时没有可等的，直接跳过。
    if (g_submitted.load(std::memory_order_relaxed) > submitted_before_summary) {
        settled();
    }

    {
        std::lock_guard<std::mutex> guard(g_mutex);
        g_initialized = false;
        // 保留 g_ring：崩溃/退出后仍可导出 crash-tail（§8.1）。下次 init 会重建。
    }
    try {
        logger->flush();
        // async_logger::flush() 只是**入队**一条 flush 消息，不等待落盘；
        // 不排空就返回，调用方立刻读文件会读到空文件（测试第一次就栽在这）。
        // spdlog::shutdown() 会 drop_all 并重置线程池，worker 排空队列后才 join。
        spdlog::shutdown();
    } catch (...) {
        g_internal_errors.fetch_add(1, std::memory_order_relaxed);
    }
}

bool is_initialized() noexcept
{
    std::lock_guard<std::mutex> guard(g_mutex);
    return g_initialized;
}

const char *current_log_path() noexcept
{
    // 未初始化时返回空串而不是 nullptr：调用方直接 printf 也不会炸。
    return g_log_path.c_str();
}

const char *current_session_dir() noexcept
{
    return g_session_dir.c_str();
}

bool apply_runtime_config(const config &cfg, const char **unsupported) noexcept
try {
    if (unsupported != nullptr) {
        *unsupported = nullptr;
    }
    std::lock_guard<std::mutex> guard(g_mutex);
    if (!g_initialized) {
        if (unsupported != nullptr) {
            *unsupported = "日志尚未初始化";
        }
        return false;
    }
    // 结构性项不可热切换：log_dir / 队列容量 / 文件大小 / 文件数 / async。
    // 这里只应用开关与级别；调用方对结构性项需重启。
    g_log_enabled = cfg.enabled;
    g_diag_enabled = cfg.diag_enabled;
    g_default_level = cfg.default_level;
    return true;
} catch (...) {
    g_internal_errors.fetch_add(1, std::memory_order_relaxed);
    if (unsupported != nullptr) {
        *unsupported = "应用配置时发生内部错误";
    }
    return false;
}

unsigned long dump_crash_tail_to_fd(intptr_t fd) noexcept
{
    if (fd < 0)
        return 0;
    CrashTailSink *ring = g_ring_raw.load(std::memory_order_acquire);
    if (ring == nullptr)
        return 0;

    // async-signal-safe（见头文件契约）：栈上定长缓冲 + 无锁固定槽 + 对预打开
    // 句柄的 write；不取锁、不分配、不格式化。Windows SEH filter 与 POSIX
    // signal handler 都会调到这里，加任何锁/分配到这条路径上都是缺陷。
    char scratch[CrashTailSink::kMaxLine];
    const std::uint64_t latest = ring->latest();
    const std::uint64_t capacity = static_cast<std::uint64_t>(ring->capacity());
    const std::uint64_t first = latest > capacity ? latest - capacity + 1 : 1;
    unsigned long total = 0;

#if defined(DVA_OS_WINDOWS)
    const HANDLE handle = reinterpret_cast<HANDLE>(fd);
    const auto write_all = [&handle](const char *data, std::size_t size) noexcept {
        std::size_t offset = 0;
        while (offset < size) {
            DWORD n = 0;
            const DWORD request = static_cast<DWORD>(size - offset);
            if (!::WriteFile(handle, data + offset, request, &n, nullptr) || n == 0)
                break;
            offset += n;
        }
        return offset;
    };
#else
    const auto write_all = [&fd](const char *data, std::size_t size) noexcept {
        std::size_t offset = 0;
        while (offset < size) {
            const ssize_t n = ::write(static_cast<int>(fd), data + offset, size - offset);
            if (n > 0) {
                offset += static_cast<std::size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR)
                continue;
            break;
        }
        return offset;
    };
#endif

    for (std::uint64_t seq = first; seq <= latest; ++seq) {
        std::size_t length = 0;
        if (!ring->copy_slot(seq, scratch, sizeof(scratch), &length) || length == 0)
            continue;
        const std::size_t row_bytes = write_all(scratch, length);
        total += static_cast<unsigned long>(row_bytes);
        if (row_bytes != length)
            break; // 不追加换行，避免把半行伪装成完整 JSONL
        const std::size_t newline_bytes = write_all("\n", 1);
        total += static_cast<unsigned long>(newline_bytes);
        if (newline_bytes != 1)
            break;
    }
    return total;
}

std::size_t write_crash_tail(const char *dir) noexcept
try {
    if (dir == nullptr || dir[0] == '\0' || !ensure_directory(dir))
        return 0;
    CrashTailSink *ring = g_ring_raw.load(std::memory_order_acquire);
    if (ring == nullptr)
        return 0;
    const std::string path = std::string(dir) + "/crash-tail.jsonl";
#if defined(DVA_OS_WINDOWS)
    HANDLE file = ::CreateFileA(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return 0;
    const auto write_all = [&file](const char *data, std::size_t size) noexcept {
        std::size_t offset = 0;
        while (offset < size) {
            DWORD n = 0;
            const DWORD request = static_cast<DWORD>(size - offset);
            if (!::WriteFile(file, data + offset, request, &n, nullptr) || n == 0)
                break;
            offset += static_cast<std::size_t>(n);
        }
        return offset;
    };
#else
    const int file = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (file < 0)
        return 0;
    const auto write_all = [&file](const char *data, std::size_t size) noexcept {
        std::size_t offset = 0;
        while (offset < size) {
            const ssize_t n = ::write(file, data + offset, size - offset);
            if (n > 0) {
                offset += static_cast<std::size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR)
                continue;
            break;
        }
        return offset;
    };
#endif
    char scratch[CrashTailSink::kMaxLine];
    const std::uint64_t latest = ring->latest();
    const std::uint64_t capacity = static_cast<std::uint64_t>(ring->capacity());
    const std::uint64_t first = latest > capacity ? latest - capacity + 1 : 1;
    std::size_t written = 0;
    for (std::uint64_t seq = first; seq <= latest; ++seq) {
        std::size_t length = 0;
        if (!ring->copy_slot(seq, scratch, sizeof(scratch), &length) || length == 0)
            continue;
        if (write_all(scratch, length) != length || write_all("\n", 1) != 1)
            break;
        ++written;
    }
#if defined(DVA_OS_WINDOWS)
    ::CloseHandle(file);
#else
    ::close(file);
#endif
    return written;
} catch (...) {
    g_internal_errors.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

} // namespace log
} // namespace dva
