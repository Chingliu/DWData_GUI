---
name: dva-repo-survey
description: Survey the DVA repo before changing anything - read the ledgers and design docs in a fixed order, find existing tooling instead of writing new scripts, and separate facts from guesses. Use when asked "how does X work", "where do I change Y", "what depends on Z", or before starting any implementation task in dva/.
metadata:
  short-description: Survey DVA before changing it
---

# DVA 仓库调查

## 为什么单独一个技能

通用调查技能不知道这个仓库的事实：台账有三份、工具已有 55 个、`STATUS.md` 是生成物不是事实源。
按通用方法读一遍代码再下结论，会重复造工具、引用过期设计、把推断当事实。

## 读取顺序（固定，不要跳）

1. **台账**：`dva/docs/ROADMAP.md`（唯一事实源，每条 `[x]` 带 `证据：`）。
   `dva/docs/status/STATUS.md` 是它**生成**的，只能看不能引——引它等于引二手。
2. **已知偏离**：`dva/p0/docs/status/DEVIATIONS.md`。你要"修"的东西可能已经登记为有意偏离。
3. **设计**：`dva/docs/architecture/framework-design-v1.3.md` → `dva/docs/design/` 下的阶段详细设计
   → `dva/docs/adr/` 的决策记录。设计文档可能过期（实例：`P9-DETAILED-DESIGN.md` 曾长期声称配置服务不存在，
   实际早已交付），**凡"不存在/未实现"的断言，先用代码核实**。
4. **需求链**：`dva/docs/specs/` 的 `REQ-*`，跑 `python dva/tools/trace_specs.py` 看它连到哪个测试与实现。
5. **代码**：`dva/include/dva/<层>/` 是契约，`dva/src/` 是实现；层规则在
   `dva/docs/architecture/dependency-rules.json`。

## 先找工具，再造工具

`dva/tools/` 已有 55 个脚本。开始写新脚本前先跑：

```bash
python dva/tools/win_gates.py --list
```

它列出全部常驻门禁、完整验证门禁，以及**明确不纳入**的门禁和理由。
本仓库历史上最贵的一类浪费就是"工具写了没人调用"——22 个 `check_*.py` 里曾有 12 个
从未进过任何 CI。不要成为第 56 个。

## 产出格式（三分，不许混）

- **事实**：附 `路径:行号`，且你实际读过那一行。
- **推断**：显式写"推断"，并写出推翻它需要什么证据。
- **未知**：列出来，不要用推断填空。

## 停止条件

能同时回答三件事：改哪个文件、影响哪些层（用 `dependency-rules.json` 判）、
用哪条命令验证。答不全就继续读，不要开始改。

## 禁止

- 不读代码就引用设计文档的结论。
- 把 `dva/docs/status/STATUS.md` 当事实源引用。
- 引用没打开过的路径。本仓库有 `check_doc_absent.py` 专抓"文档断言与代码不符"，
  但你写的**新**断言它管不了。
