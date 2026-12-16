---
name: dva-evidence-review
description: Judge whether a DVA change is actually done - distinguish test-exists, test-ran, test-passed and evidence-reviewed, and refuse to call unrun gates green. Use when asked "is this finished", "can we close this task", before merging, or when writing a completion report.
metadata:
  short-description: Review DVA evidence honestly
---

# DVA 证据审查

## 四态，不许压缩成两态

| 状态 | 判据 | 常见冒充 |
|---|---|---|
| 测试存在 | 文件在仓库里 | "我写了测试" |
| 测试执行 | 本次 run 的输出里有它 | 引用了昨天的日志 |
| 测试通过 | 本次 run 里状态为 PASS | 跳过的算通过 |
| 证据审查通过 | 证据路径存在、绑定当前 commit、被读过 | 路径写了但文件是空的 |

本仓库历史上五类假绿都出现过：判据里的词在文件里根本不存在、要的症状机器不可见、
判据引用的脚本没人写过、默认值恰好等于期望值、`if not isdir: return None`。

## 三条命令

```bash
python dva/tools/roadmap_status.py --check   # 每个 [x] 的证据路径必须真实存在
python dva/tools/trace_specs.py              # REQ → test/impl/evidence 双向可达
python dva/tools/win_gates.py --mode fast    # 文本门禁，报告落 dva/out/
```

三条都要真跑。只看 `dva/docs/status/STATUS.md` 是看生成物，不是看事实。

## 读报告的五个字段

`dva/out/ci-summary-windows.json`：

- `ok` —— 全通过才 true。**不要只看这个**。
- `gates[].status` —— `PASS` / `FAIL` / `NOT_RUN`。`NOT_RUN` 不是通过，
  它的 `reason` 写清为什么没跑（缺前置、超时、rc=2）。
- `not_wired` —— 明确排除的门禁。排除必须有理由，理由是给人看的，不是给你越过的。
- `evidence_valid` —— 工作区脏时为 false。脏树的 run 不能作为交付证据。
- `counts` —— 测试五态。`SKIP` 与 `INCOMPARABLE` 不算失败，但**必须登记**，
  否则下次没人知道这块没验过。

## 跨平台口径

单平台绿灯不算跨平台。Windows 与麒麟（Linux）的证据分别归档，
报告里不得合并表述。Windows 侧的性能结论才是 DoD，麒麟侧只作参考。

## 输出格式

给结论时三选一，并附依据：

- **PASS**：哪条命令、哪个报告、哪一行。
- **FAIL**：哪条门禁、报了什么、复现命令。
- **NOT_RUN**：缺什么前置、谁能补。

不许用"看起来没问题""应该可以"作为结论。
