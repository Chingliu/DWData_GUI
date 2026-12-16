# bridge 层

- 职责：全仓库唯一允许 dlopen/LoadLibrary 的层——插件发现、ABI v1.1 协商、加载/卸载、invoke 翻译。
- 公开接口：
  - `include/dva/bridge/PluginHost.h` —— `plugin_host`（discover/load/unload）、
    `plugin`（RAII 句柄）、`invoke`（F64 翻译 + task_control 取消通道）、`plugin_info`/`load_result`。
- 依赖：`dva::platform`（日志）、dl（POSIX）。
- 禁止：把 `dva_value` 暴露给上层；做加载策略（降级/重试属上层）；`<filesystem>` 不推荐（实测 GCC 9.3 无需 `-lstdc++fs`，属取舍而非硬禁止）。
- 测试：`bridge.smoke`（8 组）、`bridge.invoke`（9 组）、`abi.layout.mirror`、
  `bridge.*.exports`；共享夹具 `tests/fixtures/echo_plugin/`（v1.1 与 v1.0 模拟两份构建）。
- 已知限制：invoke 目前只翻译单输出 F64；UTF8/BYTES/多输出随 P3 数据面 ABI 扩展（R-002）。
  不做自动降级——host_minor_request 由调用方给（0=兼容 v1.0）。
