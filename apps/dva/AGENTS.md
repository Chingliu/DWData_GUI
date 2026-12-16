# app 层局部规则

根规则见 `dva/AGENTS.md`；层定义见 `docs/architecture/module-ownership.md` §3。

1. **不含业务规则**：app 只做依赖装配与流程编排；领域逻辑在 domain/application。
2. **不直接 dlopen**：插件加载一律经 `dva::bridge`。
3. **main 无异常逃逸路径**（bugprone-exception-escape）：业务体放 `run()`，
   main 捕获后给 `[FATAL]` 诊断并 shutdown 日志——"崩溃退出"和"诊断后干净退出"
   是两种现场体验。
4. **缺资源是诊断不是崩溃**：插件目录缺失等场景输出明确 diag 行 + 干净退出
   （T-ENG-042 的入口侧表现）。
5. stdout 面向人，日志面向机器：中文窄字符串里不放反斜杠转义（C4819 雷区，
   见 `tests/contract/bridge_smoke.cpp` 注释）；换行用 `"%s\n"` 两段式。
