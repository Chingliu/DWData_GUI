---
name: dva-tdd-implement
description: Implement a DVA task as a thin, evidence-backed increment - task card first, failing test first, minimal implementation, then run the fast gate suite before claiming done. Use when implementing or fixing anything under dva/, especially when a task id (T-XXX-NNN) or a ROADMAP row exists.
metadata:
  short-description: Implement DVA tasks as tested increments
---

# DVA 增量实现

## 顺序（不可重排）

1. **建卡**：`dva/docs/status/cards/<任务ID>.md`，模板 `dva/docs/templates/task-card.md`。
   卡上必须有 `touched`（白名单）、`验收命令`、`证据`。没有卡不要动代码。
2. **写会红的测试**。修 bug 必须先在坏输入上跑出失败——这是本仓库的负向验证纪律，
   不是建议。跑不出红，说明你还没找到 bug。
3. **最小实现**，只改 `touched` 里的文件。
4. **验证**（见下）。
5. **更新卡与证据**，`done` 指向真实存在的路径。

## 验证：两档

```bash
python dva/tools/win_gates.py --mode fast     # 约 50 秒：15 个文本门禁 + 302 条工具自测
python dva/tools/win_gates.py --mode full     # 构建 + 9 个 ABI 门禁 + ctest，20-40 分钟
```

`--mode fast` 够用来判断"我有没有弄坏契约/文档/目录一致性"；只要改了 C++，
最终必须跑 `--mode full`。报告在 `dva/out/ci-summary-windows.json`，看三个字段：

- `ok`：全通过才为 true；
- `not_wired`：**明确未纳入**的门禁。它不是通过，读它的 `reason`；
- `evidence_valid`：工作区脏时为 false——脏树写出的证据不绑定 commit，不能当交付证据。

提交前另需（与 AGENTS.md §AI 任务边界 一致）：构建、测试、`arch_check`、格式检查四样全绿。

## 三条最容易犯的错

1. **改代码即作废旧证据**。证据绑定 `DVA_GIT_COMMIT`，改了源码还引用旧 `run.json`
   等于伪造。改完必须重跑并换证据路径。
2. **`touched` 是白名单不是建议**。发现范围外的问题写进卡的
   `NOTICED BUT NOT TOUCHING`，不要顺手改。要扩大范围先改卡，卡本身是可审查变更。
3. **一次增量 ≈ 一个可独立回滚的提交**。不要把重构、新功能、构建配置改动混在一起。

## Windows 构建的三个坑

- `cmake --build` 在 VS 生成器下**默认串行**，必须带 `--parallel`（`win_gates.py` 已带）。
- 多配置生成器下 `ctest` 必须带 `-C Release`，否则枚举不到测试。
- 运行时 DLL 只从 `bin/<config>` 生效，别把 exe 拷到别处跑，否则报"找不到 qwt.dll"
  （实际缺的是它依赖的 Qt DLL）。

## 停止条件

验收命令全绿 + 卡上证据路径存在 + `roadmap_status.py --check` 通过。
三者缺一，不许说"完成"。
