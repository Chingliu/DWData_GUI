# bridge 层局部规则

根规则见 `dva/AGENTS.md`；层定义见 `docs/architecture/module-ownership.md` §3。

1. **全仓库唯一的 dlopen/LoadLibrary 在本层**。其它层出现动态加载调用即缺陷（C-09）。
2. **`dva_value` 不出本层**：上层只见结构化结果（如 `invoke_reply`）。翻译形状
   （F64 数组 → 多输出/UTF8/BYTES）随 P3 数据面 ABI 扩展，不预支（R-002）。
3. **不做策略**：加载成败按 ABI 契约判定；要不要自动降级、要不要重试属上层策略。
4. **失败不许影响存量**：加载失败追加 `failures()` 并给出现场诊断（失败环节 + 错误码），
   绝不动已加载插件（T-ENG-042）。
5. **Windows 加载必须压掉硬错误弹窗**：`SetThreadErrorMode` 包住 `LoadLibraryW`
   （2026-10-23 实测：损坏文件会向桌面弹"损坏的映像"模态框）。
6. **不可信输入假设**：插件回填的字段先验再读；错误缓冲自己补 NUL 终止符再取长度。
7. POSIX 侧注意 `concurrency-mt-unsafe` 告警的豁免要写明使用约定（dlerror/readdir
   已有先例）；`<filesystem>` 不推荐（实测麒麟 GCC 9.3 无需 `-lstdc++fs`，所以这是"几十行不值得引入"的取舍，不是硬禁止）。
