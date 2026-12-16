// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
#pragma once

// dva::log —— 全项目唯一的日志入口。
//
// 业务代码只 include 这个头。**任何模块都不许直接 include spdlog**：
// 版本、sink、队列策略、schema 全部收在 src/platform/Log.cpp 一个文件里，
// 否则"换日志库"或"改 schema"会变成全仓库改动。
//
// 设计依据：dva/docs/architecture/engineering-baseline.md §3（分级 / 分类 /
// JSONL schema / 保留与容量 / 隐私三条硬规则）。
//
// 三条硬规则在这里有对应实现：
//   1. `event` 用点分稳定标识（op.start / plugin.load …），人读 msg，Agent 读 event；
//   2. 不写试验数据值——只写统计量与形状（由调用方保证，facade 不替你做判断）；
//   3. 路径只写 basename：msg 与 kv 文本在写入前统一过 scrub_path()，
//      用户名、机器名、盘符不落盘。

#include <cstdint>
#include <cstddef>

namespace dva {
namespace log {

/// 日志记录 schema 版本（§3.1 冻结）。每行必写。
constexpr int kSchemaVersion = 2;

enum class level : std::uint8_t {
    trace = 0,
    debug = 1,
    info = 2,
    warn = 3,
    error = 4,
    critical = 5,
};

const char *level_name(level lv) noexcept;

/// 通道（§3.2 冻结）：普通运行日志 / 诊断日志。审计不由本模块实现。
/// 由写入入口推导：`cat == "diag"` → diag，其余 → log。
enum class channel : std::uint8_t {
    log = 0,
    diag = 1,
};
const char *channel_name(channel ch) noexcept;

// ---------------------------------------------------------------- 上下文
// 进程/会话级字段。放在 thread_local 里是因为 task/module/op 随操作变化，
// 而让每次 write() 都带一遍这五个参数，调用点会变得没人愿意写日志。
//
// **借用契约（L-D09 冻结）**：五个字段都是 `const char*` 借用，不拷贝。
// 传给 set_context() 的字符串必须活到下一次 set_context() 为止：
//   * 禁止传临时对象（`std::string(...).c_str()`、函数返回的临时串）——
//     那是悬空指针，ASan 会抓，生产上是随机乱码；
//   * 需要动态 ID 时，调用方自己持有稳定存储（成员 / static / 局部变量先声明）；
//   * 见 tests/log_smoke.cpp 的悬空回归用例。
struct context
{
    const char *proc = "host"; // host / mcr-worker / watchdog
    const char *session = ""; // yyyyMMdd-HHmmss-pid
    const char *task = ""; // t-0007
    const char *module = ""; // engine.m2c
    const char *op = ""; // spectrum.bode
    const char *run_id = ""; // 运行关联 ID（可选，§3.1）
    const char *span_id = ""; // span 唯一 ID（可选，§9.2）
};

void set_context(const context &ctx) noexcept;
context current_context() noexcept;

// ---------------------------------------------------------------- 作用域上下文
// 进入时合并 next 覆盖当前 context，析构时恢复进入前的 context（§4.2 冻结）。
//   * 必须在**同一线程**构造与析构（thread_local context）；
//   * 不接管字符串所有权：next 与恢复用的旧值都必须比 scope 活得久；
//   * **不要**把 ContextScope 声明在它引用的 std::string 之前（那是悬空）。
//   * 热路径不要高频构造：每次构造/析构都是 merge + set_context（拷贝指针）。
class ContextScope
{
public:
    explicit ContextScope(const context &next) noexcept;
    ~ContextScope() noexcept;
    ContextScope(const ContextScope &) = delete;
    ContextScope &operator=(const ContextScope &) = delete;

private:
    context previous_;
};

// ---------------------------------------------------------------- 键值
// 类型化而不是全塞成字符串：JSONL 里的 n_in 要是数字，Agent 才能直接聚合。
// 全部塞成字符串等于把解析成本转嫁给每一个消费者。
struct kv
{
    enum class kind : std::uint8_t { text, integer, real };
    const char *key = "";
    kind value_kind = kind::text;
    const char *text = "";
    std::int64_t integer = 0;
    double real = 0.0;
};

kv kv_text(const char *key, const char *value) noexcept;
kv kv_int(const char *key, std::int64_t value) noexcept;
kv kv_real(const char *key, double value) noexcept;

// 命中敏感键（password / token / secret / credential …）的文本值，写入前替换为 "***"。
// 键名本身仍然落盘——排查时需要知道"这里有个密码字段"。
bool is_sensitive_key(const char *key) noexcept;

// 把绝对路径压成 basename：`D:\客户\某型号\试验12.dxd` → `试验12.dxd`。
// 返回的指针可能指向入参内部，也可能指向静态常量；调用方用完即弃。
const char *scrub_path(const char *text) noexcept;

// ---------------------------------------------------------------- 写日志
// cat 与 module 是两回事：cat 是分类（io/engine/ui…，用于分级过滤），
// module 是具体模块名（engine.m2c）。二者都进 schema。
//
// **不做编译期关闭（L-D13）**：日志永远编进产物，只用级别/分类过滤。
// 代价：被级别过滤时本函数不进序列化，但**实参仍在调用点求值**——
// 调用者不得在日志实参里放有副作用或高开销的表达式
// （例如不要写 `log::write(..., costly_to_string(x))`）。
//
// channel 由本入口推导（§3.2 冻结）：`cat == "diag"` → channel=diag，
// 其余 → channel=log。需要显式指定时用下方带 channel 的重载。
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
void write(level lv, const char *cat, const char *event, const char *msg, const kv *kvs = nullptr,
           std::size_t kv_count = 0) noexcept;

// 显式 channel 的入口（诊断适配器用：它知道自己在写 diag）。
void write_channel(channel ch, level lv, const char *cat, const char *event, const char *msg,
                   const kv *kvs = nullptr, std::size_t kv_count = 0) noexcept;

// ---------------------------------------------------------------- 分级
// 默认级别 + 按 cat 覆盖。现场只怀疑 .dxd 解析时，把 io 开到 debug，其余保持 info。
void set_default_level(level lv) noexcept;
void set_category_level(const char *cat, level lv) noexcept;
level category_level(const char *cat) noexcept;

// ---------------------------------------------------------------- 计数（§5.3）
// async 队列满时按 overrun_oldest 丢最旧，绝不阻塞分析线程；
// 但"静默丢日志比丢日志更糟"，所以必须能看见丢了多少。
//
// submitted：进入提交路径（级别过滤之后）的记录数；
// accepted ：成功入队；
// written  ：sink 已写入；
// filtered ：被级别/开关过滤（§5.3 新增，G2）；
// dropped  ：队列策略丢弃；
// write_failed：sink 写入失败；
// internal_error：日志自身异常；
// pending  ：当前队列待处理量（近似：accepted - written，可能为负时取 0）。
//
// **dropped 的可信度契约（§5.3 冻结）**：运行中 `dropped_count()` 只是近似
// （会把"仍在队列"误算为"已丢弃"）；**权威值只在 shutdown() 排空后给出**。
// 验收证据不得引用运行中读数。
std::uint64_t submitted_count() noexcept;
std::uint64_t accepted_count() noexcept;
std::uint64_t written_count() noexcept;
std::uint64_t filtered_count() noexcept;
std::uint64_t dropped_count() noexcept;
std::uint64_t write_failed_count() noexcept;
/// 最近一次 sink 写入失败的 OS/CRT 错误码（0 表示尚无失败或平台未提供）。
std::uint64_t last_sink_error_code() noexcept;
/// 当前队列待处理量（近似：accepted - written）。
std::uint64_t pending_count() noexcept;
void reset_counters() noexcept;

// 被 try/catch 接住的内部异常数。日志子系统自己坏掉时不该完全无声——
// 这个计数让"日志在坏"变成可观测的事实，而不是要靠人猜。
std::uint64_t internal_error_count() noexcept;

// ---------------------------------------------------------------- 生命周期
struct config
{
    const char *log_dir = "logs"; // 会话目录建在它下面：logs/<session>/dva.log
    std::size_t queue_capacity = 8192; // §3.6：满了丢最旧
    // 用 size_t 字面量起头：`10u * 1024u * 1024u` 整个在 unsigned int 里算完再
    // 隐式加宽到 size_t，clang-tidy 的 implicit-widening 会报（容量一大就是真 bug）。
    std::size_t max_file_bytes = std::size_t{ 10 } * 1024 * 1024; // 单文件 10 MiB
    std::size_t max_files = 5; // 每类保留 5 个轮转文件
    bool async = true;
    bool enabled = true; ///< 运行时 log channel 开关（§4.3）；true=开
    bool diag_enabled = true; ///< diag channel 开关
    level default_level = level::info; ///< 启动时默认级别（§6.1）
    std::size_t crash_ring_capacity = 500; ///< crash-tail 环形缓冲条数（§8.1）
};

// 建目录、建 logger。失败返回 false（此时 write() 退化为不落盘，但不崩溃）。
bool init(const config &cfg) noexcept;
bool init(const char *log_dir) noexcept;
void shutdown() noexcept; // flush + 汇总一条 warn：dropped=N
bool is_initialized() noexcept;

// 当前会话的日志文件绝对/相对路径。UI 的"打开日志目录"、dva-cli diag 的
// tail/bundle 都要用它——路径只有 facade 知道，别让调用方去猜 session 目录名。
const char *current_log_path() noexcept;

// 当前会话目录（logs/<session>）。LogReader 按它发现轮转文件。
const char *current_session_dir() noexcept;

// 运行时应用日志配置（§6.3）：只允许改「可热切换」的项——开关、级别、
// 分类级别。结构性项（log_dir / 队列容量 / 文件大小）需重启，返回 false
// 并在 *unsupported 里给出原因。返回 true 表示已生效。
bool apply_runtime_config(const config &cfg, const char **unsupported) noexcept;

// 把 crash-tail 环形缓冲里最近的条数写进 dir/crash-tail.jsonl（§8.1）。
// 崩溃处理器只做"memcpy 已序列化行到预打开句柄"；本函数供测试与非崩溃场景
// 主动落盘。返回写入条数。
std::size_t write_crash_tail(const char *dir) noexcept;

// 崩溃路径专用（§8.1）：由 `platform::install_crash_handler` 在安装时**预打开**
// 目标文件，再交给崩溃处理器在信号/SEH 里调用。
//   * 契约（ADR-LOG-001）：**不取锁、不分配堆内存、不做 JSON 序列化**。
//     实现只用栈上定长缓冲 + ring 的无锁固定槽 + 对预打开句柄的 write，
//     因此 Windows SEH filter 与 POSIX 信号处理器（`Crash.cpp`）都可以直接调用。
//     改实现前先读本文：一旦引入 mutex / new / sprintf，POSIX 侧立刻失去保证。
//   * 返回写入的字节数（0 = 未安装 / 失败）。
unsigned long dump_crash_tail_to_fd(intptr_t fd) noexcept;

} // namespace log
} // namespace dva
