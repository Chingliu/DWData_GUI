# platform 层局部规则

根规则见 `dva/AGENTS.md`；层定义见 `docs/architecture/module-ownership.md` §3。
本文件只放 platform 特有、根规则里没有的约束。

1. **叶子依赖**：platform 不 include 任何其它层的头（abi 除外）。反向依赖 = 架构缺陷。
2. **spdlog 只出现在 `Log.cpp` 一个 TU**：任何其它文件 include spdlog 头即缺陷（T-ENG-049）。
   换日志库只许改 facade 一个文件。
3. **日志三条硬规则**（engineering-baseline §3）：不写试验数据值；路径只写 basename
   （scrub 由 facade 兜底，调用方不要写绝对路径进 kv）；异步队列满丢最旧不阻塞，
   丢弃计数必须可见。
4. **线程安全**：跨线程回调（如取消探针）必须 atomic + 显式 memory order；
   `volatile` 当同步 = 缺陷。
5. 本层的 shutdown/排空类逻辑必须有"静止判据"测试并连跑多次验证零偶发
   （2026-10-23 platform.log 偶发的教训：等待条件差一个语义就是 1/5 失败率）。
