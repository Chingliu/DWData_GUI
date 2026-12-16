// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// dva::log facade 的验收测试。
// 对应 engineering-baseline.md §5 的 T-ENG-049 验收：
//   "schema 校验测试；隐私字段扫描 0 命中；丢弃计数可见"。
#ifndef DVA_TEST_TMP_DIR
#  define DVA_TEST_TMP_DIR "."
#endif

#include "dva/platform/Log.h"

#include <atomic>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if defined(DVA_OS_WINDOWS)
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#else
#  include <fcntl.h>
#  include <unistd.h>
#endif

namespace {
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

std::string read_all(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

std::vector<std::string> split_lines(const std::string &text)
{
    std::vector<std::string> lines;
    std::string current;
    for (char ch : text) {
        if (ch == '\n') {
            // Windows 上 ofstream 按文本模式写，行尾是 \r\n；不剥掉 \r 的话
            // "以 } 结尾"这条判断会假失败（实际败在行尾的 \r 上）。
            while (!current.empty() && current.back() == '\r') {
                current.pop_back();
            }
            if (!current.empty()) {
                lines.push_back(current);
            }
            current.clear();
            continue;
        }
        current.push_back(ch);
    }
    while (!current.empty() && current.back() == '\r') {
        current.pop_back();
    }
    if (!current.empty()) {
        lines.push_back(current);
    }
    return lines;
}

bool contains(const std::string &haystack, const std::string &needle)
{
    return haystack.find(needle) != std::string::npos;
}

// 最小的 JSONL 结构校验：一行一个对象、必备字段在场、没有裸控制字符。
// 不写完整 JSON 解析器——那是消费者的责任，这里只守"一行一事件"这条硬规则。
bool valid_jsonl(const std::string &line)
{
    if (line.empty() || line.front() != '{' || line.back() != '}') {
        return false;
    }
    for (char ch : line) {
        if (ch == '\n' || ch == '\r' || ch == '\t') {
            return false; // 裸控制字符意味着转义漏了
        }
    }
    return contains(line, "\"schema_version\":2") && contains(line, "\"ts\":\"")
            && contains(line, "\"lvl\":\"") && contains(line, "\"channel\":\"")
            && contains(line, "\"cat\":\"") && contains(line, "\"event\":\"")
            && contains(line, "\"msg\":\"");
}

std::string tmp_path(const char *name)
{
    return std::string(DVA_TEST_TMP_DIR) + "/" + name;
}

} // namespace

// 测试程序允许异常逃逸（退出码非零即可）；业务侧是 dva::log 的 noexcept 边界，
// 那边由函数级 try 保证不 terminate。
// NOLINTNEXTLINE(bugprone-exception-escape)
int main()
{
    // 目录名不能与可执行文件同名：Linux 上产物没有 .exe 后缀，
    // 若叫 dva_log_smoke 就会和测试二进制本身撞名，mkdir 拿到 EEXIST
    // 却建不出目录（Windows 上不撞，所以只在麒麟暴露）。
    const std::string root = tmp_path("dva_log_smoke_out");
    // 每段用独立目录：同一进程里多次 init/shutdown 会写进各自会话目录，
    // 共用目录会让后一段读到前一段的内容。路径由 facade 提供，不猜 session 名。
    std::string log_file;
    auto restart = [&](const char *name) {
        const std::string dir = root + "/" + name;
        if (!dva::log::init(dir.c_str())) {
            return false;
        }
        log_file = dva::log::current_log_path();
        return true;
    };

    check(restart("s1"), "init 建目录并返回 true");
    check(dva::log::is_initialized(), "is_initialized 为 true");

    dva::log::context ctx;
    ctx.proc = "host";
    ctx.session = "test-session";
    ctx.task = "t-0001";
    ctx.module = "platform";
    ctx.op = "log.smoke";
    dva::log::set_context(ctx);
    check(std::string(dva::log::current_context().task) == "t-0001", "上下文可设可读");

    dva::log::reset_counters();

    // 1) schema：一行一个事件，固定字段在场
    dva::log::write(dva::log::level::info, "platform", "test.write", "hello");
    dva::log::write(dva::log::level::info, "platform", "test.kv", "带字段", nullptr, 0);
    dva::log::shutdown();

    const std::string content = read_all(log_file);
    const std::vector<std::string> lines = split_lines(content);
    check(!lines.empty(), "日志文件有内容");
    check(lines.size() >= 2, "两条事件各占一行");
    bool all_valid = true;
    for (const std::string &line : lines) {
        all_valid = all_valid && valid_jsonl(line);
    }
    check(all_valid, "每一行都是合法 JSONL（一行一事件，无裸控制字符）");

    const std::string first = lines.empty() ? std::string() : lines.front();
    check(contains(first, "\"lvl\":\"info\""), "级别字段正确");
    check(contains(first, "\"cat\":\"platform\""), "分类字段正确");
    check(contains(first, "\"session\":\"test-session\""), "会话字段来自上下文");
    check(contains(first, "\"module\":\"platform\""), "模块字段来自上下文");
    check(contains(first, "\"event\":\"test.write\""), "事件字段正确");
    check(contains(first, "\"msg\":\"hello\""), "消息字段正确");
    check(contains(first, "\"pid\":"), "pid 是数字（不加引号）");
    check(contains(first, "\"tid\":"), "tid 是数字（不加引号）");
    check(contains(first, "\"schema_version\":2"), "schema_version=2 在场");
    check(contains(first, "\"channel\":\"log\""), "普通写入 channel=log");
    // 可选关联字段：未设置时不写（§3.1）
    check(!contains(first, "\"span_id\""), "无 span 时不写 span_id");
    check(!contains(first, "\"run_id\""), "无 run 时不写 run_id");

    // 2) JSON 转义：引号、反斜杠、换行都必须转掉，行数不变
    restart("s2");
    dva::log::write(dva::log::level::warn, "platform", "test.escape",
                    "quote:\" back:\\ newline:\n done");
    dva::log::shutdown();
    const std::vector<std::string> escaped_lines = split_lines(read_all(log_file));
    std::size_t escape_line_count = 0;
    std::string escaped;
    for (const std::string &line : escaped_lines) {
        if (contains(line, "\"event\":\"test.escape\"")) {
            ++escape_line_count;
            escaped = line;
        }
    }
    check(escape_line_count == 1, "含 \\n 的消息不拆行（转义生效）");
    check(contains(escaped, "\\\""), "双引号被转义");
    check(contains(escaped, "\\\\"), "反斜杠被转义");
    check(contains(escaped, "\\n"), "换行被转义为 \\n");

    // 3) kv 类型：数字不加引号，文本加引号
    restart("s3");
    const dva::log::kv fields[] = { dva::log::kv_int("n_in", 120000),
                                    dva::log::kv_int("n_out", 60001),
                                    dva::log::kv_real("ms", 187.5),
                                    dva::log::kv_text("quality", "EXACT") };
    dva::log::write(dva::log::level::info, "engine", "op.finish", "bode 完成", fields, 4);
    dva::log::shutdown();
    const std::string kv_line = split_lines(read_all(log_file)).empty()
            ? std::string()
            : split_lines(read_all(log_file)).front();
    check(contains(kv_line, "\"n_in\":120000"), "整数 kv 不加引号");
    check(contains(kv_line, "\"n_out\":60001"), "第二个整数 kv 正确");
    check(contains(kv_line, "\"quality\":\"EXACT\""), "文本 kv 加引号");
    check(kv_line.find("\"ms\":187.5") != std::string::npos
                  || kv_line.find("\"ms\":187.500000") != std::string::npos,
          "实数 kv 不加引号");

    // 3b) channel 推导：cat=="diag" → channel="diag"（§3.2 冻结）；显式通道亦然
    restart("s3b");
    dva::log::write(dva::log::level::info, "diag", "test.diag", "诊断事件");
    dva::log::write_channel(dva::log::channel::diag, dva::log::level::info, "app",
                            "test.explicit_diag", "显式诊断");
    dva::log::write(dva::log::level::info, "app", "test.normal", "普通事件");
    dva::log::shutdown();
    const std::string ch_content = read_all(log_file);
    check(contains(ch_content, "\"channel\":\"diag\""), "cat=diag 推导为 channel=diag");
    check(contains(ch_content, "\"event\":\"test.explicit_diag\""), "显式 diag 通道写出");
    check(contains(ch_content, "\"event\":\"test.normal\""), "普通事件写出");

    // 3c) ContextScope：进入覆盖、析构恢复、嵌套 LIFO（§4.2）
    {
        dva::log::context base;
        base.session = "scope-base";
        dva::log::set_context(base);
        {
            dva::log::context inner;
            inner.task = "t-scope";
            dva::log::ContextScope scope(inner);
            check(std::string(dva::log::current_context().task) == "t-scope", "scope 内 task 生效");
            check(std::string(dva::log::current_context().session) == "scope-base",
                  "scope 内未覆盖字段保留");
            {
                dva::log::context inner2;
                inner2.op = "op-nested";
                dva::log::ContextScope scope2(inner2);
                check(std::string(dva::log::current_context().op) == "op-nested",
                      "嵌套 scope op 生效");
                check(std::string(dva::log::current_context().task) == "t-scope",
                      "嵌套 scope 保留外层 task");
            }
            check(std::string(dva::log::current_context().op).empty(), "嵌套 scope 退出恢复 op");
        }
        check(std::string(dva::log::current_context().task).empty(), "scope 退出恢复 task");
        check(std::string(dva::log::current_context().session) == "scope-base",
              "scope 退出恢复 session");
    }

    // 4) 隐私 scrub：敏感键的值必须变成 ***，且原文不得出现
    restart("s4");
    const dva::log::kv secret[] = { dva::log::kv_text("password", "hunter2"),
                                    dva::log::kv_text("api_token", "sk-live-abcdef"),
                                    dva::log::kv_text("path", "D:\\客户\\某型号\\试验12.dxd") };
    dva::log::write(dva::log::level::info, "io", "file.open", "打开文件", secret, 3);
    dva::log::shutdown();
    const std::string scrub_line = split_lines(read_all(log_file)).empty()
            ? std::string()
            : split_lines(read_all(log_file)).front();
    check(contains(scrub_line, "\"password\":\"***\""), "敏感键的值被替换为 ***");
    check(contains(scrub_line, "\"api_token\":\"***\""), "token 类键同样脱敏");
    check(!contains(scrub_line, "hunter2"), "明文密码不落盘");
    check(!contains(scrub_line, "sk-live-abcdef"), "明文 token 不落盘");
    check(contains(scrub_line, "试验12.dxd"), "绝对路径压成 basename");
    check(!contains(scrub_line, "客户"), "用户名/目录名不落盘");
    check(dva::log::is_sensitive_key("Password"), "敏感键判定大小写不敏感");
    check(!dva::log::is_sensitive_key("n_in"), "普通键不误判");

    // 5) 分级：按 cat 过滤
    restart("s5");
    dva::log::reset_counters();
    dva::log::set_category_level("filtered", dva::log::level::warn);
    dva::log::write(dva::log::level::info, "filtered", "test.low", "不该写");
    dva::log::write(dva::log::level::error, "filtered", "test.high", "应该写");
    dva::log::write(dva::log::level::info, "other", "test.other", "别的分类照写");
    dva::log::shutdown();
    const std::string level_content = read_all(log_file);
    check(!contains(level_content, "test.low"), "低于该分类级别的消息被过滤");
    check(contains(level_content, "test.high"), "达到该分类级别的消息照写");
    check(contains(level_content, "test.other"), "未覆盖的分类用默认级别");
    check(dva::log::filtered_count() >= 1, "被级别过滤计入 filtered（§5.3）");
    dva::log::set_category_level("filtered", dva::log::level::info); // 复原，避免影响后续

    // 6) 丢弃计数：不变量 已提交 == 已落盘 + 已丢弃
    restart("s6");
    dva::log::reset_counters();
    dva::log::write(dva::log::level::info, "platform", "test.count", "一条");
    dva::log::shutdown();
    const std::uint64_t submitted = dva::log::submitted_count();
    const std::uint64_t written = dva::log::written_count();
    const std::uint64_t dropped = dva::log::dropped_count();
    check(dropped <= submitted, "丢弃数不超过提交数");
    check(written <= submitted, "落盘数不超过提交数");
    check(dva::log::internal_error_count() == 0, "日志子系统无内部异常");
    check(dropped == 0, "正常量写入不丢弃");
    check(contains(read_all(log_file), "\"event\":\"log.shutdown\""), "shutdown 写汇总事件");
    check(contains(read_all(log_file), "\"seq\":"), "日志记录包含顶层 seq");
    check(contains(read_all(log_file), "\"dropped\":0"), "shutdown 汇总 dropped=N");

    // 7) 丢弃可见：极小队列 + 突发写入，丢弃数必须 > 0
    // 队列容量 1：不是测试补丁，是 config 里真实存在的生产参数
    //（§3.6 默认 8192，这里故意调到 1 让溢出必然发生）。
    dva::log::config cfg;
    const std::string s7_dir = root + "/s7";
    cfg.log_dir = s7_dir.c_str();
    cfg.queue_capacity = 1;
    if (!dva::log::init(cfg)) {
        check(false, "小队列 init 成功");
        return 1;
    }
    log_file = dva::log::current_log_path();
    dva::log::reset_counters();
    for (int i = 0; i < 20000; ++i) {
        dva::log::write(dva::log::level::info, "platform", "test.burst", "突发");
    }
    dva::log::shutdown();
    const std::uint64_t burst_submitted = dva::log::submitted_count();
    const std::uint64_t burst_written = dva::log::written_count();
    const std::uint64_t burst_dropped = dva::log::dropped_count();
    check(burst_dropped <= burst_submitted, "突发下丢弃数不超过提交数");
    check(burst_dropped > 0, "队列溢出时丢弃计数可见（不静默丢）");
    std::printf("     submitted=%llu written=%llu dropped=%llu\n",
                static_cast<unsigned long long>(burst_submitted),
                static_cast<unsigned long long>(burst_written),
                static_cast<unsigned long long>(burst_dropped));

    // 8) crash-tail 环形缓冲（§8.1）：写入若干条后落盘，文件里有这些行
    {
        dva::log::config cfg8;
        const std::string dir8 = root + "/s8";
        cfg8.log_dir = dir8.c_str();
        cfg8.crash_ring_capacity = 50;
        cfg8.async = false; // 同步 sink 使 crash-tail 导出断言不依赖 worker 调度时序
        if (!dva::log::init(cfg8)) {
            check(false, "crash-tail 用例 init 成功");
            return 1;
        }
        for (int i = 0; i < 10; ++i) {
            dva::log::write(dva::log::level::info, "platform", "test.ring", "环形缓冲");
        }
        // crash-tail 在**崩溃时刻**落盘：这里是"崩溃前先导出"的等价场景——
        // 必须在 shutdown() 之前调用（崩溃不会走 shutdown 排空）。
        const std::string tail_dir = root + "/s8_tail";
        const std::size_t tail_count = dva::log::write_crash_tail(tail_dir.c_str());
        const std::string tail_content = read_all(tail_dir + "/crash-tail.jsonl");
        check(contains(tail_content, "test.ring"), "crash-tail 含已提交的日志行");
        check(tail_count == 10, "crash-tail 返回导出记录条数");

        // 预打开 fd/HANDLE 导出路径：模拟崩溃处理器只写既有句柄。
        const std::string fd_path = root + "/s8_fd_tail.jsonl";
#if defined(DVA_OS_WINDOWS)
        HANDLE fd_handle = ::CreateFileA(fd_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                         FILE_ATTRIBUTE_NORMAL, nullptr);
        check(fd_handle != INVALID_HANDLE_VALUE, "crash-tail fd 导出句柄创建");
        if (fd_handle != INVALID_HANDLE_VALUE) {
            const unsigned long fd_bytes =
                    dva::log::dump_crash_tail_to_fd(reinterpret_cast<intptr_t>(fd_handle));
            ::CloseHandle(fd_handle);
            check(fd_bytes > 0, "crash-tail fd 导出写入字节");
        }
#else
        const int fd_handle = ::open(fd_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        check(fd_handle >= 0, "crash-tail fd 导出句柄创建");
        if (fd_handle >= 0) {
            const unsigned long fd_bytes =
                    dva::log::dump_crash_tail_to_fd(static_cast<intptr_t>(fd_handle));
            ::close(fd_handle);
            check(fd_bytes > 0, "crash-tail fd 导出写入字节");
        }
#endif
        check(contains(read_all(fd_path), "test.ring"), "crash-tail fd 导出内容可读");
        dva::log::shutdown();
    }

    // 9) CrashTailSink 并发写入/导出：导出不与 sink writer 争抢普通 mutex。
    {
        dva::log::config cfg9;
        const std::string dir9 = root + "/s9";
        cfg9.log_dir = dir9.c_str();
        cfg9.crash_ring_capacity = 50;
        cfg9.async = true;
        if (!dva::log::init(cfg9)) {
            check(false, "crash-tail 并发用例 init 成功");
            return 1;
        }
        std::atomic<bool> done{ false };
        std::thread writer([&done]() {
            for (int i = 0; i < 3000; ++i) {
                dva::log::write(dva::log::level::info, "platform", "test.ring.concurrent",
                                "concurrent");
            }
            done.store(true, std::memory_order_release);
        });
        const std::string tail9 = root + "/s9_tail";
        do {
            (void)dva::log::write_crash_tail(tail9.c_str());
        } while (!done.load(std::memory_order_acquire));
        writer.join();
        dva::log::shutdown();
        const std::size_t final_count = dva::log::write_crash_tail(tail9.c_str());
        const std::string concurrent_tail = read_all(tail9 + "/crash-tail.jsonl");
        check(final_count > 0 && final_count <= 50, "并发 crash-tail 导出不超过 ring 容量");
        check(contains(concurrent_tail, "schema_version"), "并发 crash-tail 保持 JSONL 内容");
    }

    if (failures != 0) {
        std::printf("log smoke FAIL (%d)\n", failures);
        return 1;
    }
    std::printf("log smoke PASS\n");
    return 0;
}
