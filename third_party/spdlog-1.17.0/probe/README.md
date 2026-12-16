# spdlog 可用性探针

**这不是产品代码**，是一个 20 行的"能不能用"验证工程。它存在的唯一理由是：
把"spdlog 1.17.0 在本项目工具链上可编译可运行"变成**可复现的证据**，而不是一句结论。

它验证四件事：

1. 头文件模式能编（不定义 `SPDLOG_COMPILED_LIB`）；
2. 异步日志 + `overrun_oldest` 策略可用（分析线程不被阻塞的前提）；
3. 轮转文件 sink 与环形缓冲 sink 能同时挂在一个 logger 上（崩溃上下文的前提）；
4. 输出是**合法 JSONL**（`dva::log` 的字段 schema 依赖这一点）。

## 已验证

| 平台 | 命令 | 结果 |
|---|---|---|
| Windows / MSVC 2019 16.11 | `cmake -S . -B build -G "Visual Studio 16 2019" -A x64 && cmake --build build --config Release` | `PROBE_OK spdlog=1.17.0 fmt=120100`，`probe.log` 为合法 JSONL |

## 待验证（麒麟 GCC 9.3）

```bash
# 在麒麟 V10 SP1 上，仓库根目录下：
g++ --version                       # 确认 9.3.x
cmake -S dva/third_party/spdlog-1.17.0/probe -B /tmp/spdlog-probe -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/spdlog-probe
cd /tmp/spdlog-probe && ./spdlog_probe && cat probe.log
```

或者不用 CMake，单文件编译（更能暴露工具链问题）：

```bash
g++ -std=c++17 -O2 -Wall -Wextra -Wpedantic -pthread \
    -I dva/third_party/spdlog-1.17.0/include \
    dva/third_party/spdlog-1.17.0/probe/probe.cpp -o /tmp/spdlog_probe
```

**通过判据**：输出 `PROBE_OK spdlog=1.17.0 fmt=120100`，且 `probe.log` 是一行合法 JSON。
**未通过**：不得在发布构建启用 spdlog，回到 `T-ENG-049` 重新选型（记录失败日志到 `docs/status/`）。

## 已知坑

- **不要** `#include <spdlog/fmt/std.h>`：会拖入 `std::filesystem`，GCC 9 需要额外 `-lstdc++fs`。
- `SPDLOG_ACTIVE_LEVEL` 由使用方 target 自行定义，接口目标**不定义**它，否则会撞 C4005 宏重定义。
